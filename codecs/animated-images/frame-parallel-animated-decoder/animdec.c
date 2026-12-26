/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepianimdec: animated (and still) images GStreamer cannot play here —
 * animated GIF, APNG, animated WebP, AVIF (stills and sequences) and JPEG XL
 * (stills and animations) — decoded progressively into straight-alpha RGBA
 * (or zero-copy I420 for opaque 8-bit AVIF sequences when downstream accepts it)
 * at the file's own frame timing (DESIGN §6.1.3, §12.16).
 *
 * Streams progressively as chunks arrive over HTTP/filesrc (starts decoding and
 * pushing frames before EOS for GIF, APNG, WebP, faststart AVIF, and JXL),
 * scales workers across CPU cores, decodes PNG rows in cached memory (fast_png.h) for
 * eligible APNG frames, parallel direct-to-buffer palette expansion + SIMD
 * compositing for GIF, SIMD fast-skip alpha OVER blending, and overlapped
 * multi-threaded dav1d decoding for AVIF sequences. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include "../../../common/aligned_pool.h"
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include <avif/avif.h>
#include <dav1d/dav1d.h>
#include <jxl/decode.h>
#include <jxl/thread_parallel_runner.h>
#include <webp/demux.h>
#include "fast_png.h"

GST_DEBUG_CATEGORY_STATIC (animdec_debug);
#define GST_CAT_DEFAULT animdec_debug

#define MAX_FILE (512u << 20) /* refuse more than 512 MB of image file */
#define MAX_PIXELS (32u << 20)

/* libpng 1.6's simplified API (png.h: png_image, PNG_IMAGE_VERSION 1); the
 * runtime package has no headers, and this public struct is all it needs. */
typedef struct {
  void *opaque;
  guint32 version, width, height, format, flags, colormap_entries, warning_or_error;
  char message[64];
} cutepi_png_image;
#define CUTEPI_PNG_IMAGE_VERSION 1
#define CUTEPI_PNG_FORMAT_RGBA 3 /* PNG_FORMAT_FLAG_COLOR | PNG_FORMAT_FLAG_ALPHA: straight alpha */

typedef enum { FMT_NONE, FMT_WEBP, FMT_APNG, FMT_AVIF, FMT_JXL, FMT_GIF } anim_fmt;

/* ---- run-time libraries ------------------------------------------------- */

static struct {
  int webp, avif, jxl, png; /* loaded */
  int cpu_avx2, cpu_sse2;
  /* libpng16 */
  int (*png_begin) (cutepi_png_image *, const void *, size_t);
  int (*png_finish) (cutepi_png_image *, const void *, void *, gint32, void *);
  void (*png_free) (cutepi_png_image *);
  /* libdav1d (AVIF image sequences) and libavif's image helpers */
  int dav1d;
  void (*d_defaults) (Dav1dSettings *);
  int (*d_open) (Dav1dContext **, const Dav1dSettings *);
  int (*d_send) (Dav1dContext *, Dav1dData *);
  int (*d_get) (Dav1dContext *, Dav1dPicture *);
  void (*d_close) (Dav1dContext **);
  void (*d_flush) (Dav1dContext *);
  int (*d_wrap) (Dav1dData *, const uint8_t *, size_t, void (*) (const uint8_t *, void *), void *);
  void (*d_data_unref) (Dav1dData *);
  void (*d_pic_unref) (Dav1dPicture *);
  avifImage *(*avif_image_empty) (void);
  void (*avif_image_destroy) (avifImage *);
  /* libwebpdemux, libwebp */
  WebPDemuxer *(*webp_demux) (const WebPData *, int, WebPDemuxState *, int);
  void (*webp_demux_delete) (WebPDemuxer *);
  uint32_t (*webp_demux_get) (const WebPDemuxer *, WebPFormatFeature);
  int (*webp_get_frame) (const WebPDemuxer *, int, WebPIterator *);
  void (*webp_release_iter) (WebPIterator *);
  int (*webp_info) (const uint8_t *, size_t, int *, int *);
  uint8_t *(*webp_decode_rgba_into) (const uint8_t *, size_t, uint8_t *, size_t, int);
  /* libavif */
  avifDecoder *(*avif_create) (void);
  void (*avif_destroy) (avifDecoder *);
  avifResult (*avif_set_mem) (avifDecoder *, const uint8_t *, size_t);
  avifResult (*avif_parse) (avifDecoder *);
  avifResult (*avif_next) (avifDecoder *);
  avifResult (*avif_reset) (avifDecoder *);
  void (*avif_rgb_defaults) (avifRGBImage *, const avifImage *);
  avifResult (*avif_yuv_to_rgb) (const avifImage *, avifRGBImage *);
  const char *(*avif_result_string) (avifResult);
  /* libjxl, libjxl_threads */
  JxlDecoder *(*jxl_create) (const JxlMemoryManager *);
  void (*jxl_destroy) (JxlDecoder *);
  void (*jxl_rewind) (JxlDecoder *);
  JxlDecoderStatus (*jxl_subscribe) (JxlDecoder *, int);
  JxlDecoderStatus (*jxl_unpremultiply) (JxlDecoder *, JXL_BOOL);
  JxlDecoderStatus (*jxl_set_input) (JxlDecoder *, const uint8_t *, size_t);
  size_t (*jxl_release_input) (JxlDecoder *);
  void (*jxl_close_input) (JxlDecoder *);
  JxlDecoderStatus (*jxl_process) (JxlDecoder *);
  JxlDecoderStatus (*jxl_basic_info) (const JxlDecoder *, JxlBasicInfo *);
  JxlDecoderStatus (*jxl_frame_header) (const JxlDecoder *, JxlFrameHeader *);
  JxlDecoderStatus (*jxl_out_size) (const JxlDecoder *, const JxlPixelFormat *, size_t *);
  JxlDecoderStatus (*jxl_set_out) (JxlDecoder *, const JxlPixelFormat *, void *, size_t);
  JxlDecoderStatus (*jxl_set_runner) (JxlDecoder *, JxlParallelRunner, void *);
  void *(*jxl_runner_create) (const JxlMemoryManager *, size_t);
  void (*jxl_runner_destroy) (void *);
  JxlParallelRetCode (*jxl_runner) (void *, void *, JxlParallelRunInit, JxlParallelRunFunction, uint32_t, uint32_t);
} L;

#define SYM(h, field, name) (*(void **) &L.field = dlsym (h, name))

static void
load_libs (void)
{
  void *h;
  void *w;
#if defined(__x86_64__) || defined(__i386__)
  L.cpu_avx2 = __builtin_cpu_supports ("avx2") ? 1 : 0;
  L.cpu_sse2 = __builtin_cpu_supports ("sse2") ? 1 : 0;
#endif
  if ((h = dlopen ("libwebpdemux.so.2", RTLD_NOW | RTLD_LOCAL)) && (w = dlopen ("libwebp.so.7", RTLD_NOW | RTLD_LOCAL)) &&
      SYM (h, webp_demux, "WebPDemuxInternal") && SYM (h, webp_demux_delete, "WebPDemuxDelete") &&
      SYM (h, webp_demux_get, "WebPDemuxGetI") && SYM (h, webp_get_frame, "WebPDemuxGetFrame") &&
      SYM (h, webp_release_iter, "WebPDemuxReleaseIterator") && SYM (w, webp_info, "WebPGetInfo") &&
      SYM (w, webp_decode_rgba_into, "WebPDecodeRGBAInto"))
    L.webp = 1;
  if ((h = dlopen ("libavif.so.16", RTLD_NOW | RTLD_LOCAL)) &&
      SYM (h, avif_create, "avifDecoderCreate") && SYM (h, avif_destroy, "avifDecoderDestroy") &&
      SYM (h, avif_set_mem, "avifDecoderSetIOMemory") && SYM (h, avif_parse, "avifDecoderParse") &&
      SYM (h, avif_next, "avifDecoderNextImage") && SYM (h, avif_reset, "avifDecoderReset") &&
      SYM (h, avif_rgb_defaults, "avifRGBImageSetDefaults") && SYM (h, avif_yuv_to_rgb, "avifImageYUVToRGB") &&
      SYM (h, avif_result_string, "avifResultToString"))
    L.avif = 1;
  if (L.avif && (h = dlopen ("libdav1d.so.7", RTLD_NOW | RTLD_LOCAL)) &&
      SYM (h, d_defaults, "dav1d_default_settings") && SYM (h, d_open, "dav1d_open") &&
      SYM (h, d_send, "dav1d_send_data") && SYM (h, d_get, "dav1d_get_picture") && SYM (h, d_close, "dav1d_close") &&
      SYM (h, d_flush, "dav1d_flush") && SYM (h, d_wrap, "dav1d_data_wrap") && SYM (h, d_data_unref, "dav1d_data_unref") &&
      SYM (h, d_pic_unref, "dav1d_picture_unref")) {
    void *a = dlopen ("libavif.so.16", RTLD_NOW | RTLD_LOCAL);
    if (a && SYM (a, avif_image_empty, "avifImageCreateEmpty") && SYM (a, avif_image_destroy, "avifImageDestroy"))
      L.dav1d = 1;
  }
  if ((h = dlopen ("libpng16.so.16", RTLD_NOW | RTLD_LOCAL)) &&
      SYM (h, png_begin, "png_image_begin_read_from_memory") && SYM (h, png_finish, "png_image_finish_read") &&
      SYM (h, png_free, "png_image_free"))
    L.png = 1;
  void *t = NULL;
  if ((h = dlopen ("libjxl.so.0.11", RTLD_NOW | RTLD_LOCAL)) &&
      SYM (h, jxl_create, "JxlDecoderCreate") && SYM (h, jxl_destroy, "JxlDecoderDestroy") &&
      SYM (h, jxl_rewind, "JxlDecoderRewind") && SYM (h, jxl_subscribe, "JxlDecoderSubscribeEvents") &&
      SYM (h, jxl_set_input, "JxlDecoderSetInput") && SYM (h, jxl_release_input, "JxlDecoderReleaseInput") &&
      SYM (h, jxl_close_input, "JxlDecoderCloseInput") &&
      SYM (h, jxl_process, "JxlDecoderProcessInput") && SYM (h, jxl_basic_info, "JxlDecoderGetBasicInfo") &&
      SYM (h, jxl_frame_header, "JxlDecoderGetFrameHeader") && SYM (h, jxl_out_size, "JxlDecoderImageOutBufferSize") &&
      SYM (h, jxl_set_out, "JxlDecoderSetImageOutBuffer") && SYM (h, jxl_set_runner, "JxlDecoderSetParallelRunner")) {
    L.jxl = 1;
    SYM (h, jxl_unpremultiply, "JxlDecoderSetUnpremultiplyAlpha");
    if ((t = dlopen ("libjxl_threads.so.0.11", RTLD_NOW | RTLD_LOCAL)) &&
        SYM (t, jxl_runner_create, "JxlThreadParallelRunnerCreate") &&
        SYM (t, jxl_runner_destroy, "JxlThreadParallelRunnerDestroy") && SYM (t, jxl_runner, "JxlThreadParallelRunner"))
      ;
    else
      L.jxl_runner_create = NULL;
  }
}

/* ---- type finding ---------------------------------------------------------- */

static GstStaticCaps apng_caps = GST_STATIC_CAPS ("video/x-apng");
static GstStaticCaps avif_caps = GST_STATIC_CAPS ("image/avif");
static GstStaticCaps jxl_caps = GST_STATIC_CAPS ("image/jxl");

/* A PNG with an acTL chunk before its first IDAT is an APNG; a plain PNG is
 * left to the png typefinder (stills keep pngdec). */
static void
apng_typefind (GstTypeFind * tf, gpointer d)
{
  static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
  const guint8 *p = gst_type_find_peek (tf, 0, 8);
  if (!p || memcmp (p, sig, 8)) return;
  guint64 off = 8;
  while (off < (1u << 20)) {
    const guint8 *c = gst_type_find_peek (tf, off, 8);
    if (!c) return;
    guint32 len = GST_READ_UINT32_BE (c);
    if (!memcmp (c + 4, "acTL", 4)) {
      gst_type_find_suggest (tf, GST_TYPE_FIND_MAXIMUM, gst_static_caps_get (&apng_caps));
      return;
    }
    if (!memcmp (c + 4, "IDAT", 4) || !memcmp (c + 4, "IEND", 4)) return;
    off += 12 + (guint64) len;
  }
}

/* ISOBMFF with an AVIF brand (major or compatible): avif (still), avis (sequence). */
static void
avif_typefind (GstTypeFind * tf, gpointer d)
{
  const guint8 *p = gst_type_find_peek (tf, 0, 12);
  if (!p || memcmp (p + 4, "ftyp", 4)) return;
  guint32 size = GST_READ_UINT32_BE (p);
  if (size < 16 || size > 256) return;
  const guint8 *b = gst_type_find_peek (tf, 8, size - 8);
  if (!b) return;
  for (guint32 i = 0; i + 4 <= size - 8; i += 4) {
    if (i == 4) continue; /* minor version */
    if (!memcmp (b + i, "avif", 4) || !memcmp (b + i, "avis", 4)) {
      gst_type_find_suggest (tf, GST_TYPE_FIND_MAXIMUM, gst_static_caps_get (&avif_caps));
      return;
    }
  }
}

/* JPEG XL: a bare codestream (FF 0A) or the ISOBMFF-style container. */
static void
jxl_typefind (GstTypeFind * tf, gpointer d)
{
  static const guint8 box[12] = { 0, 0, 0, 0x0c, 'J', 'X', 'L', ' ', 0x0d, 0x0a, 0x87, 0x0a };
  const guint8 *p = gst_type_find_peek (tf, 0, 12);
  if (p && !memcmp (p, box, 12)) {
    gst_type_find_suggest (tf, GST_TYPE_FIND_MAXIMUM, gst_static_caps_get (&jxl_caps));
    return;
  }
  p = gst_type_find_peek (tf, 0, 2);
  if (p && p[0] == 0xff && p[1] == 0x0a)
    gst_type_find_suggest (tf, GST_TYPE_FIND_LIKELY, gst_static_caps_get (&jxl_caps));
}

/* ---- the element --------------------------------------------------------------- */

#define MAX_WORKERS 16
#define MAX_RING 32
#define MAX_COMP_THREADS 4
#define N_CANVAS 4   /* output pictures kept, to redraw only what changed since (see replay) */
#define N_KEEP (N_CANVAS - 1)   /* decoded patches kept after they were shown */

/* Immutable frame record owned by GPtrArray *frames (never moves on append). */
typedef struct {
  guint32 x, y, w, h; /* the region shown (clipped to the canvas) */
  guint32 sw, sh;     /* the frame's own size (its decoded patch is sw x sh) */
  GstClockTime dur;
  int dispose; /* 0 none, 1 background (transparent), 2 previous (APNG/GIF) */
  int blend;   /* 0 source (replace), 1 over (straight alpha) */
  GBytes *payload; /* GIF: [min_code_size][lzw bytes][16B pad]; WebP: [ALPH+]VP8/L; APNG: concatenated IDAT/fdAT zlib */
  /* GIF palette */
  guint8 pal[256 * 3];
  int pal_n, trans, interlace; /* entries; transparent index or -1 */
} frame_info;

typedef struct {
  int idx;      /* frame index held, -1 free */
  int state;    /* 0 free, 1 decoding, 2 ready, -1 failed */
  guint gen;    /* decode generation it belongs to */
  guint8 *px;   /* lazy buffer: 1 byte/px for GIF, 4 bytes/px for non-direct WebP/APNG */
  gsize px_cap;
  GstBuffer *buf; /* output buffer decoded directly into (replacing frame) */
  guint64 *dirty; /* a bit per column block of each row: has a pixel that is not transparent. NULL: px is not this frame's */
  gsize n_dirty;  /* the pixels in those blocks */
} slot;

typedef struct {
  gsize off, size;
  GstClockTime dur;
} av1_sample;

typedef struct _CutepiAnimDec CutepiAnimDec;

typedef struct {
  CutepiAnimDec *s;
  int tid;
  GThread *thread;
} CompWorker;

typedef struct {
  CutepiAnimDec *s;
  GThread *thread;
  GstElement *png_pipe, *png_src, *png_sink; /* APNG fallback pipeline if libpng16 missing */
  FastPngScratch png_scratch;
  GByteArray *png_tmp; /* reusable PNG assembly scratch for libpng16 fallback */
  guint8 *gif_idx_buf; /* scratch for direct-to-buffer GIF decode+palette expand */
  gsize gif_idx_cap;
} worker;

struct _CutepiAnimDec {
  GstElement parent;
  GstPad *sinkpad, *srcpad;
  GByteArray *data;      /* staging bytes while streaming (or whole file for JXL/libavif fallback) */
  gsize parse_pos;       /* consumed offset inside data (GIF/APNG/WebP compacted in batches) */
  gsize g_scan_pos;      /* offset inside data where incomplete GIF LZW scan paused */
  gsize total_bytes;     /* cumulative bytes received from upstream (checked against MAX_FILE) */
  gboolean have_eos;     /* upstream sent EOS */
  gboolean streaming;    /* srcpad task has been started */
  guint pushed;          /* frames pushed since start or last seek */
  gboolean pending_seek; /* seek received before EOS, run once EOS arrives */
  gdouble p_rate;
  GstSeekFlags p_flags;
  GstSeekType p_st, p_et;
  gint64 p_start, p_stop;
  anim_fmt fmt;
  int w, h;
  guint loops;           /* 0 = forever (informational) */
  GstClockTime duration; /* whole animation, or NONE */
  GstClockTime total_dur;
  guint nframes;         /* 0 = unknown while streaming */
  guint frames_parsed;   /* count of frames emitted by sink-thread incremental parser */
  GstBufferPool *pool;
  GstSegment segment;
  GstClockTime seek_to;  /* skip frames ending before this */
  gboolean need_segment, need_caps;
  GstClockTime pts;      /* next frame's timestamp */
  gint n_workers, ring_size;

  /* GIF / APNG / WebP incremental parser state (owned by sinkpad thread; committed under s->lock) */
  gboolean parse_err, parse_done;
  gboolean hdr_done;
  /* GIF parser state */
  guint8 g_pal[256 * 3];
  int g_pal_n, g_dispose, g_trans;
  guint g_delay;
  /* APNG parser state */
  guint8 a_ihdr[13];
  guint8 a_bit_depth, a_color_type, a_comp, a_filt, a_interlace;
  guint32 a_actl_frames;
  gboolean a_before_idat, a_alpha, a_fast_blocked;
  frame_info *a_cur;
  GByteArray *a_cur_ba;
  /* WebP parser state */
  gboolean w_is_anim, w_still_mode, w_prev_clear;
  /* Frames & workers */
  GPtrArray *frames;     /* frame_info * (immutable once appended) */
  GPtrArray *parse_batch;/* reusable sink-thread staging array */
  GByteArray *apng_head; /* chunks every rebuilt frame PNG carries before IDAT */
  slot ring[MAX_RING];
  worker workers[MAX_WORKERS];
  GMutex lock;
  GCond cond;
  int next_decode, next_show;
  guint gen;
  gboolean quit;

  /* Persistent band-parallel compositor pool (owned by srcpad task thread) */
  GMutex comp_lock;
  GCond comp_cond_work, comp_cond_done;
  guint comp_gen;
  int comp_active, comp_nthreads;
  gboolean comp_quit;
  CompWorker comp_workers[MAX_COMP_THREADS];
  const void *comp_args;

  /* Compositor state (single srcpad task thread) */
  struct { GstBuffer *buf; int idx; } canvas[N_CANVAS];
  GstBuffer *last;
  GstMapInfo last_map;
  const guint8 *last_px;
  int last_stride;
  guint8 *saved;
  gsize saved_cap;
  int prev;

  /* AVIF image sequence through dav1d: colour track, optional alpha track */
  struct av1_track { GArray *samples; Dav1dContext *ctx; guint next, ready; Dav1dData pending; } seq[2];
  gboolean avis;             /* decoding sequence via dav1d */
  gboolean avis_faststart;   /* moov arrived before EOS; extracting samples progressively */
  gboolean avis_checked_hdr; /* checked whether top-level boxes are faststart */
  gboolean avis_prem;        /* colour is stored multiplied by alpha */
  guint avis_shown;
  gboolean avis_i420;        /* TRUE when opaque 8-bit 4:2:0 AVIF negotiates I420 downstream */
  gboolean avis_have_first;
  Dav1dPicture avis_first_c, avis_first_a;
  gboolean avis_first_has_a;
  GstVideoColorimetry avis_col;
  avifImage *avis_im;

  /* libavif fallback / still AVIF */
  avifDecoder *avif;

  /* JPEG XL streaming */
  JxlDecoder *jxl;
  void *jxl_runner;
  JxlPixelFormat jxl_fmt;
  double jxl_tick;
  gsize jxl_pos;          /* bytes already copied from s->data into jxl_work */
  GByteArray *jxl_work;   /* srcpad-task-private contiguous buffer for libjxl */
  gboolean jxl_basic_done;
  gboolean jxl_is_anim;
  gboolean jxl_input_closed;
};

typedef struct { GstElementClass parent_class; } CutepiAnimDecClass;
GType cutepi_anim_dec_get_type (void);
G_DEFINE_TYPE (CutepiAnimDec, cutepi_anim_dec, GST_TYPE_ELEMENT);

static GstStaticPadTemplate src_tmpl = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw, format=(string){ RGBA, I420 }, width=(int)[1, 32768], height=(int)[1, 32768], "
        "framerate=(fraction)[0/1, 1000/1]"));

static void
frame_info_free (gpointer p)
{
  frame_info *f = p;
  if (!f) return;
  if (f->payload) g_bytes_unref (f->payload);
  g_free (f);
}

static void
frames_free (CutepiAnimDec * s)
{
  if (s->frames) g_ptr_array_set_size (s->frames, 0);
  if (s->a_cur) { frame_info_free (s->a_cur); s->a_cur = NULL; }
  if (s->a_cur_ba) { g_byte_array_unref (s->a_cur_ba); s->a_cur_ba = NULL; }
}

/* ---- PNG chunks (APNG) --------------------------------------------------------- */

static void
append_chunk (GByteArray * a, const char *type, const guint8 * body, guint32 len)
{
  static guint32 table[256];
  static gsize once;
  if (g_once_init_enter (&once)) {
    for (guint32 n = 0; n < 256; n++) {
      guint32 c = n;
      for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
      table[n] = c;
    }
    g_once_init_leave (&once, 1);
  }
  guint8 hdr[8];
  GST_WRITE_UINT32_BE (hdr, len);
  memcpy (hdr + 4, type, 4);
  g_byte_array_append (a, hdr, 8);
  if (len) g_byte_array_append (a, body, len);
  guint32 c = 0xffffffffu;
  for (int i = 0; i < 4; i++) c = table[(c ^ (guint8) type[i]) & 0xff] ^ (c >> 8);
  for (guint32 i = 0; i < len; i++) c = table[(c ^ body[i]) & 0xff] ^ (c >> 8);
  guint8 crc[4];
  GST_WRITE_UINT32_BE (crc, c ^ 0xffffffffu);
  g_byte_array_append (a, crc, 4);
}

static gboolean
apng_decode (worker * wk, const frame_info * f, guint8 * px, int stride)
{
  CutepiAnimDec *s = wk->s;
  gsize plen = 0;
  const guint8 *pdata = g_bytes_get_data (f->payload, &plen);

  /* Fast path: straight from the frame's zlib stream (no PNG rebuild, no CRC). */
  if (!s->a_fast_blocked && s->a_bit_depth == 8 && s->a_comp == 0 && s->a_filt == 0 && s->a_interlace == 0 &&
      (s->a_color_type == 2 || s->a_color_type == 6)) {
    FastPngSlice sl = { 0, plen };
    if (fast_png_decode_raw_rgba (&wk->png_scratch, pdata, &sl, 1, f->w, f->h, s->a_color_type, px, stride))
      return TRUE;
  }

  if (!L.png && !wk->png_pipe) {
    GError *err = NULL;
    wk->png_pipe = gst_parse_launch ("appsrc name=s format=time ! pngdec ! videoconvert ! "
        "video/x-raw,format={RGBA,RGB} ! appsink name=k sync=false", &err);
    if (!wk->png_pipe) {
      GST_ERROR_OBJECT (s, "APNG frame decoder: %s", err ? err->message : "?");
      g_clear_error (&err);
      return FALSE;
    }
    wk->png_src = gst_bin_get_by_name (GST_BIN (wk->png_pipe), "s");
    wk->png_sink = gst_bin_get_by_name (GST_BIN (wk->png_pipe), "k");
    gst_object_unref (wk->png_src);
    gst_object_unref (wk->png_sink);
    gst_element_set_state (wk->png_pipe, GST_STATE_PLAYING);
  }
  if (!wk->png_tmp)
    wk->png_tmp = g_byte_array_sized_new (128 + (s->apng_head ? s->apng_head->len : 0) + plen);
  else
    g_byte_array_set_size (wk->png_tmp, 0);
  GByteArray *png = wk->png_tmp;
  static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
  g_byte_array_append (png, sig, 8);
  guint8 ihdr[13];
  memcpy (ihdr, s->a_ihdr, 13);
  GST_WRITE_UINT32_BE (ihdr, f->w);
  GST_WRITE_UINT32_BE (ihdr + 4, f->h);
  append_chunk (png, "IHDR", ihdr, 13);
  if (s->apng_head && s->apng_head->len)
    g_byte_array_append (png, s->apng_head->data, s->apng_head->len);
  append_chunk (png, "IDAT", pdata, (guint32) plen);
  append_chunk (png, "IEND", NULL, 0);

  if (L.png) {
    cutepi_png_image im = { 0 };
    im.version = CUTEPI_PNG_IMAGE_VERSION;
    gboolean ok = L.png_begin (&im, png->data, png->len) && im.width == f->w && im.height == f->h;
    if (ok) {
      im.flags |= 4;            /* PNG_IMAGE_FLAG_16BIT_sRGB: else 16-bit pixels are taken for linear light */
      im.format = CUTEPI_PNG_FORMAT_RGBA;
      ok = L.png_finish (&im, NULL, px, stride, NULL);
    }
    if (!ok) GST_WARNING_OBJECT (s, "APNG frame: %s", im.message);
    L.png_free (&im);
    return ok;
  }

  GstBuffer *b = gst_buffer_new_memdup (png->data, png->len);
  GstCaps *c = gst_caps_new_simple ("image/png", "width", G_TYPE_INT, f->w, "height", G_TYPE_INT, f->h,
      "framerate", GST_TYPE_FRACTION, 0, 1, NULL);
  GstSample *in = gst_sample_new (b, c, NULL, NULL);
  gst_app_src_push_sample (GST_APP_SRC (wk->png_src), in);
  gst_sample_unref (in);
  gst_buffer_unref (b);
  gst_caps_unref (c);
  GstSample *out = gst_app_sink_try_pull_sample (GST_APP_SINK (wk->png_sink), 10 * GST_SECOND);
  if (!out) return FALSE;
  GstVideoInfo vi; GstVideoFrame fr;
  gboolean ok = gst_video_info_from_caps (&vi, gst_sample_get_caps (out)) && (guint) vi.width == f->w &&
      (guint) vi.height == f->h && gst_video_frame_map (&fr, &vi, gst_sample_get_buffer (out), GST_MAP_READ);
  if (ok) {
    const guint8 *p = GST_VIDEO_FRAME_PLANE_DATA (&fr, 0);
    int st = GST_VIDEO_FRAME_PLANE_STRIDE (&fr, 0);
    gboolean rgb = GST_VIDEO_INFO_FORMAT (&vi) == GST_VIDEO_FORMAT_RGB;
    for (guint32 y = 0; y < f->h; y++) {
      guint8 *d = px + (gsize) y * stride;
      const guint8 *r = p + (gsize) y * st;
      if (!rgb) { memcpy (d, r, (gsize) f->w * 4); continue; }
      guint32 x = 0;
#ifdef __aarch64__
      uint8x16_t a = vdupq_n_u8 (255);
      for (; x + 16 <= f->w; x += 16) {
        uint8x16x3_t v = vld3q_u8 (r + x * 3);
        uint8x16x4_t o = { { v.val[0], v.val[1], v.val[2], a } };
        vst4q_u8 (d + x * 4, o);
      }
#endif
      for (; x < f->w; x++) {
        d[x * 4] = r[x * 3]; d[x * 4 + 1] = r[x * 3 + 1]; d[x * 4 + 2] = r[x * 3 + 2]; d[x * 4 + 3] = 255;
      }
    }
    gst_video_frame_unmap (&fr);
  }
  gst_sample_unref (out);
  return ok;
}

/* ---- GIF -------------------------------------------------------------------------- */

static gboolean
gif_decode (const frame_info * f, guint8 * px)
{
  gsize plen = 0;
  const guint8 *lzw = g_bytes_get_data (f->payload, &plen);
  if (plen < 17) return FALSE; /* 1 min byte + 16 zero pad */
  int min = lzw[0];
  if (min < 2 || min > 11) return FALSE;
  gsize npx = (gsize) f->sw * f->sh;
  guint8 *idx = f->interlace ? g_malloc (npx) : px;
  guint8 fill = (guint8) (f->trans >= 0 ? f->trans : 0);

  guint32 pos[4096];   /* 24 KB of stack: thread-local storage in a plugin costs a call per access */
  guint16 len[4096];
  int clear = 1 << min, eoi = clear + 1, next = clear + 2, size = min + 1, old = -1;
  gsize n = plen - 17;
  guint64 acc = 0, left = (guint64) n * 8;
  int bits = 0;
  const guint8 *q = lzw + 1;
  gsize out = 0, prev = 0, plen_str = 0;
  for (;;) {
    if (bits < size) {
      guint64 v;
      memcpy (&v, q, 8);
      acc |= GUINT64_FROM_LE (v) << bits;
      q += (63 - bits) >> 3;
      bits |= 56;
    }
    if (left < (guint64) size) break;
    left -= size;
    int code = acc & ((1 << size) - 1);
    acc >>= size; bits -= size;
    if (code == clear) { next = clear + 2; size = min + 1; old = -1; continue; }
    if (code == eoi) break;
    if (out >= npx) break;
    if (old < 0) {
      if (code >= clear) break;
      prev = out; plen_str = 1;
      idx[out++] = (guint8) code;
      old = code;
      continue;
    }
    if (code > next || (code == next && next >= 4096)) break;
    guint8 *dp = idx + out;
    gsize l = 1;
    if (code < clear) dp[0] = (guint8) code;
    else {
      gsize src = code < next ? pos[code] : prev;
      l = code < next ? len[code] : plen_str + 1;
      const guint8 *sp = idx + src;
      if (l > npx - out) { for (gsize k = 0; k < npx - out; k++) dp[k] = sp[k]; out = npx; break; }
      if (out - src == 1 && (code < next || plen_str == 1))
        memset (dp, sp[0], l);
      else if (out - src >= 16 && out + l + 15 < npx)
        for (gsize k = 0; k < l; k += 16) memcpy (dp + k, sp + k, 16);
      else if (out - src >= 8 && out + l + 7 < npx)
        for (gsize k = 0; k < l; k += 8) memcpy (dp + k, sp + k, 8);
      else
        for (gsize k = 0; k < l; k++) dp[k] = sp[k];
    }
    if (next < 4096) {
      pos[next] = (guint32) prev; len[next] = (guint16) (plen_str + 1); next++;
      if (next == (1 << size) && size < 12) size++;
    }
    prev = out; plen_str = l; out += l;
    old = code;
  }
  /* Fill any unwritten tail (short/damaged stream, or <=15B overrun from fast copy). */
  if (out < npx)
    memset (idx + out, fill, npx - out);
  if (!f->interlace) return TRUE;
  static const guint32 start[4] = { 0, 4, 2, 1 }, step[4] = { 8, 8, 4, 2 };
  guint32 row = 0;
  for (int pass = 0; pass < 4; pass++)
    for (guint32 y = start[pass]; y < f->sh && row < f->sh; y += step[pass], row++)
      memcpy (px + (gsize) y * f->sw, idx + (gsize) row * f->sw, f->sw);
  g_free (idx);
  return TRUE;
}

static inline void
gif_build_lut (const frame_info * f, guint32 lut[256])
{
  const guint8 *pal = f->pal;
  for (int i = 0; i < 256; i++) {
    guint8 c[4] = { 0, 0, 0, 255 };
    if (i < f->pal_n) { c[0] = pal[i * 3]; c[1] = pal[i * 3 + 1]; c[2] = pal[i * 3 + 2]; }
    memcpy (&lut[i], c, 4);
  }
}

static inline void
gif_expand_opaque_row (guint32 * d, const guint8 * p, guint32 w, const guint32 lut[256])
{
  guint32 x = 0;
  for (; x + 4 <= w; x += 4) {
    d[x + 0] = lut[p[x + 0]];
    d[x + 1] = lut[p[x + 1]];
    d[x + 2] = lut[p[x + 2]];
    d[x + 3] = lut[p[x + 3]];
  }
  for (; x < w; x++) d[x] = lut[p[x]];
}

#if defined(__x86_64__) || defined(__i386__)
static __attribute__((target("sse2"))) void
gif_composite_trans_sse2 (guint32 * d, const guint32 * b, const guint8 * p, guint32 w, guint8 trans,
    const guint32 lut[256], gboolean in_place)
{
  guint32 x = 0;
  __m128i vt = _mm_set1_epi8 ((char) trans);
  for (; x + 16 <= w; x += 16) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (p + x));
    int mask = _mm_movemask_epi8 (_mm_cmpeq_epi8 (v, vt));
    if (mask == 0xFFFF) {
      if (!in_place) {
        _mm_storeu_si128 ((__m128i *) (d + x + 0), _mm_loadu_si128 ((const __m128i *) (b + x + 0)));
        _mm_storeu_si128 ((__m128i *) (d + x + 4), _mm_loadu_si128 ((const __m128i *) (b + x + 4)));
        _mm_storeu_si128 ((__m128i *) (d + x + 8), _mm_loadu_si128 ((const __m128i *) (b + x + 8)));
        _mm_storeu_si128 ((__m128i *) (d + x + 12), _mm_loadu_si128 ((const __m128i *) (b + x + 12)));
      }
      continue;
    }
    if (mask == 0) {
      gif_expand_opaque_row (d + x, p + x, 16, lut);
      continue;
    }
    if (in_place) {
      for (int k = 0; k < 16; k++)
        if (p[x + k] != trans) d[x + k] = lut[p[x + k]];
    } else {
      for (int k = 0; k < 16; k++)
        d[x + k] = p[x + k] != trans ? lut[p[x + k]] : b[x + k];
    }
  }
  if (in_place) {
    for (; x < w; x++) if (p[x] != trans) d[x] = lut[p[x]];
  } else {
    for (; x < w; x++) d[x] = p[x] != trans ? lut[p[x]] : b[x];
  }
}
#endif

static void
gif_composite_row (const frame_info * f, const guint32 lut[256], guint32 * d, const guint32 * b, const guint8 * p)
{
  gboolean in_place = b == d;
  if (f->trans < 0) {
    gif_expand_opaque_row (d, p, f->w, lut);
    return;
  }
#if defined(__x86_64__) || defined(__i386__)
  if (L.cpu_sse2) {
    gif_composite_trans_sse2 (d, b, p, f->w, (guint8) f->trans, lut, in_place);
    return;
  }
#endif
  if (in_place) {
    for (guint32 x = 0; x < f->w; x++)
      if (p[x] != f->trans) d[x] = lut[p[x]];
  } else {
    for (guint32 x = 0; x < f->w; x++) d[x] = p[x] != f->trans ? lut[p[x]] : b[x];
  }
}

/* The columns one bit of slot.dirty stands for: 64 bits cover the width. */
static inline guint32
dirty_block (guint32 w)
{
  return MAX (64, (w / 64 + 16) & ~15u);
}

static void
gif_find_dirty (const frame_info * f, slot * sl)
{
  guint32 bw = dirty_block (f->w);
  guint64 solid = 0x0101010101010101ull * (guint8) f->trans;
  sl->dirty = g_renew (guint64, sl->dirty, f->h);
  for (guint32 y = 0; y < f->h; y++) {
    const guint8 *p = sl->px + (gsize) y * f->sw;
    guint64 bits = 0;
    for (guint32 x = 0, b = 0; x < f->w; x += bw, b++) {
      guint32 n = MIN (bw, f->w - x), i = 0;
      guint64 any = f->trans < 0;
      for (; i + 8 <= n; i += 8) {
        guint64 v;
        memcpy (&v, p + x + i, 8);
        any |= v ^ solid;
      }
      for (; i < n; i++) any |= p[x + i] ^ (guint8) f->trans;
      if (any) bits |= G_GUINT64_CONSTANT (1) << b;
    }
    sl->dirty[y] = bits;
  }
}

/* The frame lies inside the picture. Written without f->x + f->w, which wraps for the 32-bit values of an APNG. */
static gboolean
frame_fits (const CutepiAnimDec * s, const frame_info * f)
{
  guint w = (guint) s->w, h = (guint) s->h;
  return f->w <= w && f->x <= w - f->w && f->h <= h && f->y <= h - f->h;
}

/* ---- Incremental Parsers (GIF, APNG, WebP) ------------------------------------- */

static gboolean
gif_find_blocks_end (const guint8 * d, gsize len, gsize start, gsize * end_out, gsize * scan_out)
{
  gsize p = start;
  while (p < len) {
    guint8 n = d[p];
    if (!n) { *end_out = p + 1; if (scan_out) *scan_out = p + 1; return TRUE; }
    if (p + 1 + n > len) { if (scan_out) *scan_out = p; return FALSE; }
    p += 1 + n;
  }
  if (scan_out) *scan_out = p;
  return FALSE;
}

static void
gif_parse_more (CutepiAnimDec * s, gboolean at_eos, GPtrArray * new_frames)
{
  const guint8 *d = s->data->data;
  gsize len = s->data->len;
  gsize pos = s->parse_pos;

  if (!s->hdr_done) {
    if (len - pos < 13) { if (at_eos) s->parse_err = TRUE; return; }
    if (memcmp (d + pos, "GIF8", 4)) { s->parse_err = TRUE; return; }
    s->w = GST_READ_UINT16_LE (d + pos + 6); s->h = GST_READ_UINT16_LE (d + pos + 8);
    if (s->w <= 0 || s->h <= 0 || (guint64) s->w * s->h > MAX_PIXELS) { s->parse_err = TRUE; return; }
    guint8 flags = d[pos + 10];
    gsize need = 13;
    int gpal_n = 0;
    if (flags & 0x80) { gpal_n = 2 << (flags & 7); need += (gsize) 3 * gpal_n; }
    if (len - pos < need) { if (at_eos) s->parse_err = TRUE; return; }
    if (gpal_n) memcpy (s->g_pal, d + pos + 13, (gsize) 3 * gpal_n);
    s->g_pal_n = gpal_n;
    s->loops = 1;
    s->g_dispose = 0;
    s->g_trans = -1;
    s->g_delay = 0;
    s->g_scan_pos = 0;
    s->hdr_done = TRUE;
    pos += need;
  }

  while (pos < len && !s->parse_done && !s->parse_err) {
    guint8 b = d[pos];
    if (b == 0x3b) { s->parse_done = TRUE; s->g_scan_pos = 0; pos++; break; }
    if (b == 0x21) {
      if (pos + 2 > len) break;
      guint8 label = d[pos + 1];
      gsize scan = s->g_scan_pos > pos + 2 ? s->g_scan_pos : pos + 2;
      gsize bend = 0;
      if (!gif_find_blocks_end (d, len, scan, &bend, &s->g_scan_pos)) break;
      s->g_scan_pos = 0;
      gsize blen = bend - (pos + 2);
      const guint8 *bd = d + pos + 2;
      if (label == 0xf9 && blen >= 5 && bd[0] >= 4) {
        guint8 pf = bd[1];
        s->g_dispose = (pf >> 2) & 7;
        s->g_delay = GST_READ_UINT16_LE (bd + 2);
        s->g_trans = pf & 1 ? bd[4] : -1;
      } else if (label == 0xff && blen >= 16 && bd[0] == 11 && !memcmp (bd + 1, "NETSCAPE2.0", 11) &&
          bd[12] >= 3 && bd[13] == 1) {
        s->loops = GST_READ_UINT16_LE (bd + 14);
      }
      pos = bend;
      continue;
    }
    if (b != 0x2c) { s->parse_done = TRUE; s->g_scan_pos = 0; break; }
    if (pos + 10 > len) break;
    const guint8 *im = d + pos + 1;
    guint32 fx = GST_READ_UINT16_LE (im), fy = GST_READ_UINT16_LE (im + 2);
    guint32 sw = GST_READ_UINT16_LE (im + 4), sh = GST_READ_UINT16_LE (im + 6);
    if ((guint64) sw * sh > MAX_PIXELS) { s->parse_err = TRUE; break; }
    guint8 ff = im[8];
    int lpal_n = (ff & 0x80) ? (2 << (ff & 7)) : 0;
    gsize pal_bytes = (gsize) 3 * lpal_n;
    if (pos + 10 + pal_bytes + 1 > len) break;
    gsize lzw_start = pos + 10 + pal_bytes;
    gsize scan = s->g_scan_pos > lzw_start + 1 ? s->g_scan_pos : lzw_start + 1;
    gsize bend = 0;
    gboolean complete = gif_find_blocks_end (d, len, scan, &bend, &s->g_scan_pos);
    if (!complete && !at_eos) break;
    s->g_scan_pos = 0;
    if (!complete) bend = len;

    frame_info *f = g_new0 (frame_info, 1);
    f->sw = sw; f->sh = sh;
    f->interlace = (ff & 0x40) != 0;
    if (lpal_n) { memcpy (f->pal, d + pos + 10, pal_bytes); f->pal_n = lpal_n; }
    else { memcpy (f->pal, s->g_pal, (gsize) 3 * s->g_pal_n); f->pal_n = s->g_pal_n; }
    f->x = MIN (fx, (guint32) s->w); f->y = MIN (fy, (guint32) s->h);
    f->w = MIN (f->sw, (guint32) s->w - f->x); f->h = MIN (f->sh, (guint32) s->h - f->y);
    f->dur = (s->g_delay < 2 ? 10 : s->g_delay) * (GST_SECOND / 100);
    f->dispose = s->g_dispose == 2 ? 1 : s->g_dispose == 3 ? 2 : 0;
    if (!s->frames_parsed && f->dispose == 2) f->dispose = 1;
    f->blend = s->g_trans >= 0;
    f->trans = s->g_trans;

    if (f->sw && f->sh && f->w && f->h && f->pal_n) {
      gsize lzw_bytes = 0;
      for (const guint8 *q = d + lzw_start + 1; q < d + bend && *q; q += 1 + *q)
        lzw_bytes += MIN ((gsize) *q, (gsize) (d + bend - q - 1));
      guint8 *raw = g_malloc (1 + lzw_bytes + 16);
      raw[0] = d[lzw_start];
      gsize off = 1;
      for (const guint8 *q = d + lzw_start + 1; q < d + bend && *q; q += 1 + *q) {
        gsize k = MIN ((gsize) *q, (gsize) (d + bend - q - 1));
        memcpy (raw + off, q + 1, k);
        off += k;
      }
      memset (raw + off, 0, 16);
      f->payload = g_bytes_new_take (raw, 1 + lzw_bytes + 16);
      g_ptr_array_add (new_frames, f);
      s->frames_parsed++;
    } else {
      if (new_frames->len > 0) {
        ((frame_info *) g_ptr_array_index (new_frames, new_frames->len - 1))->dur += f->dur;
      } else {
        g_mutex_lock (&s->lock);
        if (s->frames->len > 0) {
          ((frame_info *) g_ptr_array_index (s->frames, s->frames->len - 1))->dur += f->dur;
          s->total_dur += f->dur;
        }
        g_mutex_unlock (&s->lock);
      }
      frame_info_free (f);
    }
    s->g_dispose = 0; s->g_trans = -1; s->g_delay = 0;
    pos = bend;
    if (at_eos && !complete) break;
  }

  s->parse_pos = pos;
  if (pos == len || pos >= 262144) {
    g_byte_array_remove_range (s->data, 0, (guint) pos);
    s->parse_pos = 0;
    if (s->g_scan_pos >= pos) s->g_scan_pos -= pos;
    else s->g_scan_pos = 0;
  }
  if (at_eos && !s->frames_parsed) s->parse_err = TRUE;
}

static void
apng_commit_cur (CutepiAnimDec * s, GPtrArray * new_frames)
{
  if (!s->a_cur) return;
  if (s->a_cur_ba && s->a_cur_ba->len > 0) {
    if (!s->a_alpha) s->a_cur->blend = 0;
    s->a_cur->payload = g_byte_array_free_to_bytes (s->a_cur_ba);
    s->a_cur_ba = NULL;
    g_ptr_array_add (new_frames, s->a_cur);
    s->frames_parsed++;
    s->a_cur = NULL;
  } else {
    frame_info_free (s->a_cur);
    s->a_cur = NULL;
    if (s->a_cur_ba) { g_byte_array_unref (s->a_cur_ba); s->a_cur_ba = NULL; }
  }
}

static void
apng_parse_more (CutepiAnimDec * s, gboolean at_eos, GPtrArray * new_frames)
{
  const guint8 *d = s->data->data;
  gsize len = s->data->len;
  gsize pos = s->parse_pos;

  if (!s->hdr_done) {
    if (len - pos < 33) { if (at_eos) s->parse_err = TRUE; return; }
    if (memcmp (d + pos + 12, "IHDR", 4) || GST_READ_UINT32_BE (d + pos + 8) != 13) { s->parse_err = TRUE; return; }
    s->w = (int) GST_READ_UINT32_BE (d + pos + 16);
    s->h = (int) GST_READ_UINT32_BE (d + pos + 20);
    if (s->w <= 0 || s->h <= 0 || (guint64) s->w * s->h > MAX_PIXELS) { s->parse_err = TRUE; return; }
    memcpy (s->a_ihdr, d + pos + 16, 13);
    s->a_bit_depth = d[pos + 24];
    s->a_color_type = d[pos + 25];
    s->a_comp = d[pos + 26];
    s->a_filt = d[pos + 27];
    s->a_interlace = d[pos + 28];
    s->a_alpha = (s->a_color_type & 4) != 0;
    s->a_before_idat = TRUE;
    if (!s->apng_head) s->apng_head = g_byte_array_new ();
    s->hdr_done = TRUE;
    pos += 33;
  }

  while (pos + 12 <= len && !s->parse_done && !s->parse_err) {
    guint32 clen = GST_READ_UINT32_BE (d + pos);
    if (clen > G_MAXUINT32 - 12 || (gsize) clen > len - pos - 12) break;
    const guint8 *type = d + pos + 4;
    const guint8 *body = d + pos + 8;

    if (!memcmp (type, "IEND", 4)) {
      apng_commit_cur (s, new_frames);
      s->parse_done = TRUE;
      pos += 12 + (gsize) clen;
      break;
    } else if (!memcmp (type, "acTL", 4) && clen >= 8) {
      s->a_actl_frames = GST_READ_UINT32_BE (body);
      s->loops = GST_READ_UINT32_BE (body + 4);
    } else if (!memcmp (type, "fcTL", 4) && clen >= 26) {
      apng_commit_cur (s, new_frames);
      frame_info *f = g_new0 (frame_info, 1);
      f->w = GST_READ_UINT32_BE (body + 4);
      f->h = GST_READ_UINT32_BE (body + 8);
      f->x = GST_READ_UINT32_BE (body + 12);
      f->y = GST_READ_UINT32_BE (body + 16);
      f->sw = f->w; f->sh = f->h;
      guint16 dn = GST_READ_UINT16_BE (body + 20), dd = GST_READ_UINT16_BE (body + 22);
      f->dur = gst_util_uint64_scale (dn, GST_SECOND, dd ? dd : 100);
      if (!f->dur) f->dur = GST_SECOND / 100;
      f->dispose = body[24] <= 2 ? body[24] : 0;
      f->blend = body[25] == 1;
      if (!f->w || !f->h || !frame_fits (s, f) ||
          (guint64) f->sw * f->sh > MAX_PIXELS) {
        frame_info_free (f);
        s->parse_err = TRUE;
        break;
      }
      if (!s->frames_parsed && f->dispose == 2) f->dispose = 1;
      s->a_cur = f;
      s->a_cur_ba = g_byte_array_new ();
    } else if (!memcmp (type, "IDAT", 4)) {
      s->a_before_idat = FALSE;
      if (!s->a_cur && !s->frames_parsed && !s->a_actl_frames) {  /* in an animation: a picture for old viewers only */
        frame_info *f = g_new0 (frame_info, 1);
        f->w = f->sw = (guint32) s->w; f->h = f->sh = (guint32) s->h;
        f->dur = GST_SECOND / 100;
        s->a_cur = f;
        s->a_cur_ba = g_byte_array_new ();
      }
      if (s->a_cur && clen) g_byte_array_append (s->a_cur_ba, body, clen);
    } else if (!memcmp (type, "fdAT", 4)) {
      if (s->a_cur && clen >= 4) g_byte_array_append (s->a_cur_ba, body + 4, clen - 4);
    } else if (s->a_before_idat && !s->frames_parsed && (!memcmp (type, "PLTE", 4) || !memcmp (type, "tRNS", 4))) {
      /* Only before the first frame: from then on the workers read them. Not the colour chunks: libpng would change the
       * pixels to sRGB, which FFmpeg does not. */
      char t[5] = { type[0], type[1], type[2], type[3], 0 };
      if (type[0] == 't') { s->a_alpha = TRUE; s->a_fast_blocked = TRUE; }
      append_chunk (s->apng_head, t, body, clen);
    }
    pos += 12 + (gsize) clen;
  }

  s->parse_pos = pos;
  if (pos == len || pos >= 262144) {
    g_byte_array_remove_range (s->data, 0, (guint) pos);
    s->parse_pos = 0;
  }
  if (at_eos) {
    apng_commit_cur (s, new_frames);
    if (!s->frames_parsed) s->parse_err = TRUE;
  }
}

static inline guint32
rd24le (const guint8 * p)
{
  return (guint32) p[0] | ((guint32) p[1] << 8) | ((guint32) p[2] << 16);
}

static gboolean
webp_payload_has_alpha (const guint8 * p, gsize len)
{
  gsize o = 0;
  while (o + 8 <= len) {
    guint32 sz = GST_READ_UINT32_LE (p + o + 4);
    gsize pad = (gsize) sz + (sz & 1u);
    if (pad > len - o - 8) break;
    if (!memcmp (p + o, "ALPH", 4)) return TRUE;
    if (!memcmp (p + o, "VP8L", 4) && sz >= 5 && p[o + 8] == 0x2f)
      return ((p[o + 12] >> 4) & 1) != 0;
    o += 8 + pad;
  }
  return FALSE;
}

static void
webp_parse_more (CutepiAnimDec * s, gboolean at_eos, GPtrArray * new_frames)
{
  if (s->w_still_mode) {
    if (!at_eos) return;
    if (s->data->len >= 12)
      GST_WRITE_UINT32_LE (s->data->data + 4, (guint32) (s->data->len - 8));
    WebPData wd = { s->data->data, s->data->len };
    WebPDemuxer *dm = L.webp_demux (&wd, 0, NULL, WEBP_DEMUX_ABI_VERSION);
    if (!dm) { s->parse_err = TRUE; return; }
    s->w = L.webp_demux_get (dm, WEBP_FF_CANVAS_WIDTH);
    s->h = L.webp_demux_get (dm, WEBP_FF_CANVAS_HEIGHT);
    if (s->w <= 0 || s->h <= 0 || (guint64) s->w * s->h > MAX_PIXELS) {
      L.webp_demux_delete (dm); s->parse_err = TRUE; return;
    }
    WebPIterator it;
    if (L.webp_get_frame (dm, 1, &it)) {
      frame_info *f = g_new0 (frame_info, 1);
      f->x = it.x_offset; f->y = it.y_offset; f->w = f->sw = it.width; f->h = f->sh = it.height;
      f->dur = (GstClockTime) MAX (it.duration, 10) * GST_MSECOND;
      f->dispose = it.dispose_method == WEBP_MUX_DISPOSE_BACKGROUND ? 1 : 0;
      f->blend = it.blend_method == WEBP_MUX_BLEND && it.has_alpha;
      f->payload = g_bytes_new (it.fragment.bytes, it.fragment.size);
      L.webp_release_iter (&it);
      if (frame_fits (s, f)) {
        g_ptr_array_add (new_frames, f);
        s->frames_parsed++;
      } else {
        frame_info_free (f);
      }
    }
    L.webp_demux_delete (dm);
    if (!s->frames_parsed) s->parse_err = TRUE;
    s->parse_done = TRUE;
    return;
  }

  const guint8 *d = s->data->data;
  gsize len = s->data->len;
  gsize pos = s->parse_pos;
  if (!s->hdr_done) {
    if (len - pos < 12) { if (at_eos) s->parse_err = TRUE; return; }
    if (memcmp (d + pos, "RIFF", 4) || memcmp (d + pos + 8, "WEBP", 4)) { s->parse_err = TRUE; return; }
    s->hdr_done = TRUE;
    pos += 12;
  }

  while (pos + 8 <= len && !s->parse_err) {
    const guint8 *cc = d + pos;
    guint32 sz = GST_READ_UINT32_LE (d + pos + 4);
    if (!s->w_is_anim && (!memcmp (cc, "VP8 ", 4) || !memcmp (cc, "VP8L", 4) || !memcmp (cc, "ALPH", 4))) {
      guint8 hdr[12] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P' };
      if (pos > 0) g_byte_array_remove_range (s->data, 0, (guint) pos);
      s->parse_pos = 0;
      g_byte_array_prepend (s->data, hdr, 12);
      GST_WRITE_UINT32_LE (s->data->data + 4, (guint32) (s->data->len - 8));
      s->w_still_mode = TRUE;
      if (at_eos) webp_parse_more (s, TRUE, new_frames);
      return;
    }
    gsize pad = (gsize) sz + (sz & 1u);
    if (pad > len - pos - 8) break;
    const guint8 *body = d + pos + 8;
    if (!s->w_is_anim && !memcmp (cc, "VP8X", 4) && sz >= 10) {     /* only the first: the pictures have its size */
      s->w_is_anim = (body[0] & 2) != 0;
      s->w = (int) (1 + rd24le (body + 4));
      s->h = (int) (1 + rd24le (body + 7));
      if (s->w <= 0 || s->h <= 0 || (guint64) s->w * s->h > MAX_PIXELS) { s->parse_err = TRUE; break; }
      if (!s->w_is_anim) {
        guint8 hdr[12] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P' };
        if (pos > 0) g_byte_array_remove_range (s->data, 0, (guint) pos);
        s->parse_pos = 0;
        g_byte_array_prepend (s->data, hdr, 12);
        s->w_still_mode = TRUE;
        if (at_eos) webp_parse_more (s, TRUE, new_frames);
        return;
      }
    } else if (!memcmp (cc, "ANIM", 4) && sz >= 6) {
      s->loops = GST_READ_UINT16_LE (body + 4);
    } else if (!memcmp (cc, "ANMF", 4) && sz >= 16) {
      frame_info *f = g_new0 (frame_info, 1);
      f->x = 2 * rd24le (body);
      f->y = 2 * rd24le (body + 3);
      f->w = f->sw = 1 + rd24le (body + 6);
      f->h = f->sh = 1 + rd24le (body + 9);
      guint32 dur_ms = rd24le (body + 12);
      guint8 flags = body[15];
      f->dur = (GstClockTime) MAX (dur_ms, 10) * GST_MSECOND;
      f->dispose = (flags & 1) ? 1 : 0;
      gboolean blend_flag = !(flags & 2);
      const guint8 *pay = body + 16;
      gsize plen = sz - 16;
      f->blend = !s->w_prev_clear && blend_flag && webp_payload_has_alpha (pay, plen);
      if (s->w <= 0 || s->h <= 0 || !frame_fits (s, f) ||
          (guint64) f->sw * f->sh > MAX_PIXELS) {
        frame_info_free (f);
        s->parse_err = TRUE;
        break;
      }
      s->w_prev_clear = (f->dispose == 1 && f->x == 0 && f->y == 0 && (int) f->w == s->w && (int) f->h == s->h);
      f->payload = g_bytes_new (pay, plen);
      g_ptr_array_add (new_frames, f);
      s->frames_parsed++;
    }
    pos += 8 + pad;
  }
  s->parse_pos = pos;
  if (pos == len || pos >= 262144) {
    g_byte_array_remove_range (s->data, 0, (guint) pos);
    s->parse_pos = 0;
  }
  if (at_eos) {
    if (!s->frames_parsed) s->parse_err = TRUE;
    s->parse_done = TRUE;
  }
}

/* gif_find_dirty for RGBA patches, for frames that change up to a quarter of the picture (area pixels). With more, keeping
 * the patch and older pictures only takes cache and memory. */
static void
rgba_find_dirty (const frame_info * f, slot * sl, gsize area)
{
  guint32 bw = dirty_block (f->w);
  sl->dirty = g_renew (guint64, sl->dirty, f->h);
  for (guint32 step = 16; step; step = step == 16 ? 1 : 0) {   /* a sixteenth of the rows tells most of the dense ones */
    sl->n_dirty = 0;
    for (guint32 y = 0; y < f->h; y += step) {
      const guint8 *p = sl->px + (gsize) y * f->w * 4;
      guint64 bits = 0;
      for (guint32 b = 0; b * bw < f->w; b++) {
        guint32 x = b * bw, end = MIN (x + bw, f->w), px;
        guint64 any = 0, v[2];
        for (; x + 4 <= end; x += 4) {
          memcpy (v, p + (gsize) x * 4, 16);
          any |= v[0] | v[1];
        }
        for (; x < end; x++) {
          memcpy (&px, p + (gsize) x * 4, 4);
          any |= px;
        }
        if (any & GUINT64_FROM_LE (G_GUINT64_CONSTANT (0xFF000000FF000000))) {
          bits |= (guint64) 1 << b;
          sl->n_dirty += bw * step;
        }
      }
      sl->dirty[y] = bits;
      if (sl->n_dirty > area / 4) {
        g_clear_pointer (&sl->dirty, g_free);
        return;
      }
    }
  }
}

/* ---- decode workers and the in-order compositor ------------------------------- */

static gpointer
worker_main (gpointer d)
{
  worker *wk = d;
  CutepiAnimDec *s = wk->s;
  g_mutex_lock (&s->lock);
  for (;;) {
    while (!s->quit && (s->next_decode >= (int) s->frames->len || s->ring[s->next_decode % s->ring_size].state != 0))
      g_cond_wait (&s->cond, &s->lock);
    if (s->quit) break;
    int i = s->next_decode++;
    slot *sl = &s->ring[i % s->ring_size];
    sl->idx = i; sl->state = 1; sl->gen = s->gen;
    guint gen = s->gen;
    const frame_info *f = g_ptr_array_index (s->frames, i);
    const frame_info *prev_f = i > 0 ? g_ptr_array_index (s->frames, i - 1) : NULL;
    GstBufferPool *pool = s->pool;
    g_mutex_unlock (&s->lock);

    GstBuffer *buf = NULL;
    GstMapInfo bm;
    guint8 *px = NULL;
    int stride = (int) f->w * 4;
    gboolean whole = f->x == 0 && f->y == 0 && (int) f->w == s->w && (int) f->h == s->h;
    gboolean can_direct = pool && !f->blend && f->dispose != 2 && (whole || (prev_f && !prev_f->dispose));

    g_clear_pointer (&sl->dirty, g_free);       /* another frame's */
    if (can_direct && gst_buffer_pool_acquire_buffer (pool, &buf, NULL) == GST_FLOW_OK) {
      GstVideoMeta *vm = gst_buffer_get_video_meta (buf);
      if (gst_buffer_map (buf, &bm, GST_MAP_WRITE)) {
        stride = vm ? vm->stride[0] : s->w * 4;
        px = bm.data + (vm ? vm->offset[0] : 0) + (gsize) f->y * stride + (gsize) f->x * 4;
      } else gst_clear_buffer (&buf);
    }

    gboolean ok = FALSE;
    if (s->fmt == FMT_GIF) {
      gsize npx = (gsize) f->sw * f->sh;
      if (buf) {
        /* Parallel direct-to-output GIF decode + palette expansion across all workers! */
        if (npx > wk->gif_idx_cap) {
          wk->gif_idx_buf = g_realloc (wk->gif_idx_buf, npx);
          wk->gif_idx_cap = npx;
        }
        ok = gif_decode (f, wk->gif_idx_buf);
        if (ok) {
          guint32 lut[256];
          gif_build_lut (f, lut);
          for (guint32 y = 0; y < f->h; y++)
            gif_expand_opaque_row ((guint32 *) (px + (gsize) y * stride),
                wk->gif_idx_buf + (gsize) y * f->sw, f->w, lut);
        }
      } else {
        if (npx > sl->px_cap) {
          sl->px = g_realloc (sl->px, npx);
          sl->px_cap = npx;
        }
        ok = gif_decode (f, sl->px);
        if (ok) gif_find_dirty (f, sl);
      }
    } else {
      if (!buf) {
        gsize need = (gsize) f->sw * f->sh * 4;
        if (need > sl->px_cap) {
          sl->px = g_realloc (sl->px, need);
          sl->px_cap = need;
        }
        px = sl->px;
        stride = (int) f->w * 4;
      }
      if (s->fmt == FMT_WEBP) {
        gsize plen = 0;
        const guint8 *pdata = g_bytes_get_data (f->payload, &plen);
        int iw, ih;             /* a smaller picture than announced would leave old memory around it */
        ok = L.webp_info (pdata, plen, &iw, &ih) && iw == (int) f->w && ih == (int) f->h && L.webp_decode_rgba_into (pdata, plen, px, (gsize) stride * (f->h - 1) + (gsize) f->w * 4, stride) != NULL;
      } else {
        ok = apng_decode (wk, f, px, stride);
      }
      if (ok && !buf && f->blend) rgba_find_dirty (f, sl, (gsize) s->w * s->h);
    }

    if (buf) gst_buffer_unmap (buf, &bm);
    if (buf && !ok) gst_clear_buffer (&buf);

    g_mutex_lock (&s->lock);
    if (sl->gen == gen && s->gen == gen) { sl->state = ok ? 2 : -1; sl->buf = buf; }
    else { sl->state = 0; gst_clear_buffer (&buf); }
    g_cond_broadcast (&s->cond);
  }
  g_mutex_unlock (&s->lock);

  if (wk->png_pipe) {
    gst_element_set_state (wk->png_pipe, GST_STATE_NULL);
    gst_object_unref (wk->png_pipe);
    wk->png_pipe = NULL;
  }
  fast_png_scratch_free (&wk->png_scratch);
  if (wk->png_tmp) { g_byte_array_unref (wk->png_tmp); wk->png_tmp = NULL; }
  g_clear_pointer (&wk->gif_idx_buf, g_free);
  wk->gif_idx_cap = 0;
  return NULL;
}

static void canvas_drop (CutepiAnimDec * s, const GstBuffer * only);

static void
last_drop (CutepiAnimDec * s)
{
  if (!s->last) return;
  gst_buffer_unmap (s->last, &s->last_map);
  gst_buffer_unref (s->last);
  s->last = NULL;
  s->last_px = NULL;
}

static void
last_keep (CutepiAnimDec * s, GstBuffer * b)
{
  last_drop (s);
  GstVideoMeta *vm = gst_buffer_get_video_meta (b);
  if (!gst_buffer_map (b, &s->last_map, GST_MAP_READ)) return;
  s->last = gst_buffer_ref (b);
  s->last_px = s->last_map.data + (vm ? vm->offset[0] : 0);
  s->last_stride = vm ? vm->stride[0] : s->w * 4;
}

static void
workers_start (CutepiAnimDec * s)
{
  if (s->workers[0].thread) return;
  for (int i = 0; i < MAX_RING; i++) {
    s->ring[i].state = 0; s->ring[i].idx = -1;
  }
  /* Allocate s->saved lazily only when a frame uses dispose == 2 (saves 33 MB per 4K WebP/GIF/APNG cue). */
  s->ring_size = CLAMP (s->n_workers + 2, 4, 18) + (s->fmt == FMT_GIF ? N_KEEP : 0);
  s->next_decode = s->next_show = 0;
  s->prev = -1;
  s->quit = FALSE;
  int n = (s->have_eos && s->frames->len <= 1) ? 1 : s->n_workers;
  if (s->fmt == FMT_GIF && n > 12) n = 12;
  for (int i = 0; i < n; i++) {
    s->workers[i].s = s;
    s->workers[i].thread = g_thread_new ("animdec-decode", worker_main, &s->workers[i]);
  }
}

static void comp_workers_stop (CutepiAnimDec * s);

static void
workers_stop (CutepiAnimDec * s)
{
  comp_workers_stop (s);
  g_mutex_lock (&s->lock);
  s->quit = TRUE;
  g_cond_broadcast (&s->cond);
  g_mutex_unlock (&s->lock);
  for (int i = 0; i < MAX_WORKERS; i++)
    if (s->workers[i].thread) { g_thread_join (s->workers[i].thread); s->workers[i].thread = NULL; }
  for (int i = 0; i < MAX_RING; i++) {
    g_clear_pointer (&s->ring[i].px, g_free);
    g_clear_pointer (&s->ring[i].dirty, g_free);
    s->ring[i].px_cap = 0;
    gst_clear_buffer (&s->ring[i].buf);
  }
  last_drop (s);
  canvas_drop (s, NULL);
  g_clear_pointer (&s->saved, g_free);
  s->saved_cap = 0;
}

static void
workers_reset (CutepiAnimDec * s)
{
  g_mutex_lock (&s->lock);
  s->gen++;
  s->next_decode = (int) s->frames->len;
  for (int i = 0; i < s->ring_size; i++)
    if (s->ring[i].state != 1) { s->ring[i].state = 0; gst_clear_buffer (&s->ring[i].buf); }
  for (;;) {
    gboolean busy = FALSE;
    for (int i = 0; i < s->ring_size; i++) busy |= s->ring[i].state == 1;
    if (!busy) break;
    g_cond_wait (&s->cond, &s->lock);
  }
  int start_idx = 0;
  GstClockTime start_pts = 0, t = 0;
  GstClockTime target = s->segment.position;
  if (GST_CLOCK_TIME_IS_VALID (target) && target > 0) {
    for (guint k = 0; k < s->frames->len; k++) {
      const frame_info *fk = g_ptr_array_index (s->frames, k);
      const frame_info *fp = k > 0 ? g_ptr_array_index (s->frames, k - 1) : NULL;
      if (t > target) break;
      if (fk->x == 0 && fk->y == 0 && (int) fk->w == s->w && (int) fk->h == s->h && !fk->blend &&
          !(fp && fp->dispose == 2)) {
        start_idx = (int) k;
        start_pts = t;
      }
      t += fk->dur;
    }
  }
  s->next_decode = s->next_show = start_idx;
  s->pts = start_pts;
  s->prev = -1;
  last_drop (s);
  canvas_drop (s, NULL);
  g_cond_broadcast (&s->cond);
  g_mutex_unlock (&s->lock);
}

/* One pixel over another, straight alpha, with the rounding of libwebp's animation decoder or FFmpeg's APNG decoder. */
static inline void
blend_pixel (guint8 * d, const guint8 * b, const guint8 * p, gboolean webp)
{
  const guint sa = p[3], da = b[3];
  guint8 o[4];
  if (sa == 255 || sa == 0) {
    memmove (d, sa ? p : b, 4);
    return;
  }
  if (webp) {
    const guint f = (da * (256 - sa)) >> 8, oa = sa + f, scale = (1u << 24) / oa;
    for (int c = 0; c < 3; c++)
      o[c] = (guint8) (((p[c] * sa + b[c] * f) * scale) >> 24);
    o[3] = (guint8) oa;
  } else {
#define DIV255(x) ((((x) + 128) * 257) >> 16)
    const guint oa = sa + DIV255 ((255 - sa) * da);
    for (int c = 0; c < 3; c++)
      o[c] = (guint8) (da == 255 ? DIV255 (sa * p[c] + (255 - sa) * b[c])
          : (sa * p[c] * 255 + (255 - sa) * da * b[c]) / (255 * oa));
    o[3] = (guint8) oa;
#undef DIV255
  }
  memcpy (d, o, 4);
}

#if defined(__x86_64__) || defined(__i386__)
static __attribute__((target("avx2"))) void
composite_over_avx2_row (guint8 * d, const guint8 * b, const guint8 * p, int w, gboolean webp)
{
  int x = 0;
  __m256i amask = _mm256_set1_epi32 ((int) 0xFF000000u);
  __m256i zero = _mm256_setzero_si256 ();
  for (; x + 8 <= w; x += 8, d += 32, b += 32, p += 32) {
    __m256i vp = _mm256_loadu_si256 ((const __m256i *) p);
    __m256i pa = _mm256_and_si256 (vp, amask);
    __m256i is_opaque = _mm256_cmpeq_epi32 (pa, amask), is_zero = _mm256_cmpeq_epi32 (pa, zero);
    if ((guint32) _mm256_movemask_epi8 (is_opaque) == 0xFFFFFFFFu) {    /* without reading b from memory */
      _mm256_storeu_si256 ((__m256i *) d, vp);
      continue;
    }
    if ((guint32) _mm256_movemask_epi8 (is_zero) == 0xFFFFFFFFu && b == d)
      continue;
    if ((guint32) _mm256_movemask_epi8 (_mm256_or_si256 (is_opaque, is_zero)) == 0xFFFFFFFFu) {
      __m256i vb = _mm256_loadu_si256 ((const __m256i *) b);
      _mm256_storeu_si256 ((__m256i *) d, _mm256_blendv_epi8 (vb, vp, is_opaque));
      continue;
    }
    for (int k = 0; k < 32; k += 4)
      blend_pixel (d + k, b + k, p + k, webp);
  }
  for (; x < w; x++, d += 4, b += 4, p += 4)
    blend_pixel (d, b, p, webp);
}
#endif

static void
composite_row (guint8 * d, const guint8 * b, const guint8 * p, int w, gboolean over, gboolean webp)
{
  if (!over) { memcpy (d, p, (gsize) w * 4); return; }
  int x = 0;
#if defined(__x86_64__) || defined(__i386__)
  if (L.cpu_avx2) {
    composite_over_avx2_row (d, b, p, w, webp);
    return;
  }
#elif defined(__aarch64__)
  uint32x4_t amask = vdupq_n_u32 (0xFF000000u);
  for (; x + 4 <= w; x += 4, d += 16, b += 16, p += 16) {
    uint32x4_t vp = vreinterpretq_u32_u8 (vld1q_u8 (p));
    uint32x4_t pa = vandq_u32 (vp, amask);
    uint32x4_t is_op = vceqq_u32 (pa, amask), is_z = vceqzq_u32 (pa);
    if (vminvq_u32 (is_op) == 0xFFFFFFFFu) {    /* without reading b from memory */
      vst1q_u8 (d, vreinterpretq_u8_u32 (vp));
      continue;
    }
    if (b == d && vmaxvq_u32 (pa) == 0)
      continue;
    if (vminvq_u32 (vorrq_u32 (is_op, is_z)) == 0xFFFFFFFFu) {
      vst1q_u8 (d, vbslq_u8 (vreinterpretq_u8_u32 (is_op), vreinterpretq_u8_u32 (vp), vld1q_u8 (b)));
      continue;
    }
    for (int k = 0; k < 16; k += 4)
      blend_pixel (d + k, b + k, p + k, webp);
  }
#endif
  for (; x < w; x++, d += 4, b += 4, p += 4)
    blend_pixel (d, b, p, webp);
}

typedef enum {
  COMP_COPY_OUTSIDE = 0,
  COMP_WHOLE_ONLY = 1,
  COMP_PLAIN_FUSED = 2,
  COMP_GENERAL_FUSED = 3,
  COMP_INPLACE = 4,
  COMP_REPLAY = 5
} CompMode;

typedef struct {
  CompMode mode;
  anim_fmt fmt;
  int w, h;
  guint8 *dst;
  int dstride;
  const guint8 *last_px;
  int last_stride;
  guint8 *saved;
  const frame_info *f;
  const frame_info *p;
  const guint8 *patch;
  int pstride;
  const guint32 *lut;
  struct { const frame_info *f; const slot *sl; guint32 lut[256]; } *replay;
  int n_replay;
} CompArgs;

static void
comp_band (const CompArgs * a, int tid, int nt)
{
  int y0 = (a->h * tid) / nt;
  int y1 = (a->h * (tid + 1)) / nt;
  const frame_info *f = a->f;
  const frame_info *p = a->p;
  gsize row_bytes = (gsize) a->w * 4;
  gsize x_off = (gsize) f->x * 4;
  gsize x_end = (gsize) (f->x + f->w) * 4;

  switch (a->mode) {
    case COMP_COPY_OUTSIDE:
      for (int y = y0; y < y1; y++) {
        guint8 *d = a->dst + (gsize) y * a->dstride;
        const guint8 *b = a->last_px + (gsize) y * a->last_stride;
        if ((guint32) y < f->y || (guint32) y >= f->y + f->h) { memcpy (d, b, row_bytes); continue; }
        if (x_off) memcpy (d, b, x_off);
        if (x_end < row_bytes) memcpy (d + x_end, b + x_end, row_bytes - x_end);
      }
      break;

    case COMP_WHOLE_ONLY: {
      int fy0 = MAX (y0, (int) f->y);
      int fy1 = MIN (y1, (int) (f->y + f->h));
      for (int y = fy0; y < fy1; y++) {
        guint8 *d = a->dst + (gsize) y * a->dstride + x_off;
        const guint8 *pr = a->patch + (gsize) (y - (int) f->y) * a->pstride;
        if (a->fmt == FMT_GIF)
          gif_composite_row (f, a->lut, (guint32 *) d, (const guint32 *) d, pr);
        else
          composite_row (d, d, pr, (int) f->w, f->blend == 1, a->fmt == FMT_WEBP);
      }
      break;
    }

    case COMP_PLAIN_FUSED:
      for (int y = y0; y < y1; y++) {
        guint8 *d = a->dst + (gsize) y * a->dstride;
        const guint8 *b = a->last_px + (gsize) y * a->last_stride;
        if ((guint32) y < f->y || (guint32) y >= f->y + f->h) { memcpy (d, b, row_bytes); continue; }
        if (x_off) memcpy (d, b, x_off);
        const guint8 *pr = a->patch + (gsize) (y - (int) f->y) * a->pstride;
        if (a->fmt == FMT_GIF)
          gif_composite_row (f, a->lut, (guint32 *) (d + x_off), (const guint32 *) (b + x_off), pr);
        else
          composite_row (d + x_off, b + x_off, pr, (int) f->w, f->blend == 1, a->fmt == FMT_WEBP);
        if (x_end < row_bytes) memcpy (d + x_end, b + x_end, row_bytes - x_end);
      }
      break;

    case COMP_GENERAL_FUSED: {
      int sstride = a->w * 4;
      for (int y = y0; y < y1; y++) {
        guint8 *d = a->dst + (gsize) y * a->dstride;
        if (p && p->dispose == 2)
          memcpy (d, a->saved + (gsize) y * sstride, row_bytes);
        else if (a->last_px)
          memcpy (d, a->last_px + (gsize) y * a->last_stride, row_bytes);
        else
          memset (d, 0, row_bytes);
        if (p && p->dispose == 1 && (guint32) y >= p->y && (guint32) y < p->y + p->h)
          memset (d + (gsize) p->x * 4, 0, (gsize) p->w * 4);
        if (f->dispose == 2)
          memcpy (a->saved + (gsize) y * sstride, d, row_bytes);
        if ((guint32) y >= f->y && (guint32) y < f->y + f->h) {
          const guint8 *pr = a->patch + (gsize) (y - (int) f->y) * a->pstride;
          if (a->fmt == FMT_GIF)
            gif_composite_row (f, a->lut, (guint32 *) (d + x_off), (const guint32 *) (d + x_off), pr);
          else
            composite_row (d + x_off, d + x_off, pr, (int) f->w, f->blend == 1, a->fmt == FMT_WEBP);
        }
      }
      break;
    }

    case COMP_REPLAY:
      for (int y = y0; y < y1; y++)
        for (int k = 0; k < a->n_replay; k++) {
          const frame_info *rf = a->replay[k].f;
          guint32 fy = (guint32) y - rf->y, bw = dirty_block (rf->w);
          if ((guint32) y < rf->y || fy >= rf->h) continue;
          guint32 *d = (guint32 *) (a->dst + (gsize) y * a->dstride) + rf->x;
          const guint8 *pr = a->replay[k].sl->px + (gsize) fy * rf->sw * (a->fmt == FMT_GIF ? 1 : 4);
          for (guint64 bits = a->replay[k].sl->dirty[fy]; bits; bits &= bits - 1) {
            guint32 x = (guint32) __builtin_ctzll (bits) * bw;
            frame_info part = { .w = MIN (bw, rf->w - x), .trans = rf->trans };
            if (a->fmt != FMT_GIF)
              composite_row ((guint8 *) (d + x), (const guint8 *) (d + x), pr + x * 4, (int) part.w, TRUE, a->fmt == FMT_WEBP);
            else
              gif_composite_row (&part, a->replay[k].lut, d + x, d + x, pr + x);
          }
        }
      break;

    case COMP_INPLACE: {
      int sstride = a->w * 4;
      for (int y = y0; y < y1; y++) {
        guint8 *d = a->dst + (gsize) y * a->dstride;
        if (p && p->dispose == 1 && (guint32) y >= p->y && (guint32) y < p->y + p->h)
          memset (d + (gsize) p->x * 4, 0, (gsize) p->w * 4);
        if (f->dispose == 2)
          memcpy (a->saved + (gsize) y * sstride, d, row_bytes);
        if ((guint32) y >= f->y && (guint32) y < f->y + f->h) {
          const guint8 *pr = a->patch + (gsize) (y - (int) f->y) * a->pstride;
          if (a->fmt == FMT_GIF)
            gif_composite_row (f, a->lut, (guint32 *) (d + x_off), (const guint32 *) (d + x_off), pr);
          else
            composite_row (d + x_off, d + x_off, pr, (int) f->w, f->blend == 1, a->fmt == FMT_WEBP);
        }
      }
      break;
    }
  }
}

static gpointer
comp_worker_main (gpointer data)
{
  CompWorker *cw = data;
  CutepiAnimDec *s = cw->s;
  guint seen_gen = 0;
  g_mutex_lock (&s->comp_lock);
  for (;;) {
    while (!s->comp_quit && s->comp_gen == seen_gen)
      g_cond_wait (&s->comp_cond_work, &s->comp_lock);
    if (s->comp_quit) break;
    seen_gen = s->comp_gen;
    int nt = s->comp_nthreads;
    const CompArgs *a = s->comp_args;
    g_mutex_unlock (&s->comp_lock);

    if (cw->tid < nt)
      comp_band (a, cw->tid, nt);

    g_mutex_lock (&s->comp_lock);
    if (--s->comp_active == 0)
      g_cond_signal (&s->comp_cond_done);
  }
  g_mutex_unlock (&s->comp_lock);
  return NULL;
}

static void
comp_workers_ensure (CutepiAnimDec * s, int nt)
{
  if (s->comp_workers[1].thread || nt <= 1) return;
  g_mutex_lock (&s->comp_lock);
  s->comp_quit = FALSE;
  for (int i = 1; i < nt; i++) {
    s->comp_workers[i].s = s;
    s->comp_workers[i].tid = i;
    s->comp_workers[i].thread = g_thread_new ("animdec-comp", comp_worker_main, &s->comp_workers[i]);
  }
  g_mutex_unlock (&s->comp_lock);
}

static void
comp_workers_stop (CutepiAnimDec * s)
{
  g_mutex_lock (&s->comp_lock);
  s->comp_quit = TRUE;
  g_cond_broadcast (&s->comp_cond_work);
  g_mutex_unlock (&s->comp_lock);
  for (int i = 1; i < MAX_COMP_THREADS; i++) {
    if (s->comp_workers[i].thread) {
      g_thread_join (s->comp_workers[i].thread);
      s->comp_workers[i].thread = NULL;
    }
  }
  s->comp_quit = FALSE;
  s->comp_gen = 0;              /* new threads start from 0 */
}

static void
comp_dispatch (CutepiAnimDec * s, const CompArgs * args)
{
  int nt = (args->h >= 240 && s->n_workers > 1) ? CLAMP (s->n_workers, 1, MAX_COMP_THREADS) : 1;
  if (nt <= 1) {
    comp_band (args, 0, 1);
    return;
  }
  comp_workers_ensure (s, nt);
  int active = 0;
  for (int i = 1; i < nt; i++)
    if (s->comp_workers[i].thread) active++;
  if (!active) {
    comp_band (args, 0, 1);
    return;
  }
  g_mutex_lock (&s->comp_lock);
  s->comp_args = args;
  s->comp_nthreads = nt;
  s->comp_active = active;
  s->comp_gen++;
  g_cond_broadcast (&s->comp_cond_work);
  g_mutex_unlock (&s->comp_lock);

  comp_band (args, 0, nt);

  g_mutex_lock (&s->comp_lock);
  while (s->comp_active > 0)
    g_cond_wait (&s->comp_cond_done, &s->comp_lock);
  g_mutex_unlock (&s->comp_lock);
}

static void
canvas_drop (CutepiAnimDec * s, const GstBuffer * only)
{
  for (int c = 0; c < N_CANVAS; c++)
    if (!only || s->canvas[c].buf == only) gst_clear_buffer (&s->canvas[c].buf);
}

/* A frame that draws over the one before it needs that picture. Copying it (33 MB at 2160p, read and written) is more
 * than the memory bus of a Raspberry Pi 4 can do 60 times a second. Take one of the last few pictures instead, one that
 * nobody else holds any more, and draw the frames it missed on it. NULL when that is not possible, or more work. */
static GstBuffer *
replay (CutepiAnimDec * s, int i)
{
  int from = i;                 /* the first frame that can be redrawn, going back */
  while (from >= 0 && from >= i - N_KEEP) {
    const slot *sl = &s->ring[from % s->ring_size];
    const frame_info *f = g_ptr_array_index (s->frames, from);
    const frame_info *p = from > 0 ? g_ptr_array_index (s->frames, from - 1) : NULL;
    if (sl->idx != from || sl->gen != s->gen || sl->state != 2 || sl->buf || !sl->dirty || f->dispose == 2 || !p || p->dispose) break;
    from--;
  }
  int best = -1;
  for (int c = 0; c < N_CANVAS; c++) {
    GstBuffer *b = s->canvas[c].buf;
    if (b && s->canvas[c].idx >= from && s->canvas[c].idx < i && gst_buffer_is_writable (b) &&
        gst_buffer_is_all_memory_writable (b) && (best < 0 || s->canvas[c].idx > s->canvas[best].idx))
      best = c;
  }
  if (best >= 0 && s->fmt != FMT_GIF) {   /* GIF patches are a quarter of the size: always less */
    gsize n = 0;
    for (int k = s->canvas[best].idx + 1; k <= i; k++) n += s->ring[k % s->ring_size].n_dirty;
    if (n > (gsize) s->w * s->h / 4 * 3) return NULL;
  }
  GstMapInfo m;
  if (best < 0 || !gst_buffer_map (s->canvas[best].buf, &m, GST_MAP_READWRITE)) return NULL;
  GstBuffer *b = s->canvas[best].buf;
  s->canvas[best].buf = NULL;
  GstVideoMeta *vm = gst_buffer_get_video_meta (b);
  CompArgs args = { .mode = COMP_REPLAY, .fmt = s->fmt, .h = s->h, .dst = m.data + (vm ? vm->offset[0] : 0),
    .dstride = vm ? vm->stride[0] : s->w * 4, .f = g_ptr_array_index (s->frames, i) };
  args.replay = g_malloc (sizeof (*args.replay) * N_CANVAS);
  for (int k = s->canvas[best].idx + 1; k <= i; k++, args.n_replay++) {
    args.replay[args.n_replay].f = g_ptr_array_index (s->frames, k);
    args.replay[args.n_replay].sl = &s->ring[k % s->ring_size];
    if (s->fmt == FMT_GIF) gif_build_lut (args.replay[args.n_replay].f, args.replay[args.n_replay].lut);
  }
  comp_dispatch (s, &args);
  g_free (args.replay);
  gst_buffer_unmap (b, &m);
  GST_BUFFER_FLAGS (b) = 0;
  return b;
}

/* Returns 1 on a decoded picture, 0 at end of stream / quit, -1 on a damaged frame (caller skips it). */
static int
table_next_buf (CutepiAnimDec * s, GstBuffer ** out_buf, GstClockTime * dur)
{
  *out_buf = NULL;
  g_mutex_lock (&s->lock);
  int i = s->next_show;
  while (!s->quit && i >= (int) s->frames->len && !s->have_eos)
    g_cond_wait (&s->cond, &s->lock);
  if (s->quit || i >= (int) s->frames->len) { g_mutex_unlock (&s->lock); return 0; }
  slot *sl = &s->ring[i % s->ring_size];
  while (!s->quit && !(sl->idx == i && sl->gen == s->gen && (sl->state == 2 || sl->state == -1)))
    g_cond_wait (&s->cond, &s->lock);
  if (s->quit) { g_mutex_unlock (&s->lock); return 0; }
  const frame_info *f = g_ptr_array_index (s->frames, i);
  const frame_info *p = s->prev >= 0 ? g_ptr_array_index (s->frames, s->prev) : NULL;
  g_mutex_unlock (&s->lock);

  gboolean ok = sl->state == 2;
  gboolean whole = f->x == 0 && f->y == 0 && (int) f->w == s->w && (int) f->h == s->h && f->blend == 0;
  if (ok && sl->buf) {
    GstVideoMeta *vm = gst_buffer_get_video_meta (sl->buf);
    GstMapInfo m;
    gboolean plain = whole || (s->last_px && !(p && p->dispose));
    if (whole) {
      *out_buf = sl->buf;
      sl->buf = NULL;
    } else if (gst_buffer_map (sl->buf, &m, plain ? GST_MAP_WRITE : GST_MAP_READ)) {
      guint8 *px = m.data + (vm ? vm->offset[0] : 0);
      int st = vm ? vm->stride[0] : s->w * 4;
      if (plain) {
        CompArgs args = { COMP_COPY_OUTSIDE, s->fmt, s->w, s->h, px, st, s->last_px, s->last_stride, NULL, f, p, NULL, 0, NULL };
        comp_dispatch (s, &args);
      } else if (s->fmt != FMT_GIF) {
        for (guint32 y = 0; y < f->h; y++)
          memcpy (sl->px + (gsize) y * f->sw * 4, px + (gsize) (f->y + y) * st + (gsize) f->x * 4, (gsize) f->w * 4);
      } else {
        if ((gsize) f->sw * f->sh > sl->px_cap) {
          sl->px = g_realloc (sl->px, (gsize) f->sw * f->sh);
          sl->px_cap = (gsize) f->sw * f->sh;
        }
        ok = gif_decode (f, sl->px);
      }
      gst_buffer_unmap (sl->buf, &m);
      if (plain && ok) { *out_buf = sl->buf; sl->buf = NULL; }
      else gst_clear_buffer (&sl->buf);
    } else {
      ok = FALSE;
      gst_clear_buffer (&sl->buf);
    }
  }
  if (ok && (f->dispose == 2 || (p && p->dispose == 2))) {
    gsize need_saved = (gsize) s->w * s->h * 4;
    if (need_saved > s->saved_cap) {
      s->saved = g_realloc (s->saved, need_saved);
      s->saved_cap = need_saved;
      memset (s->saved, 0, need_saved);
    }
  }
  if (ok && !*out_buf && !(*out_buf = replay (s, i)) && s->last &&
      GST_MINI_OBJECT_REFCOUNT_VALUE (s->last) == 2)
    canvas_drop (s, s->last);   /* only we hold the last picture: with one reference it can be reused in place below */
  if (ok && !*out_buf && s->last && !whole && !(p && p->dispose == 2) &&
      GST_MINI_OBJECT_REFCOUNT_VALUE (s->last) == 1) {
    gst_buffer_unmap (s->last, &s->last_map);
    s->last_px = NULL;
    GstMapInfo m;
    if (gst_buffer_is_writable (s->last) && gst_buffer_map (s->last, &m, GST_MAP_READWRITE)) {
      GstBuffer *b = s->last;
      s->last = NULL;
      GstVideoMeta *vm = gst_buffer_get_video_meta (b);
      guint8 *dst = m.data + (vm ? vm->offset[0] : 0);
      int stride = vm ? vm->stride[0] : s->w * 4;
      guint32 lut[256];
      if (s->fmt == FMT_GIF) gif_build_lut (f, lut);
      CompArgs args = { COMP_INPLACE, s->fmt, s->w, s->h, dst, stride, NULL, 0, s->saved,
        f, p, sl->px, s->fmt == FMT_GIF ? (int) f->sw : (int) f->w * 4, s->fmt == FMT_GIF ? lut : NULL };
      comp_dispatch (s, &args);
      gst_buffer_unmap (b, &m);
      *out_buf = b;
    } else {
      GstVideoMeta *vm = gst_buffer_get_video_meta (s->last);
      if (gst_buffer_map (s->last, &s->last_map, GST_MAP_READ)) {
        s->last_px = s->last_map.data + (vm ? vm->offset[0] : 0);
        s->last_stride = vm ? vm->stride[0] : s->w * 4;
      } else {
        gst_clear_buffer (&s->last);
      }
    }
  }
  if (ok && !*out_buf) {
    GstBuffer *b = NULL;
    GstFlowReturn ar = gst_buffer_pool_acquire_buffer (s->pool, &b, NULL);
    GstMapInfo m;
    if (ar == GST_FLOW_OK && gst_buffer_map (b, &m, GST_MAP_WRITE)) {
      GstVideoMeta *vm = gst_buffer_get_video_meta (b);
      guint8 *dst = m.data + (vm ? vm->offset[0] : 0);
      int stride = vm ? vm->stride[0] : s->w * 4;
      guint32 lut[256];
      if (s->fmt == FMT_GIF) gif_build_lut (f, lut);
      CompMode mode = (whole && f->dispose != 2) ? COMP_WHOLE_ONLY
          : (s->last_px && !(p && p->dispose) && f->dispose != 2) ? COMP_PLAIN_FUSED
          : COMP_GENERAL_FUSED;
      CompArgs args = { mode, s->fmt, s->w, s->h, dst, stride, s->last_px, s->last_stride, s->saved,
        f, p, sl->px, s->fmt == FMT_GIF ? (int) f->sw : (int) f->w * 4, s->fmt == FMT_GIF ? lut : NULL };
      comp_dispatch (s, &args);
      gst_buffer_unmap (b, &m);
      *out_buf = b;
    } else {
      if (b) gst_buffer_unref (b);
      if (ar == GST_FLOW_ERROR)
        GST_ELEMENT_ERROR (s, RESOURCE, NO_SPACE_LEFT, ("no memory for a picture"), (NULL));
      ok = FALSE;
    }
  }
  const gboolean keep = s->fmt == FMT_GIF || sl->dirty;
  if (ok) {
    s->prev = i;
    *dur = f->dur;
    if (keep) {
      int c = 0;
      for (int k = 1; k < N_CANVAS; k++)
        if (s->canvas[c].buf && (!s->canvas[k].buf || s->canvas[k].idx < s->canvas[c].idx)) c = k;
      gst_buffer_replace (&s->canvas[c].buf, *out_buf);
      s->canvas[c].idx = i;
    } else {
      canvas_drop (s, NULL);
    }
  } else {
    *dur = f->dur;
    GST_ELEMENT_WARNING (s, STREAM, DECODE, ("frame %d could not be decoded", i), (NULL));
  }
  g_mutex_lock (&s->lock);
  for (int k = MAX (i - N_KEEP, 0); k <= (keep ? i - N_KEEP : i); k++) {
    sl = &s->ring[k % s->ring_size];
    if (sl->idx == k) { sl->state = 0; sl->idx = -1; }
  }
  s->next_show++;
  g_cond_broadcast (&s->cond);
  g_mutex_unlock (&s->lock);
  return ok ? 1 : -1;
}

/* ---- AVIF image sequences (ISOBMFF, faststart streaming + dav1d) ----------------- */

static gboolean
bmff_box (const guint8 * p, const guint8 * end, guint32 * type, const guint8 ** body, const guint8 ** next)
{
  if (end - p < 8) return FALSE;
  guint64 size = GST_READ_UINT32_BE (p);
  gsize hdr = 8;
  if (size == 1) {
    if (end - p < 16) return FALSE;
    size = GST_READ_UINT64_BE (p + 8);
    hdr = 16;
  } else if (size == 0) {
    size = end - p;
  }
  if (size < hdr || size > (guint64) (end - p)) return FALSE;
  *type = GST_READ_UINT32_BE (p + 4);
  *body = p + hdr;
  *next = p + size;
  return TRUE;
}

static const guint8 *
bmff_find (const guint8 * p, const guint8 * end, const char *path[], int n, const guint8 ** bend)
{
  guint32 t; const guint8 *b, *nx;
  while (bmff_box (p, end, &t, &b, &nx)) {
    if (t == GST_READ_UINT32_BE (path[0])) {
      if (n == 1) { *bend = nx; return b; }
      return bmff_find (b, nx, path + 1, n - 1, bend);
    }
    p = nx;
  }
  return NULL;
}

static GArray *
avis_samples (gsize max_file_size, const guint8 * trak, const guint8 * tend, guint32 timescale)
{
  const guint8 *stts, *stsz, *stsc, *stco, *co64 = NULL;
  const char *p_stts[] = { "mdia", "minf", "stbl", "stts" }, *p_stsz[] = { "mdia", "minf", "stbl", "stsz" };
  const char *p_stsc[] = { "mdia", "minf", "stbl", "stsc" }, *p_stco[] = { "mdia", "minf", "stbl", "stco" };
  const char *p_co64[] = { "mdia", "minf", "stbl", "co64" };
  const guint8 *stts_e, *stsz_e, *stsc_e, *stco_e;
  if (!(stts = bmff_find (trak, tend, p_stts, 4, &stts_e)) || !(stsz = bmff_find (trak, tend, p_stsz, 4, &stsz_e)) ||
      !(stsc = bmff_find (trak, tend, p_stsc, 4, &stsc_e)))
    return NULL;
  gboolean wide = FALSE;
  if (!(stco = bmff_find (trak, tend, p_stco, 4, &stco_e))) {
    if (!(co64 = bmff_find (trak, tend, p_co64, 4, &stco_e))) return NULL;
    stco = co64; wide = TRUE;
  }
  if (stsz_e - stsz < 12 || stco_e - stco < 8 || stsc_e - stsc < 8 || stts_e - stts < 8) return NULL;
  guint32 fixed = GST_READ_UINT32_BE (stsz + 4), n = GST_READ_UINT32_BE (stsz + 8);
  if (n == 0 || n > 1000000 || (!fixed && (gsize) (stsz_e - stsz - 12) / 4 < n)) return NULL;
  GArray *a = g_array_sized_new (FALSE, TRUE, sizeof (av1_sample), n);
  g_array_set_size (a, n);
  for (guint32 i = 0; i < n; i++)
    g_array_index (a, av1_sample, i).size = fixed ? fixed : GST_READ_UINT32_BE (stsz + 12 + 4 * i);
  guint32 nchunks = GST_READ_UINT32_BE (stco + 4), nsc = GST_READ_UINT32_BE (stsc + 4);
  if ((gsize) (stco_e - stco - 8) / (wide ? 8 : 4) < nchunks || (gsize) (stsc_e - stsc - 8) / 12 < nsc) goto fail;
  guint32 si = 0;
  for (guint32 e2 = 0; e2 < nsc && si < n; e2++) {
    guint32 first = GST_READ_UINT32_BE (stsc + 8 + 12 * e2), per = GST_READ_UINT32_BE (stsc + 12 + 12 * e2);
    if (first < 1 || per < 1) goto fail;
    guint32 last = e2 + 1 < nsc ? GST_READ_UINT32_BE (stsc + 8 + 12 * (e2 + 1)) : nchunks + 1;
    for (guint32 c = first; c < last && c <= nchunks && si < n; c++) {
      guint64 off = wide ? GST_READ_UINT64_BE (stco + 8 + 8 * (c - 1)) : GST_READ_UINT32_BE (stco + 8 + 4 * (c - 1));
      for (guint32 k = 0; k < per && si < n; k++, si++) {
        av1_sample *sm = &g_array_index (a, av1_sample, si);
        sm->off = (gsize) off;
        off += sm->size;
        if (sm->off > max_file_size || sm->size > max_file_size - sm->off) goto fail;
      }
    }
  }
  if (si != n) goto fail;
  guint32 nts = GST_READ_UINT32_BE (stts + 4);
  if ((gsize) (stts_e - stts - 8) / 8 < nts) goto fail;
  si = 0;
  for (guint32 r = 0; r < nts && si < n; r++) {
    guint32 cnt = GST_READ_UINT32_BE (stts + 8 + 8 * r), delta = GST_READ_UINT32_BE (stts + 12 + 8 * r);
    for (guint32 k = 0; k < cnt && si < n; k++, si++)
      g_array_index (a, av1_sample, si).dur = gst_util_uint64_scale (delta, GST_SECOND, timescale ? timescale : 1);
  }
  return a;
fail:
  g_array_unref (a);
  return NULL;
}

static gboolean
avis_open_from_moov (CutepiAnimDec * s, const guint8 * d, gsize dlen, gsize max_file_size)
{
  const guint8 *end = d + dlen, *mend;
  const char *p_moov[] = { "moov" };
  const guint8 *moov = bmff_find (d, end, p_moov, 1, &mend);
  if (!moov) return FALSE;
  struct { guint32 id, auxl; int w, h; gboolean prem; GArray *samples; } tr[8];
  int nt = 0, tried = 0;
  guint32 t; const guint8 *b, *nx;
  for (const guint8 *p = moov; nt < 8 && tried < 16 && bmff_box (p, mend, &t, &b, &nx); p = nx) {
    if (t != GST_READ_UINT32_BE ("trak")) continue;
    tried++;
    const guint8 *e;
    const char *p_tkhd[] = { "tkhd" }, *p_hdlr[] = { "mdia", "hdlr" }, *p_mdhd[] = { "mdia", "mdhd" };
    const char *p_auxl[] = { "tref", "auxl" }, *p_prem[] = { "tref", "prem" };
    const guint8 *e1 = NULL, *e2 = NULL, *e3 = NULL;
    const guint8 *tkhd = bmff_find (b, nx, p_tkhd, 1, &e1), *hdlr = bmff_find (b, nx, p_hdlr, 2, &e2);
    const guint8 *mdhd = bmff_find (b, nx, p_mdhd, 2, &e3);
    if (!tkhd || !hdlr || !mdhd || e1 - tkhd < 84 || e2 - hdlr < 12 || e3 - mdhd < 24) continue;
    guint32 handler = GST_READ_UINT32_BE (hdlr + 8);
    if (handler != GST_READ_UINT32_BE ("pict") && handler != GST_READ_UINT32_BE ("auxv")) continue;
    int v1 = tkhd[0] == 1;
    if (v1 && e1 - tkhd < 96) continue;
    guint32 id = GST_READ_UINT32_BE (tkhd + (v1 ? 20 : 12));
    guint32 ts = GST_READ_UINT32_BE (mdhd + (mdhd[0] == 1 ? 20 : 12));
    int tw = (int) (GST_READ_UINT32_BE (tkhd + (v1 ? 88 : 76)) >> 16);
    int th = (int) (GST_READ_UINT32_BE (tkhd + (v1 ? 92 : 80)) >> 16);
    const guint8 *auxl = bmff_find (b, nx, p_auxl, 2, &e);
    GArray *sm = avis_samples (max_file_size, b, nx, ts);
    if (!sm) continue;
    tr[nt].id = id; tr[nt].auxl = auxl && e - auxl >= 4 ? GST_READ_UINT32_BE (auxl) : 0;
    tr[nt].w = tw; tr[nt].h = th; tr[nt].samples = sm;
    tr[nt].prem = bmff_find (b, nx, p_prem, 2, &e) != NULL;
    nt++;
  }
  int color = -1, alpha = -1;
  for (int i = 0; i < nt; i++) if (!tr[i].auxl && color < 0) color = i;
  for (int i = 0; color >= 0 && i < nt; i++) if (tr[i].auxl && tr[i].auxl == tr[color].id && alpha < 0) alpha = i;
  for (int i = 0; i < nt; i++)
    if (i != color && i != alpha) g_array_unref (tr[i].samples);
  if (color < 0) { if (alpha >= 0) g_array_unref (tr[alpha].samples); return FALSE; }
  if (tr[color].samples->len <= 1) {
    g_array_unref (tr[color].samples);
    if (alpha >= 0) g_array_unref (tr[alpha].samples);
    return FALSE;
  }
  if (tr[color].w > 0 && tr[color].h > 0) {
    if ((guint64) tr[color].w * tr[color].h > MAX_PIXELS) {
      g_array_unref (tr[color].samples);
      if (alpha >= 0) g_array_unref (tr[alpha].samples);
      return FALSE;
    }
    s->w = tr[color].w; s->h = tr[color].h;
  }
  memset (s->seq, 0, sizeof (s->seq));
  s->seq[0].samples = tr[color].samples;
  s->avis_prem = tr[color].prem;
  if (alpha >= 0) {
    if (tr[alpha].samples->len == tr[color].samples->len) s->seq[1].samples = tr[alpha].samples;
    else g_array_unref (tr[alpha].samples);
  }
  int has_a = s->seq[1].samples != NULL;
  int d_threads = has_a ? MAX (2, s->n_workers / 2) : s->n_workers;
  int d_delay = CLAMP (s->n_workers, 4, 16);
  for (int k = 0; k < 2; k++) {
    if (!s->seq[k].samples) continue;
    struct { Dav1dSettings s; char spare[512]; } sb;
    Dav1dSettings *ds = &sb.s;
    L.d_defaults (ds);
    ds->n_threads = d_threads;
    ds->max_frame_delay = d_delay;
    ds->all_layers = 0;
    ds->frame_size_limit = MAX_PIXELS;
    if (L.d_open (&s->seq[k].ctx, ds) < 0) return FALSE;
  }
  GstClockTime total = 0;
  for (guint i = 0; i < s->seq[0].samples->len; i++) total += g_array_index (s->seq[0].samples, av1_sample, i).dur;
  s->nframes = s->seq[0].samples->len;
  if (s->nframes > 1) s->duration = total;
  s->loops = 0;
  return TRUE;
}

static void
avis_extract_ready_locked (CutepiAnimDec * s)
{
  for (int k = 0; k < 2; k++) {
    struct av1_track *t = &s->seq[k];
    if (!t->samples) continue;
    while (t->ready < t->samples->len) {
      const av1_sample *sm = &g_array_index (t->samples, av1_sample, t->ready);
      if (sm->off + sm->size > s->data->len) break;
      t->ready++;
    }
  }
}

static void
avis_try_faststart_locked (CutepiAnimDec * s)
{
  if (s->avis || !L.dav1d || g_getenv ("CUTEPI_ANIMDEC_LIBAVIF")) return;
  const guint8 *d = s->data->data, *end = d + s->data->len;
  guint32 t; const guint8 *b, *nx;
  gboolean seen_moov = FALSE;
  for (const guint8 *p = d; bmff_box (p, end, &t, &b, &nx); p = nx) {
    if (t == GST_READ_UINT32_BE ("moov")) { seen_moov = TRUE; break; }
    if (t == GST_READ_UINT32_BE ("mdat")) { s->avis_checked_hdr = TRUE; return; } /* mdat first: wait for EOS */
  }
  if (!seen_moov) return;
  s->avis_checked_hdr = TRUE;
  if (avis_open_from_moov (s, d, s->data->len, MAX_FILE)) {
    s->avis = TRUE;
    s->avis_faststart = TRUE;
    s->avis_shown = 0;
    avis_extract_ready_locked (s);
  }
}

static void
bytes_free_cb (const guint8 * data, void *cookie)
{
  g_bytes_unref ((GBytes *) cookie);
}

static gboolean
avis_feed_one_locked (CutepiAnimDec * s, int k, gboolean * blocked)
{
  struct av1_track *t = &s->seq[k];
  *blocked = FALSE;
  if (t->pending.sz) return TRUE;
  if (t->next >= t->samples->len) return FALSE;
  while (!s->quit && t->next >= t->ready && !s->have_eos)
    g_cond_wait (&s->cond, &s->lock);
  if (s->quit) return FALSE;
  if (t->next >= t->ready) return FALSE; /* truncated at EOS */
  const av1_sample *sm = &g_array_index (t->samples, av1_sample, t->next++);
  /* copied: the file buffer moves when it grows, and dav1d reads after the lock is released */
  GBytes *p = g_bytes_new (s->data->data + sm->off, sm->size);
  if (L.d_wrap (&t->pending, g_bytes_get_data (p, NULL), sm->size, bytes_free_cb, p) < 0) {
    g_bytes_unref (p);
    return FALSE;
  }
  return TRUE;
}

static gboolean
avis_picture (CutepiAnimDec * s, int k, Dav1dPicture * pic)
{
  struct av1_track *t = &s->seq[k];
  for (;;) {
    gboolean sent = FALSE;
    if (!t->pending.sz) {
      gboolean blk = FALSE;
      g_mutex_lock (&s->lock);
      avis_feed_one_locked (s, k, &blk);
      g_mutex_unlock (&s->lock);
    }
    if (t->pending.sz) {
      int r = L.d_send (t->ctx, &t->pending);
      if (r < 0 && r != DAV1D_ERR (EAGAIN)) { L.d_data_unref (&t->pending); return FALSE; }
      sent = TRUE;
    }
    memset (pic, 0, sizeof (*pic));
    int r = L.d_get (t->ctx, pic);
    if (r == 0) return TRUE;
    if (r != DAV1D_ERR (EAGAIN)) return FALSE;
    if (sent) continue; /* dav1d transitions to drain mode on the next d_get call */
    if (s->quit) return FALSE;
    if (!t->pending.sz && (t->next >= t->samples->len || (s->have_eos && t->next >= t->ready)))
      return FALSE;
  }
}

/* Overlap colour and alpha sample feeding so both dav1d contexts decode concurrently. */
static gboolean
avis_picture_pair (CutepiAnimDec * s, Dav1dPicture * c, Dav1dPicture * a, gboolean * have_a)
{
  if (!s->seq[1].ctx) {
    *have_a = FALSE;
    return avis_picture (s, 0, c);
  }
  /* Pre-submit at least one packet to alpha before waiting on colour */
  for (int k = 0; k < 2; k++) {
    struct av1_track *t = &s->seq[k];
    if (!t->pending.sz && t->next < t->samples->len) {
      gboolean blk = FALSE;
      g_mutex_lock (&s->lock);
      avis_feed_one_locked (s, k, &blk);
      g_mutex_unlock (&s->lock);
      if (t->pending.sz) L.d_send (t->ctx, &t->pending);
    }
  }
  if (!avis_picture (s, 0, c)) return FALSE;
  if (!avis_picture (s, 1, a)) {
    L.d_pic_unref (c);
    *have_a = FALSE;
    return FALSE;
  }
  *have_a = TRUE;
  return TRUE;
}

static void
avis_reset (CutepiAnimDec * s)
{
  if (s->avis_have_first) {
    L.d_pic_unref (&s->avis_first_c);
    if (s->avis_first_has_a) L.d_pic_unref (&s->avis_first_a);
    s->avis_have_first = FALSE;
  }
  for (int k = 0; k < 2; k++) {
    if (!s->seq[k].ctx) continue;
    if (s->seq[k].pending.sz) L.d_data_unref (&s->seq[k].pending);
    L.d_flush (s->seq[k].ctx);
    s->seq[k].next = 0;
  }
}

static void
avis_close (CutepiAnimDec * s)
{
  if (s->avis_have_first) {
    L.d_pic_unref (&s->avis_first_c);
    if (s->avis_first_has_a) L.d_pic_unref (&s->avis_first_a);
    s->avis_have_first = FALSE;
  }
  for (int k = 0; k < 2; k++) {
    if (s->seq[k].pending.sz) L.d_data_unref (&s->seq[k].pending);
    if (s->seq[k].ctx) L.d_close (&s->seq[k].ctx);
    if (s->seq[k].samples) g_array_unref (s->seq[k].samples);
  }
  memset (s->seq, 0, sizeof (s->seq));
  if (s->avis_im) { L.avif_image_destroy (s->avis_im); s->avis_im = NULL; }
  s->avis = FALSE;
  s->avis_faststart = FALSE;
  s->avis_checked_hdr = FALSE;
  s->avis_i420 = FALSE;
}

static gboolean
avis_next (CutepiAnimDec * s, guint8 * dst, int stride, GstVideoInfo * vi_out, GstClockTime * dur)
{
  Dav1dPicture c, a;
  gboolean have_a = FALSE;
  if (s->avis_have_first) {
    c = s->avis_first_c;
    a = s->avis_first_a;
    have_a = s->avis_first_has_a;
    s->avis_have_first = FALSE;
  } else {
    if (!avis_picture_pair (s, &c, &a, &have_a)) return FALSE;
  }

  gboolean ok = TRUE;
  if ((int) c.p.w != s->w || (int) c.p.h != s->h ||
      (s->avis_i420 && (c.p.layout != DAV1D_PIXEL_LAYOUT_I420 || c.p.bpc != 8))) {
    ok = FALSE; /* the caps and the buffer are for the first picture's size and format */
  } else if (!dst) {
    /* Seek skip: frame is before target PTS, skip plane copy / YUV->RGB conversion. */
  } else if (s->avis_i420 && vi_out) {
    for (int p = 0; p < 3; p++) {
      int w = p ? (c.p.w + 1) >> 1 : c.p.w;
      int h = p ? (c.p.h + 1) >> 1 : c.p.h;
      const uint8_t *src = c.data[p];
      ptrdiff_t ss = c.stride[p ? 1 : 0];
      guint8 *pd = dst + GST_VIDEO_INFO_PLANE_OFFSET (vi_out, p);
      int ds = GST_VIDEO_INFO_PLANE_STRIDE (vi_out, p);
      if (ss == ds && w == ds) memcpy (pd, src, (size_t) w * h);
      else for (int y = 0; y < h; y++) memcpy (pd + (size_t) y * ds, src + y * ss, (size_t) w);
    }
  } else {
    if (!s->avis_im) s->avis_im = L.avif_image_empty ();
    avifImage *im = s->avis_im;
    ok = im != NULL;
    if (ok) {
      static const avifPixelFormat fmt[] = { AVIF_PIXEL_FORMAT_YUV400, AVIF_PIXEL_FORMAT_YUV420,
        AVIF_PIXEL_FORMAT_YUV422, AVIF_PIXEL_FORMAT_YUV444 };
      im->width = c.p.w; im->height = c.p.h; im->depth = c.p.bpc;
      im->yuvFormat = fmt[c.p.layout];
      im->yuvRange = c.seq_hdr->color_range ? AVIF_RANGE_FULL : AVIF_RANGE_LIMITED;
      im->colorPrimaries = c.seq_hdr->pri;
      im->transferCharacteristics = c.seq_hdr->trc;
      im->matrixCoefficients = c.seq_hdr->mtrx;
      for (int i = 0; i < 3; i++) {
        im->yuvPlanes[i] = c.data[i];
        im->yuvRowBytes[i] = (uint32_t) c.stride[i ? 1 : 0];
      }
      if (have_a && a.p.w == c.p.w && a.p.h == c.p.h && a.p.bpc == c.p.bpc) {
        im->alphaPlane = a.data[0];
        im->alphaRowBytes = (uint32_t) a.stride[0];
      } else {
        im->alphaPlane = NULL;
        im->alphaRowBytes = 0;
      }
      im->alphaPremultiplied = s->avis_prem;
      im->imageOwnsYUVPlanes = im->imageOwnsAlphaPlane = AVIF_FALSE;
      avifRGBImage rgb;
      L.avif_rgb_defaults (&rgb, im);
      rgb.format = AVIF_RGB_FORMAT_RGBA;
      rgb.depth = 8;
      rgb.pixels = dst;
      rgb.rowBytes = stride;
      rgb.maxThreads = s->n_workers;
      ok = L.avif_yuv_to_rgb (im, &rgb) == AVIF_RESULT_OK;
      for (int i = 0; i < 3; i++) { im->yuvPlanes[i] = NULL; im->yuvRowBytes[i] = 0; }
      im->alphaPlane = NULL;
      im->alphaRowBytes = 0;
    }
  }
  guint shown = s->avis_shown++;
  *dur = s->nframes > 1 && shown < s->seq[0].samples->len ?
      g_array_index (s->seq[0].samples, av1_sample, shown).dur : GST_CLOCK_TIME_NONE;
  L.d_pic_unref (&c);
  if (have_a) L.d_pic_unref (&a);
  return ok;
}

/* ---- JPEG XL streaming --------------------------------------------------------- */

static gboolean
jxl_init_decoder (CutepiAnimDec * s)
{
  if (s->jxl) L.jxl_rewind (s->jxl);
  else {
    s->jxl = L.jxl_create (NULL);
    if (!s->jxl) return FALSE;
    if (L.jxl_runner_create && !s->jxl_runner) {
      s->jxl_runner = L.jxl_runner_create (NULL, (size_t) s->n_workers);
      if (s->jxl_runner) L.jxl_set_runner (s->jxl, L.jxl_runner, s->jxl_runner);
    }
  }
  if (L.jxl_unpremultiply) L.jxl_unpremultiply (s->jxl, JXL_TRUE);
  if (L.jxl_subscribe (s->jxl, JXL_DEC_BASIC_INFO | JXL_DEC_FRAME | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS) return FALSE;
  if (!s->jxl_work) s->jxl_work = g_byte_array_new ();
  else g_byte_array_set_size (s->jxl_work, 0);
  s->jxl_pos = 0;
  s->jxl_input_closed = FALSE;
  return TRUE;
}

static gboolean
jxl_feed_more (CutepiAnimDec * s)
{
  size_t rem = L.jxl_release_input (s->jxl);
  if (rem > 0 && s->jxl_work->len > rem)
    memmove (s->jxl_work->data, s->jxl_work->data + s->jxl_work->len - rem, rem);
  g_byte_array_set_size (s->jxl_work, (guint) rem);

  g_mutex_lock (&s->lock);
  while (!s->quit && s->jxl_pos >= s->data->len && !s->have_eos)
    g_cond_wait (&s->cond, &s->lock);
  if (s->quit) { g_mutex_unlock (&s->lock); return FALSE; }
  gsize avail = s->data->len - s->jxl_pos;
  if (avail > 0) {
    g_byte_array_append (s->jxl_work, s->data->data + s->jxl_pos, (guint) avail);
    s->jxl_pos = s->data->len;
  }
  gboolean eos = s->have_eos;
  g_mutex_unlock (&s->lock);

  if (s->jxl_work->len == 0 && eos) {
    if (!s->jxl_input_closed) { L.jxl_close_input (s->jxl); s->jxl_input_closed = TRUE; }
    return FALSE;
  }
  if (L.jxl_set_input (s->jxl, s->jxl_work->data, s->jxl_work->len) != JXL_DEC_SUCCESS) return FALSE;
  if (eos && !s->jxl_input_closed) {
    L.jxl_close_input (s->jxl);
    s->jxl_input_closed = TRUE;
  }
  return TRUE;
}

/* ---- open / close / next ------------------------------------------------------- */

static void
dec_close (CutepiAnimDec * s)
{
  workers_stop (s);
  frames_free (s);
  if (s->apng_head) { g_byte_array_unref (s->apng_head); s->apng_head = NULL; }
  if (s->avif) { L.avif_destroy (s->avif); s->avif = NULL; }
  avis_close (s);
  if (s->jxl) { L.jxl_destroy (s->jxl); s->jxl = NULL; }
  if (s->jxl_runner) { L.jxl_runner_destroy (s->jxl_runner); s->jxl_runner = NULL; }
  if (s->jxl_work) { g_byte_array_unref (s->jxl_work); s->jxl_work = NULL; }
  s->jxl_basic_done = FALSE;
}

static gboolean
dec_open_at_eos (CutepiAnimDec * s)
{
  const guint8 *d = s->data->data;
  gsize n = s->data->len;
  switch (s->fmt) {
    case FMT_WEBP:
    case FMT_APNG:
    case FMT_GIF:
      if (s->parse_err || !s->frames->len) return FALSE;
      workers_start (s);
      return TRUE;
    case FMT_AVIF: {
      if (s->avis) return TRUE; /* already opened in faststart */
      if (L.dav1d && !g_getenv ("CUTEPI_ANIMDEC_LIBAVIF") && avis_open_from_moov (s, d, n, n)) {
        avifDecoder *probe = L.avif_create ();
        if (probe) probe->strictFlags &= ~AVIF_STRICT_PIXI_REQUIRED;
        gboolean ok = probe && L.avif_set_mem (probe, d, n) == AVIF_RESULT_OK && L.avif_parse (probe) == AVIF_RESULT_OK;
        if (ok) { s->w = (int) probe->image->width; s->h = (int) probe->image->height; }
        if (probe) L.avif_destroy (probe);
        if (ok && s->nframes > 1) {
          for (int k = 0; k < 2; k++)
            if (s->seq[k].samples) s->seq[k].ready = s->seq[k].samples->len;
          s->avis = TRUE;
          s->avis_shown = 0;
          return TRUE;
        }
        avis_close (s);
        s->duration = GST_CLOCK_TIME_NONE;
        s->nframes = 0;
      }
      s->avif = L.avif_create ();
      if (!s->avif) return FALSE;
      s->avif->maxThreads = s->n_workers;
      s->avif->imageSizeLimit = MAX_PIXELS;
      s->avif->strictFlags &= ~AVIF_STRICT_PIXI_REQUIRED;
      s->avif->ignoreExif = s->avif->ignoreXMP = AVIF_TRUE;
      avifResult r = L.avif_set_mem (s->avif, d, n);
      if (r == AVIF_RESULT_OK) r = L.avif_parse (s->avif);
      if (r != AVIF_RESULT_OK) {
        GST_ERROR_OBJECT (s, "AVIF: %s", L.avif_result_string (r));
        return FALSE;
      }
      s->w = (int) s->avif->image->width; s->h = (int) s->avif->image->height;
      s->nframes = s->avif->imageCount > 0 ? (guint) s->avif->imageCount : 1;
      s->loops = s->avif->repetitionCount < 0 ? 0 : (guint) s->avif->repetitionCount + 1;
      if (s->nframes > 1 && s->avif->duration > 0)
        s->duration = (GstClockTime) (s->avif->duration * GST_SECOND);
      return TRUE;
    }
    case FMT_JXL: {
      if (!jxl_init_decoder (s)) return FALSE;
      for (;;) {
        JxlDecoderStatus st = L.jxl_process (s->jxl);
        if (st == JXL_DEC_BASIC_INFO) break;
        if (st == JXL_DEC_NEED_MORE_INPUT) { if (!jxl_feed_more (s)) return FALSE; continue; }
        return FALSE;
      }
      JxlBasicInfo bi;
      if (L.jxl_basic_info (s->jxl, &bi) != JXL_DEC_SUCCESS) return FALSE;
      s->w = (int) bi.xsize; s->h = (int) bi.ysize;
      if (s->w <= 0 || s->h <= 0 || (guint64) s->w * s->h > MAX_PIXELS) return FALSE;
      s->jxl_is_anim = bi.have_animation;
      s->nframes = bi.have_animation ? 0 : 1;
      s->loops = bi.have_animation ? bi.animation.num_loops : 1;
      s->jxl_tick = bi.have_animation && bi.animation.tps_numerator ?
          (double) bi.animation.tps_denominator / bi.animation.tps_numerator : 0;
      s->jxl_fmt = (JxlPixelFormat) { 4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0 };
      s->jxl_basic_done = TRUE;
      return TRUE;
    }
    default:
      return FALSE;
  }
}

static gboolean
dec_reset (CutepiAnimDec * s)
{
  s->pts = 0;
  s->pushed = 0;
  switch (s->fmt) {
    case FMT_WEBP: case FMT_APNG: case FMT_GIF: workers_reset (s); return TRUE;
    case FMT_AVIF:
      if (s->avis) { avis_reset (s); s->avis_shown = 0; return TRUE; }
      return L.avif_reset (s->avif) == AVIF_RESULT_OK;
    case FMT_JXL:
      s->jxl_basic_done = FALSE;
      return jxl_init_decoder (s);
    default: return FALSE;
  }
}

static gboolean
dec_next (CutepiAnimDec * s, guint8 * dst, int stride, GstVideoInfo * vi_out, GstClockTime * dur)
{
  *dur = GST_CLOCK_TIME_NONE;
  switch (s->fmt) {
    case FMT_AVIF: {
      if (s->avis) return avis_next (s, dst, stride, vi_out, dur);
      avifResult r = L.avif_next (s->avif);
      if (r != AVIF_RESULT_OK) {
        if (r != AVIF_RESULT_NO_IMAGES_REMAINING) GST_WARNING_OBJECT (s, "AVIF frame: %s", L.avif_result_string (r));
        return FALSE;
      }
      avifRGBImage rgb;
      L.avif_rgb_defaults (&rgb, s->avif->image);
      rgb.format = AVIF_RGB_FORMAT_RGBA;
      rgb.depth = 8;
      rgb.pixels = dst;
      rgb.rowBytes = stride;
      rgb.maxThreads = s->n_workers;
      if (L.avif_yuv_to_rgb (s->avif->image, &rgb) != AVIF_RESULT_OK) return FALSE;
      if (s->nframes > 1) *dur = (GstClockTime) (s->avif->imageTiming.duration * GST_SECOND);
      return TRUE;
    }
    case FMT_JXL: {
      JxlFrameHeader fh = { 0 };
      gboolean have_fh = FALSE;
      for (;;) {
        switch (L.jxl_process (s->jxl)) {
          case JXL_DEC_BASIC_INFO: continue;
          case JXL_DEC_NEED_MORE_INPUT:
            if (!jxl_feed_more (s)) return FALSE;
            continue;
          case JXL_DEC_FRAME:
            have_fh = L.jxl_frame_header (s->jxl, &fh) == JXL_DEC_SUCCESS;
            continue;
          case JXL_DEC_NEED_IMAGE_OUT_BUFFER: {
            s->jxl_fmt.align = stride;
            size_t need;
            if (L.jxl_out_size (s->jxl, &s->jxl_fmt, &need) != JXL_DEC_SUCCESS || need > (size_t) stride * s->h) return FALSE;
            if (L.jxl_set_out (s->jxl, &s->jxl_fmt, dst, (size_t) stride * s->h) != JXL_DEC_SUCCESS) return FALSE;
            continue;
          }
          case JXL_DEC_FULL_IMAGE:
            if (s->jxl_tick > 0 && have_fh) *dur = (GstClockTime) (fh.duration * s->jxl_tick * GST_SECOND);
            if (s->jxl_is_anim && (!GST_CLOCK_TIME_IS_VALID (*dur) || *dur == 0)) *dur = GST_SECOND / 100;
            return TRUE;
          default:
            return FALSE;
        }
      }
    }
    default:
      return FALSE;
  }
}

/* ---- streaming --------------------------------------------------------------------- */

static void
ensure_pool (CutepiAnimDec * s, GstCaps * caps)
{
  if (s->pool) return;
  GstVideoInfo vi;
  gst_video_info_from_caps (&vi, caps);
  GstBufferPool *pool = gst_video_buffer_pool_new ();
  GstStructure *cfg = gst_buffer_pool_get_config (pool);
  gst_buffer_pool_config_set_params (cfg, caps, vi.size, 4, 0);
  cutepi_align_config (cfg);
  gst_buffer_pool_config_add_option (cfg, GST_BUFFER_POOL_OPTION_VIDEO_META);
  gst_buffer_pool_set_config (pool, cfg);
  gst_buffer_pool_set_active (pool, TRUE);
  g_mutex_lock (&s->lock);
  s->pool = pool;
  g_mutex_unlock (&s->lock);
}

static GstCaps *
make_out_caps (CutepiAnimDec * s)
{
  gint fn = 0, fd = 1;
  gboolean is_still = (s->have_eos && s->nframes == 1) || (s->fmt == FMT_JXL && !s->jxl_is_anim);
  if (!is_still) {
    if (s->nframes > 1 && GST_CLOCK_TIME_IS_VALID (s->duration) && s->duration > 0)
      gst_util_double_to_fraction ((double) s->nframes * GST_SECOND / s->duration, &fn, &fd);
    else if (s->frames->len > 0) {
      const frame_info *f0 = g_ptr_array_index (s->frames, 0);
      if (f0->dur > 0)
        gst_util_double_to_fraction ((double) GST_SECOND / f0->dur, &fn, &fd);
    }
    if (fn <= 0) { fn = 25; fd = 1; }
    if ((double) fn / fd > 1000) { fn = 1000; fd = 1; }
  }
  const char *fmt_str = s->avis_i420 ? "I420" : "RGBA";
  GstCaps *caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, fmt_str,
      "width", G_TYPE_INT, s->w, "height", G_TYPE_INT, s->h,
      "framerate", GST_TYPE_FRACTION, fn, fd, "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
  if (s->avis_i420) {
    gchar *cs = gst_video_colorimetry_to_string (&s->avis_col);
    if (cs) { gst_caps_set_simple (caps, "colorimetry", G_TYPE_STRING, cs, NULL); g_free (cs); }
  }
  return caps;
}

static void
push_caps (CutepiAnimDec * s)
{
  GstCaps *caps = make_out_caps (s);
  gst_pad_push_event (s->srcpad, gst_event_new_caps (caps));
  ensure_pool (s, caps);
  gst_caps_unref (caps);
}

static void
avis_prepare_first (CutepiAnimDec * s)
{
  if (!s->avis || s->avis_have_first) return;
  if (!avis_picture_pair (s, &s->avis_first_c, &s->avis_first_a, &s->avis_first_has_a))
    return;
  if (s->avis_first_c.p.w <= 0 || s->avis_first_c.p.h <= 0 ||
      (guint64) s->avis_first_c.p.w * s->avis_first_c.p.h > MAX_PIXELS) {
    L.d_pic_unref (&s->avis_first_c);
    if (s->avis_first_has_a) L.d_pic_unref (&s->avis_first_a);
    return;
  }
  s->avis_have_first = TRUE;
  s->w = s->avis_first_c.p.w;
  s->h = s->avis_first_c.p.h;
  s->avis_i420 = FALSE;
  if (!s->seq[1].samples && s->avis_first_c.p.layout == DAV1D_PIXEL_LAYOUT_I420 && s->avis_first_c.p.bpc == 8) {
    GstCaps *peer = gst_pad_peer_query_caps (s->srcpad, NULL);
    GstCaps *i420 = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "I420", NULL);
    if (peer && gst_caps_can_intersect (peer, i420)) {
      s->avis_i420 = TRUE;
      const Dav1dSequenceHeader *sh = s->avis_first_c.seq_hdr;
      memset (&s->avis_col, 0, sizeof s->avis_col);
      if (sh) {
        s->avis_col.range = sh->color_range ? GST_VIDEO_COLOR_RANGE_0_255 : GST_VIDEO_COLOR_RANGE_16_235;
        if (sh->mtrx != DAV1D_MC_UNKNOWN) s->avis_col.matrix = gst_video_color_matrix_from_iso (sh->mtrx);
        /* as libavif does; caps without a matrix would mean BT.709 for HD */
        if (s->avis_col.matrix == GST_VIDEO_COLOR_MATRIX_UNKNOWN) s->avis_col.matrix = GST_VIDEO_COLOR_MATRIX_BT601;
        if (sh->trc != DAV1D_TRC_UNKNOWN) s->avis_col.transfer = gst_video_transfer_function_from_iso (sh->trc);
        if (sh->pri != DAV1D_COLOR_PRI_UNKNOWN) s->avis_col.primaries = gst_video_color_primaries_from_iso (sh->pri);
      }
    }
    gst_caps_unref (i420);
    if (peer) gst_caps_unref (peer);
  }
}

static void
push_avif_orientation (CutepiAnimDec * s)
{
  if (s->fmt != FMT_AVIF || s->avis || !s->avif || !s->avif->image) return;
  const avifImage *im = s->avif->image;
  gboolean has_rot = (im->transformFlags & AVIF_TRANSFORM_IROT) != 0;
  gboolean has_mir = (im->transformFlags & AVIF_TRANSFORM_IMIR) != 0;
  if (!has_rot && !has_mir) return;
  /* irot.angle is anti-clockwise 90 deg steps; GStreamer tags are clockwise. */
  int cw = has_rot ? ((4 - (im->irot.angle & 3)) & 3) : 0;
  gboolean flip = FALSE;
  if (has_mir) {
    flip = TRUE;
    if (im->imir.axis == 0) cw = (cw + 2) & 3; /* vertical flip = horizontal flip + 180 */
  }
  static const char *const tags[2][4] = {
    { "rotate-0", "rotate-90", "rotate-180", "rotate-270" },
    { "flip-rotate-0", "flip-rotate-90", "flip-rotate-180", "flip-rotate-270" }
  };
  GstTagList *tl = gst_tag_list_new (GST_TAG_IMAGE_ORIENTATION, tags[flip ? 1 : 0][cw], NULL);
  gst_pad_push_event (s->srcpad, gst_event_new_tag (tl));
}

static void
finish_playback (CutepiAnimDec * s)
{
  if (s->pushed == 0 && !s->quit && !GST_PAD_IS_FLUSHING (s->srcpad))
    GST_ELEMENT_ERROR (s, STREAM, DECODE, ("no valid frames decoded"), ("format %d", s->fmt));
  if (s->pushed > 0 && (s->segment.flags & GST_SEEK_FLAG_SEGMENT)) {
    GstClockTime pos = GST_CLOCK_TIME_IS_VALID (s->segment.position) ? s->segment.position : s->pts;
    gst_element_post_message (GST_ELEMENT (s), gst_message_new_segment_done (GST_OBJECT (s), GST_FORMAT_TIME, pos));
    gst_pad_push_event (s->srcpad, gst_event_new_segment_done (GST_FORMAT_TIME, pos));
  } else {
    gst_pad_push_event (s->srcpad, gst_event_new_eos ());
  }
}

static void
loop (CutepiAnimDec * s)
{
  if (s->need_caps) {
    if (s->fmt == FMT_JXL && !s->jxl_basic_done) {
      if (!dec_open_at_eos (s)) {
        GST_ELEMENT_ERROR (s, STREAM, DECODE, ("could not decode JPEG XL stream"), (NULL));
        gst_pad_push_event (s->srcpad, gst_event_new_eos ());
        goto pause;
      }
    }
    if (s->avis)
      avis_prepare_first (s);
    if (s->w <= 0 || s->h <= 0) {
      GST_ELEMENT_ERROR (s, STREAM, DECODE, ("could not determine image size"), ("format %d", s->fmt));
      gst_pad_push_event (s->srcpad, gst_event_new_eos ());
      goto pause;
    }
    push_caps (s);
    push_avif_orientation (s);
    s->need_caps = FALSE;
  }
  if (s->need_segment) {
    gst_pad_push_event (s->srcpad, gst_event_new_segment (&s->segment));
    s->need_segment = FALSE;
  }
  if (GST_CLOCK_TIME_IS_VALID (s->segment.stop) && s->pts >= s->segment.stop) {
    finish_playback (s);
    goto pause;
  }
  GstBuffer *b = NULL;
  GstClockTime dur = GST_CLOCK_TIME_NONE;
  gboolean ok = FALSE;
  gboolean is_table = (s->fmt == FMT_GIF || s->fmt == FMT_APNG || s->fmt == FMT_WEBP);
  if (is_table) {
    for (;;) {
      b = NULL;
      int tr = table_next_buf (s, &b, &dur);
      if (tr == 0) { ok = FALSE; break; }
      if (tr < 0) {
        if (GST_CLOCK_TIME_IS_VALID (dur)) s->pts += dur;
        if (GST_PAD_IS_FLUSHING (s->srcpad)) goto pause;
        continue;
      }
      ok = TRUE;
      if (s->have_eos && s->nframes == 1) dur = GST_CLOCK_TIME_NONE;
      if (GST_CLOCK_TIME_IS_VALID (s->seek_to) && GST_CLOCK_TIME_IS_VALID (dur) && s->pts + dur <= s->seek_to) {
        s->pts += dur;
        last_keep (s, b);
        gst_buffer_unref (b);
        b = NULL;
        if (GST_PAD_IS_FLUSHING (s->srcpad)) goto pause;        /* the next seek is waiting */
        continue;
      }
      break;
    }
    if (!ok) {
      if (b) gst_buffer_unref (b);
      if (s->quit || GST_PAD_IS_FLUSHING (s->srcpad)) goto pause;
      finish_playback (s);
      goto pause;
    }
  } else {
    GstFlowReturn ar = gst_buffer_pool_acquire_buffer (s->pool, &b, NULL);
    if (ar != GST_FLOW_OK) {
      if (ar == GST_FLOW_ERROR) GST_ELEMENT_ERROR (s, RESOURCE, NO_SPACE_LEFT, ("no memory for a picture"), (NULL));
      goto pause;
    }
    GstVideoMeta *vm = gst_buffer_get_video_meta (b);
    GstMapInfo m;
    if (!gst_buffer_map (b, &m, GST_MAP_WRITE)) { gst_buffer_unref (b); goto pause; }
    GstVideoInfo vi_out;
    if (s->avis_i420) {
      gst_video_info_set_format (&vi_out, GST_VIDEO_FORMAT_I420, s->w, s->h);
      if (vm) {
        for (guint p = 0; p < vm->n_planes; p++) {
          vi_out.offset[p] = vm->offset[p];
          vi_out.stride[p] = vm->stride[p];
        }
      }
    }
    int stride = vm ? vm->stride[0] : s->w * 4;
    guint8 *px = m.data + (vm ? vm->offset[0] : 0);
    for (;;) {
      gboolean skip_avis = s->avis && GST_CLOCK_TIME_IS_VALID (s->seek_to) &&
          s->avis_shown < s->seq[0].samples->len &&
          s->pts + g_array_index (s->seq[0].samples, av1_sample, s->avis_shown).dur <= s->seek_to;
      ok = dec_next (s, skip_avis ? NULL : px, stride, s->avis_i420 ? &vi_out : NULL, &dur);
      if (!ok) break;
      if (GST_CLOCK_TIME_IS_VALID (s->seek_to) && GST_CLOCK_TIME_IS_VALID (dur) && s->pts + dur <= s->seek_to) {
        s->pts += dur;
        if (GST_PAD_IS_FLUSHING (s->srcpad)) { ok = FALSE; break; }     /* the next seek is waiting */
        continue;
      }
      break;
    }
    gst_buffer_unmap (b, &m);
    if (!ok && (s->quit || GST_PAD_IS_FLUSHING (s->srcpad))) { gst_buffer_unref (b); goto pause; }
    if (!ok) {
      gst_buffer_unref (b);
      finish_playback (s);
      goto pause;
    }
  }
  s->seek_to = GST_CLOCK_TIME_NONE;
  if (GST_CLOCK_TIME_IS_VALID (s->segment.stop) && s->pts >= s->segment.stop) {
    gst_buffer_unref (b);
    finish_playback (s);
    goto pause;
  }
  if (GST_CLOCK_TIME_IS_VALID (s->segment.stop) && GST_CLOCK_TIME_IS_VALID (dur) && s->pts + dur > s->segment.stop)
    dur = s->segment.stop - s->pts;
  GST_BUFFER_PTS (b) = s->pts;
  GST_BUFFER_DURATION (b) = dur;
  if (GST_CLOCK_TIME_IS_VALID (dur)) s->pts += dur;
  s->segment.position = s->pts;
  if (is_table) last_keep (s, b);
  GstFlowReturn fr = gst_pad_push (s->srcpad, b);
  if (fr != GST_FLOW_OK) {
    if (fr == GST_FLOW_NOT_LINKED || fr < GST_FLOW_EOS) {
      GST_ELEMENT_FLOW_ERROR (s, fr);
      gst_pad_push_event (s->srcpad, gst_event_new_eos ());
    }
    goto pause;
  }
  s->pushed++;
  if (!GST_CLOCK_TIME_IS_VALID (dur) || (GST_CLOCK_TIME_IS_VALID (s->segment.stop) && s->pts >= s->segment.stop)) {
    finish_playback (s);
    goto pause;
  }
  return;
pause:
  gst_pad_pause_task (s->srcpad);
}

static gboolean
start_streaming (CutepiAnimDec * s)
{
  if (s->streaming) return TRUE;
  if (s->fmt == FMT_WEBP || s->fmt == FMT_APNG || s->fmt == FMT_GIF) {
    if (s->w > 0 && s->h > 0) {
      GstCaps *caps = make_out_caps (s);
      ensure_pool (s, caps);
      gst_caps_unref (caps);
    }
    workers_start (s);
  }
  GST_INFO_OBJECT (s, "streaming %dx%d (fmt=%d, frames_ready=%u, eos=%d)", s->w, s->h, s->fmt,
      s->frames->len, s->have_eos);
  gst_segment_init (&s->segment, GST_FORMAT_TIME);
  if (GST_CLOCK_TIME_IS_VALID (s->duration)) s->segment.duration = s->duration;
  s->need_caps = s->need_segment = TRUE;
  s->pts = 0;
  s->seek_to = GST_CLOCK_TIME_NONE;
  s->streaming = TRUE;
  return gst_pad_start_task (s->srcpad, (GstTaskFunction) loop, s, NULL);
}

static GstFlowReturn
sink_chain (GstPad * pad, GstObject * parent, GstBuffer * buf)
{
  CutepiAnimDec *s = (CutepiAnimDec *) parent;
  gboolean start_now = FALSE;
  gboolean too_big = FALSE;
  gboolean fatal_parse = FALSE;
  gboolean is_table = (s->fmt == FMT_GIF || s->fmt == FMT_APNG || s->fmt == FMT_WEBP);

  if (G_UNLIKELY (s->have_eos)) {
    gst_buffer_unref (buf);
    return GST_FLOW_EOS;
  }

  if (is_table) {
    /* Table formats: append and incrementally parse outside s->lock (only sink thread touches s->data). */
    GstMapInfo m;
    if (gst_buffer_map (buf, &m, GST_MAP_READ)) {
      /* with the records of the frames: a million 1x1 frames take a hundred times their size in the file */
      if (s->total_bytes + m.size + (gsize) s->frames_parsed * (sizeof (frame_info) + 128) > MAX_FILE) {
        too_big = TRUE;
      } else {
        s->total_bytes += m.size;
        g_byte_array_append (s->data, m.data, (guint) m.size);
      }
      gst_buffer_unmap (buf, &m);
    }
    gst_buffer_unref (buf);
    if (too_big) {
      GST_ELEMENT_ERROR (s, STREAM, TOO_LAZY, ("image file larger than 512 MB"), (NULL));
      return GST_FLOW_ERROR;
    }

    GPtrArray *batch = s->parse_batch;
    g_ptr_array_set_size (batch, 0);
    if (s->fmt == FMT_GIF) gif_parse_more (s, FALSE, batch);
    else if (s->fmt == FMT_APNG) apng_parse_more (s, FALSE, batch);
    else webp_parse_more (s, FALSE, batch);

    fatal_parse = s->parse_err;
    if (batch->len > 0 || fatal_parse) {
      g_mutex_lock (&s->lock);
      for (guint i = 0; i < batch->len; i++) {
        frame_info *f = g_ptr_array_index (batch, i);
        s->total_dur += f->dur;
        g_ptr_array_add (s->frames, f);
      }
      g_ptr_array_set_size (batch, 0);
      if (!fatal_parse && !s->streaming) {
        if (s->fmt == FMT_GIF && (s->frames->len >= 2 || (s->frames->len >= 1 && s->loops != 1)))
          start_now = TRUE;
        else if (s->fmt == FMT_APNG && s->frames->len >= 1 && s->a_actl_frames != 1)
          start_now = TRUE;
        else if (s->fmt == FMT_WEBP && s->w_is_anim && s->frames->len >= 1)
          start_now = TRUE;
      }
      g_cond_broadcast (&s->cond);
      g_mutex_unlock (&s->lock);
    }
  } else {
    g_mutex_lock (&s->lock);
    GstMapInfo m;
    if (gst_buffer_map (buf, &m, GST_MAP_READ)) {
      if (s->total_bytes + m.size > MAX_FILE) {
        too_big = TRUE;
      } else {
        s->total_bytes += m.size;
        g_byte_array_append (s->data, m.data, (guint) m.size);
      }
      gst_buffer_unmap (buf, &m);
    }
    gst_buffer_unref (buf);
    if (too_big) {
      g_mutex_unlock (&s->lock);
      GST_ELEMENT_ERROR (s, STREAM, TOO_LAZY, ("image file larger than 512 MB"), (NULL));
      return GST_FLOW_ERROR;
    }

    gboolean wake = FALSE;
    if (s->fmt == FMT_AVIF) {
      guint prev0 = s->seq[0].ready, prev1 = s->seq[1].ready;
      if (!s->avis_checked_hdr)
        avis_try_faststart_locked (s);
      if (s->avis_faststart) {
        avis_extract_ready_locked (s);
        if (s->seq[0].ready > prev0 || s->seq[1].ready > prev1)
          wake = TRUE;
        if (!s->streaming && s->seq[0].ready >= 1 && (!s->seq[1].samples || s->seq[1].ready >= 1))
          start_now = TRUE;
      }
    } else if (s->fmt == FMT_JXL) {
      if (!s->streaming && s->data->len >= 64) {
        start_now = TRUE;
        wake = TRUE;
      } else if (s->data->len - s->jxl_pos >= 65536) {
        wake = TRUE;
      }
    }
    if (wake)
      g_cond_broadcast (&s->cond);
    g_mutex_unlock (&s->lock);
  }

  if (fatal_parse) {
    GST_ELEMENT_ERROR (s, STREAM, DECODE, ("could not decode this image"), ("format %d", s->fmt));
    return GST_FLOW_ERROR;
  }
  if (start_now && !start_streaming (s))
    return GST_FLOW_ERROR;
  return GST_FLOW_OK;
}

static gboolean run_seek (CutepiAnimDec * s, gdouble rate, GstSeekFlags flags,
    GstSeekType st, gint64 start, GstSeekType et, gint64 stop);

static gboolean
sink_event (GstPad * pad, GstObject * parent, GstEvent * ev)
{
  CutepiAnimDec *s = (CutepiAnimDec *) parent;
  switch (GST_EVENT_TYPE (ev)) {
    case GST_EVENT_CAPS: {
      GstCaps *caps;
      gst_event_parse_caps (ev, &caps);
      GstStructure *st = gst_caps_get_structure (caps, 0);
      const char *name = gst_structure_get_name (st);
      s->fmt = !strcmp (name, "image/gif") ? FMT_GIF :
          !strcmp (name, "image/webp") && L.webp ? FMT_WEBP :
          !strcmp (name, "video/x-apng") ? FMT_APNG :
          !strcmp (name, "image/avif") && L.avif ? FMT_AVIF :
          !strcmp (name, "image/jxl") && L.jxl ? FMT_JXL : FMT_NONE;
      gst_event_unref (ev);
      return s->fmt != FMT_NONE;
    }
    case GST_EVENT_SEGMENT:
      gst_event_unref (ev);
      return TRUE;
    case GST_EVENT_EOS: {
      gst_event_unref (ev);
      if (s->have_eos) return TRUE;
      gboolean is_table = (s->fmt == FMT_GIF || s->fmt == FMT_APNG || s->fmt == FMT_WEBP);
      GPtrArray *batch = s->parse_batch;
      if (is_table) {
        g_ptr_array_set_size (batch, 0);
        if (s->fmt == FMT_GIF) gif_parse_more (s, TRUE, batch);
        else if (s->fmt == FMT_APNG) apng_parse_more (s, TRUE, batch);
        else webp_parse_more (s, TRUE, batch);
      }
      g_mutex_lock (&s->lock);
      s->have_eos = TRUE;
      if (is_table) {
        for (guint i = 0; i < batch->len; i++) {
          frame_info *f = g_ptr_array_index (batch, i);
          s->total_dur += f->dur;
          g_ptr_array_add (s->frames, f);
        }
        g_ptr_array_set_size (batch, 0);
        if (s->frames->len > 0) {
          s->nframes = s->frames->len;
          if (s->nframes > 1) s->duration = s->total_dur;
        }
      } else if (s->fmt == FMT_AVIF && s->avis_faststart) {
        avis_extract_ready_locked (s);
      }
      gboolean need_open = !s->streaming;
      gboolean have_dur = GST_CLOCK_TIME_IS_VALID (s->duration);
      gboolean do_seek = s->pending_seek;
      gdouble sr = s->p_rate; GstSeekFlags sf = s->p_flags;
      GstSeekType sst = s->p_st, set = s->p_et; gint64 sstart = s->p_start, sstop = s->p_stop;
      s->pending_seek = FALSE;
      g_cond_broadcast (&s->cond);
      g_mutex_unlock (&s->lock);

      if (need_open) {
        if (!dec_open_at_eos (s) || !start_streaming (s)) {
          GST_ELEMENT_ERROR (s, STREAM, DECODE, ("could not decode this image"), ("format %d", s->fmt));
          return FALSE;
        }
        have_dur = GST_CLOCK_TIME_IS_VALID (s->duration);
      }
      if (have_dur)
        gst_element_post_message (GST_ELEMENT (s), gst_message_new_duration_changed (GST_OBJECT (s)));
      if (do_seek)
        run_seek (s, sr, sf, sst, sstart, set, sstop);
      return TRUE;
    }
    case GST_EVENT_FLUSH_START:
    case GST_EVENT_FLUSH_STOP:
      gst_event_unref (ev);
      return TRUE;
    case GST_EVENT_STREAM_START:
    default:
      return gst_pad_event_default (pad, parent, ev);
  }
}

static gboolean
run_seek (CutepiAnimDec * s, gdouble rate, GstSeekFlags flags, GstSeekType st, gint64 start, GstSeekType et, gint64 stop)
{
  gboolean flush = (flags & GST_SEEK_FLAG_FLUSH) != 0;
  if (flush) gst_pad_push_event (s->srcpad, gst_event_new_flush_start ());
  else gst_pad_pause_task (s->srcpad);
  GST_PAD_STREAM_LOCK (s->srcpad);
  if (flush) gst_pad_push_event (s->srcpad, gst_event_new_flush_stop (TRUE));
  gboolean update;
  gst_segment_do_seek (&s->segment, rate, GST_FORMAT_TIME, flags, st, start, et, stop, &update);
  if (GST_CLOCK_TIME_IS_VALID (s->duration)) s->segment.duration = s->duration;
  gboolean ok = dec_reset (s);
  s->seek_to = s->segment.position > 0 ? s->segment.position : GST_CLOCK_TIME_NONE;
  if (flush) s->segment.start = s->segment.time = s->segment.position;
  s->need_segment = TRUE;
  if (ok) gst_pad_start_task (s->srcpad, (GstTaskFunction) loop, s, NULL);
  GST_PAD_STREAM_UNLOCK (s->srcpad);
  return ok;
}

static gboolean
src_event (GstPad * pad, GstObject * parent, GstEvent * ev)
{
  CutepiAnimDec *s = (CutepiAnimDec *) parent;
  if (GST_EVENT_TYPE (ev) == GST_EVENT_QOS || GST_EVENT_TYPE (ev) == GST_EVENT_NAVIGATION ||
      GST_EVENT_TYPE (ev) == GST_EVENT_RECONFIGURE) {
    gst_event_unref (ev);
    return TRUE;
  }
  if (GST_EVENT_TYPE (ev) != GST_EVENT_SEEK) return gst_pad_event_default (pad, parent, ev);
  gdouble rate; GstFormat fmt; GstSeekFlags flags; GstSeekType st, et; gint64 start, stop;
  gst_event_parse_seek (ev, &rate, &fmt, &flags, &st, &start, &et, &stop);
  gst_event_unref (ev);
  if (fmt != GST_FORMAT_TIME || rate <= 0) return FALSE;
  g_mutex_lock (&s->lock);
  if (!s->have_eos) {
    s->pending_seek = TRUE;
    s->p_rate = rate; s->p_flags = flags; s->p_st = st; s->p_et = et; s->p_start = start; s->p_stop = stop;
    g_mutex_unlock (&s->lock);
    return TRUE;
  }
  g_mutex_unlock (&s->lock);
  return run_seek (s, rate, flags, st, start, et, stop);
}

static gboolean
src_query (GstPad * pad, GstObject * parent, GstQuery * q)
{
  CutepiAnimDec *s = (CutepiAnimDec *) parent;
  switch (GST_QUERY_TYPE (q)) {
    case GST_QUERY_DURATION: {
      GstFormat f;
      gst_query_parse_duration (q, &f, NULL);
      if (f != GST_FORMAT_TIME || !GST_CLOCK_TIME_IS_VALID (s->duration)) return FALSE;
      gst_query_set_duration (q, GST_FORMAT_TIME, s->duration);
      return TRUE;
    }
    case GST_QUERY_SEEKING: {
      GstFormat f;
      gst_query_parse_seeking (q, &f, NULL, NULL, NULL);
      if (f != GST_FORMAT_TIME) return FALSE;
      gst_query_set_seeking (q, GST_FORMAT_TIME, s->have_eos, 0,
          GST_CLOCK_TIME_IS_VALID (s->duration) ? (gint64) s->duration : -1);
      return TRUE;
    }
    default:
      return gst_pad_query_default (pad, parent, q);
  }
}

static void
reset_stream_state (CutepiAnimDec * s)
{
  g_byte_array_set_size (s->data, 0);
  s->parse_pos = 0;
  s->g_scan_pos = 0;
  s->total_bytes = 0;
  s->have_eos = FALSE;
  s->streaming = FALSE;
  s->pushed = 0;
  s->pending_seek = FALSE;
  s->parse_err = FALSE;
  s->parse_done = FALSE;
  s->hdr_done = FALSE;
  s->g_pal_n = 0;
  s->g_dispose = 0;
  s->g_trans = -1;
  s->g_delay = 0;
  s->a_actl_frames = 0;
  s->a_before_idat = TRUE;
  s->a_alpha = FALSE;
  s->a_fast_blocked = FALSE;
  if (s->a_cur) { frame_info_free (s->a_cur); s->a_cur = NULL; }
  if (s->a_cur_ba) { g_byte_array_unref (s->a_cur_ba); s->a_cur_ba = NULL; }
  for (guint i = 0; i < s->parse_batch->len; i++)
    frame_info_free (g_ptr_array_index (s->parse_batch, i));
  g_ptr_array_set_size (s->parse_batch, 0);
  s->w_is_anim = FALSE;
  s->w_still_mode = FALSE;
  s->w_prev_clear = TRUE;
  s->w = s->h = 0;
  s->loops = 1;
  s->duration = GST_CLOCK_TIME_NONE;
  s->total_dur = 0;
  s->nframes = 0;
  s->frames_parsed = 0;
  s->quit = FALSE;
}

static GstStateChangeReturn
change_state (GstElement * e, GstStateChange t)
{
  CutepiAnimDec *s = (CutepiAnimDec *) e;
  if (t == GST_STATE_CHANGE_READY_TO_PAUSED) {
    reset_stream_state (s);
  }
  if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {
    /* Before the parent: it waits for the streaming task, which may be waiting here for more of the file. */
    g_mutex_lock (&s->lock);
    s->quit = TRUE;
    g_cond_broadcast (&s->cond);
    g_mutex_unlock (&s->lock);
  }
  GstStateChangeReturn r = GST_ELEMENT_CLASS (cutepi_anim_dec_parent_class)->change_state (e, t);
  if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {
    gst_pad_stop_task (s->srcpad);
    dec_close (s);
    if (s->pool) {
      gst_buffer_pool_set_active (s->pool, FALSE);
      gst_object_unref (s->pool);
      s->pool = NULL;
    }
    reset_stream_state (s);
  }
  return r;
}

static void
finalize (GObject * o)
{
  CutepiAnimDec *s = (CutepiAnimDec *) o;
  dec_close (s);
  if (s->parse_batch) {
    for (guint i = 0; i < s->parse_batch->len; i++)
      frame_info_free (g_ptr_array_index (s->parse_batch, i));
    g_ptr_array_free (s->parse_batch, TRUE);
    s->parse_batch = NULL;
  }
  g_byte_array_unref (s->data);
  g_ptr_array_unref (s->frames);
  g_mutex_clear (&s->lock);
  g_cond_clear (&s->cond);
  g_mutex_clear (&s->comp_lock);
  g_cond_clear (&s->comp_cond_work);
  g_cond_clear (&s->comp_cond_done);
  G_OBJECT_CLASS (cutepi_anim_dec_parent_class)->finalize (o);
}

static void
cutepi_anim_dec_init (CutepiAnimDec * s)
{
  s->sinkpad = gst_pad_new_from_template (gst_element_class_get_pad_template (GST_ELEMENT_GET_CLASS (s), "sink"), "sink");
  gst_pad_set_chain_function (s->sinkpad, sink_chain);
  gst_pad_set_event_function (s->sinkpad, sink_event);
  gst_element_add_pad (GST_ELEMENT (s), s->sinkpad);
  s->srcpad = gst_pad_new_from_static_template (&src_tmpl, "src");
  gst_pad_set_event_function (s->srcpad, src_event);
  gst_pad_set_query_function (s->srcpad, src_query);
  gst_pad_use_fixed_caps (s->srcpad);
  gst_element_add_pad (GST_ELEMENT (s), s->srcpad);
  s->data = g_byte_array_new ();
  s->duration = GST_CLOCK_TIME_NONE;
  s->frames = g_ptr_array_new_with_free_func (frame_info_free);
  s->parse_batch = g_ptr_array_new ();
  const char *ew = g_getenv ("CUTEPI_ANIM_WORKERS");
  s->n_workers = ew ? CLAMP (atoi (ew), 1, MAX_WORKERS) : CLAMP ((gint) g_get_num_processors (), 1, MAX_WORKERS);
  s->ring_size = CLAMP (s->n_workers + 2, 4, 18);
  g_mutex_init (&s->lock);
  g_cond_init (&s->cond);
  g_mutex_init (&s->comp_lock);
  g_cond_init (&s->comp_cond_work);
  g_cond_init (&s->comp_cond_done);
}

static void
cutepi_anim_dec_class_init (CutepiAnimDecClass * k)
{
  GstElementClass *ek = GST_ELEMENT_CLASS (k);
  G_OBJECT_CLASS (k)->finalize = finalize;
  ek->change_state = change_state;
  load_libs ();
  GString *sc = g_string_new ("image/gif; video/x-apng");
  if (L.webp) g_string_append (sc, "; image/webp");
  if (L.avif) g_string_append (sc, "; image/avif");
  if (L.jxl) g_string_append (sc, "; image/jxl");
  GstCaps *sink_caps = gst_caps_from_string (sc->str);
  g_string_free (sc, TRUE);
  gst_element_class_add_pad_template (ek, gst_pad_template_new ("sink", GST_PAD_SINK, GST_PAD_ALWAYS, sink_caps));
  gst_caps_unref (sink_caps);
  gst_element_class_add_static_pad_template (ek, &src_tmpl);
  gst_element_class_set_static_metadata (ek, "CuTePi animated image decoder", "Codec/Decoder/Image",
      "Animated GIF, APNG, WebP, AVIF and JPEG XL (and their stills) to RGBA/I420 at the file's own frame timing",
      "CuTePi");
}

int
cutepi_animdec_register (GstPlugin * plugin, int rank)
{
  GST_DEBUG_CATEGORY_INIT (animdec_debug, "cutepianimdec", 0, "CuTePi animated image decoder");
  load_libs ();
  int have = (L.webp ? 1 : 0) | 2 | (L.avif ? 4 : 0) | (L.jxl ? 8 : 0) | 16;
  /* above GStreamer's PNG finder, which is certain of every PNG and would be asked first about an APNG named .png */
  gst_type_find_register (plugin, "cutepi/apng", GST_RANK_PRIMARY + 20, apng_typefind, "png,apng",
      gst_static_caps_get (&apng_caps), NULL, NULL);
  if (L.avif)
    gst_type_find_register (plugin, "cutepi/avif", GST_RANK_PRIMARY + 1, avif_typefind, "avif,avifs",
        gst_static_caps_get (&avif_caps), NULL, NULL);
  if (L.jxl)
    gst_type_find_register (plugin, "cutepi/jxl", GST_RANK_PRIMARY + 1, jxl_typefind, "jxl",
        gst_static_caps_get (&jxl_caps), NULL, NULL);
  if (!gst_element_register (plugin, "cutepianimdec", rank, cutepi_anim_dec_get_type ())) return 0;
  return have;
}

#ifdef STANDALONE_PLUGIN
#ifndef PACKAGE
#define PACKAGE "cutepianimdec"
#endif
static gboolean
plugin_init (GstPlugin * p)
{
  return cutepi_animdec_register (p, GST_RANK_PRIMARY + 1);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepianimdec, "Animated GIF, APNG, WebP, AVIF and JPEG XL with alpha, frames decoded in parallel", plugin_init, "1.0", "LGPL",
    "raspberry-pi-video-codec-performance", "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif

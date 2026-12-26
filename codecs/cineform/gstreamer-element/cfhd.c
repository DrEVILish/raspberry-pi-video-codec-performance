/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepicfhddec: CineForm decoding, a frame per core (CineForm is intra-only).
 *
 * Three decoders, tried in this order:
 * 1. cfhd_fast.h, for progressive 10-bit 4:2:2, which is nearly all CineForm.
 * 2. The GoPro CineForm SDK (../cineform-sdk-aarch64), for RGB, RGBA, Bayer and interlaced. Its own multithreading is
 *    not used: its output differs by +-1 from run to run, and a sample it rejects leaves its thread queue broken.
 * 3. FFmpeg's avdec_cfhd, for the rest of a stream from the first sample the SDK rejects.
 *
 * The SDK is loaded at run time (dlmopen libcutepi-cfhd.so), and the element registers only where it is installed.
 * Output: YUY2 for YUV and RGB CineForm (feeds the ISP and the display planes directly), BGRA for RGBA CineForm (keeps
 * the alpha), written straight into the output buffer. A sample nothing can decode is dropped with a warning. */
#define _GNU_SOURCE
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/gstvideodecoder.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../../common/aligned_pool.h"
#include "CFHDDecoder.h"
#include "CFHDMetadata.h"
#include "cfhd_fast.h"

GST_DEBUG_CATEGORY_STATIC (cfhd_debug);
#define GST_CAT_DEFAULT cfhd_debug

#define MAX_WORKERS 12
/* Copies of the SDK. Each takes static TLS, of which glibc has a fixed amount: with 7 loaded, GStreamer's FFmpeg plugin
 * no longer loads in the process (its libgomp finds none left). */
#define MAX_COPIES 4
#define SAMPLE_PAD 65536        /* the SDK's entropy decoder reads past the end of a sample */

typedef struct {
  CFHD_Error (*open) (CFHD_DecoderRef *, CFHD_ALLOCATOR *);
  CFHD_Error (*prepare) (CFHD_DecoderRef, int, int, CFHD_PixelFormat, CFHD_DecodedResolution, CFHD_DecodingFlags,
      void *, size_t, int *, int *, CFHD_PixelFormat *);
  CFHD_Error (*decode) (CFHD_DecoderRef, void *, size_t, void *, int);
  CFHD_Error (*close) (CFHD_DecoderRef);
  CFHD_Error (*md_open) (CFHD_MetadataRef *);
  CFHD_Error (*md_init) (CFHD_MetadataRef, CFHD_MetadataTrack, void *, size_t);
  CFHD_Error (*md_set) (CFHD_DecoderRef, CFHD_MetadataRef, unsigned int, CFHD_MetadataType, void *, size_t);
  CFHD_Error (*md_close) (CFHD_MetadataRef);
} CfhdLib;

/* The SDK keeps global state that concurrent decoder instances share: two decoders on alternate frames gave
 * output differing by +-1 from a single decoder (1% of samples). Each worker therefore loads its own copy of the
 * library in a separate link namespace (dlmopen LM_ID_NEWLM), so no globals are shared. */
static CfhdLib libs[MAX_COPIES];
static int nlibs;
/* A copy serves one worker of one element at a time: two elements (a preview next to the wall) sharing a copy
 * would share its globals again. */
static gboolean lib_used[MAX_COPIES];
static GMutex lib_lock;


typedef struct _Worker Worker;
typedef struct {
  GstVideoCodecFrame *frame;
  GstVideoFrame vf;             /* the mapped output buffer */
  GstMapInfo in;                /* the mapped input buffer */
  gboolean done, ok;
} Job;

typedef struct _CutepiCfhdDec CutepiCfhdDec;
struct _Worker {
  CutepiCfhdDec *self;
  CfhdLib *lib;                 /* NULL: every copy is taken, this worker has the fast decoder only */
  CFHD_DecoderRef dec;
  CFHD_MetadataRef md;
  GThread *thread;
  cf_dec *fast;                 /* the 4:2:2 decoder of cfhd_fast.h: tried first */
  int slot;                     /* its library copy in libs[] / lib_used[] */
  gboolean quit;
};

struct _CutepiCfhdDec {
  GstVideoDecoder parent;
  gint n_workers;               /* the property: 0 = auto, or how many to ask for */
  gint n_active;
  gboolean sdk;                 /* the stream needs the SDK: only workers with a copy take jobs. Needs lock */
  Worker workers[MAX_WORKERS];
  GQueue todo;                  /* queued Jobs waiting for any idle worker (work-stealing) */
  GQueue pending;               /* Jobs in decode order */
  GMutex lock;
  GCond cond;
  gboolean prepared;
  guint32 coded;                /* coded_size() the decoders are prepared for */
  CFHD_PixelFormat pixfmt;
  GstVideoCodecState *input_state;
  guint64 rejected, decoded;
  /* Fallback for streams the SDK rejects (CineForm written by FFmpeg's encoder: two thirds of a 4:2:2 file's
   * samples): FFmpeg's decoder in a small internal pipeline, used for the rest of the stream from the first
   * rejected sample on. */
  gboolean fallback;
  GstElement *fb, *fb_src, *fb_sink;
};
typedef struct { GstVideoDecoderClass parent; } CutepiCfhdDecClass;
GType cutepi_cfhd_dec_get_type (void);
G_DEFINE_TYPE (CutepiCfhdDec, cutepi_cfhd_dec, GST_TYPE_VIDEO_DECODER);

enum { PROP_0, PROP_N_WORKERS };

static GstStaticPadTemplate sink_tmpl = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-cineform"));
static GstStaticPadTemplate src_tmpl = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw, format=(string){ YUY2, BGRA }"));

/* The sample with the zeroed tail the SDK wants. */
static uint8_t *
padded (const GstMapInfo * in)
{
  uint8_t *p = aligned_alloc (64, (in->size + SAMPLE_PAD + 63) & ~(size_t) 63);
  if (p) {
    memcpy (p, in->data, in->size);
    memset (p + in->size, 0, SAMPLE_PAD);
  }
  return p;
}

/* The value of a tag in the sample's headers (big-endian tag/value pairs before the first band), or 0. Steps over the
 * channel index and the metadata: their contents can look like tags. */
static guint
header_tag (const uint8_t * s, size_t n, int want)
{
  for (size_t i = 0; i + 4 <= n;) {
    const int tag = abs ((gint16) GST_READ_UINT16_BE (s + i));
    const guint v = GST_READ_UINT16_BE (s + i + 2);
    if (tag == want)
      return v;
    if (tag == 4)
      break;
    i += 4 + (tag == 2 || (tag >= 0x4000 && tag <= 0x40ff) ? (size_t) v * 4 : 0);
  }
  return 0;
}

/* Width << 16 | height of a sample that is one whole picture (types 3 and 9). 0 for the rest: half of a two-frame group
 * or damage, neither of which may go to the SDK (it can abort). */
static guint32
coded_size (const uint8_t * s, size_t n)
{
  const guint type = header_tag (s, n, 1), w = header_tag (s, n, 20), h = header_tag (s, n, 21);
  return (type == 3 || type == 9) && w && h ? w << 16 | h : 0;
}

static gpointer
worker_main (gpointer data)
{
  Worker *w = data;
  CutepiCfhdDec *self = w->self;
  g_mutex_lock (&self->lock);
  for (;;) {
    while (!w->quit && (g_queue_is_empty (&self->todo) || (self->sdk && !w->lib)))
      g_cond_wait (&self->cond, &self->lock);
    if (w->quit)
      break;
    Job *j = g_queue_pop_head (&self->todo);
    g_mutex_unlock (&self->lock);
    int pitch = GST_VIDEO_FRAME_PLANE_STRIDE (&j->vf, 0);
    uint8_t *out = GST_VIDEO_FRAME_PLANE_DATA (&j->vf, 0);
    if (self->pixfmt == CFHD_PIXEL_FORMAT_BGRA) {
      /* The SDK writes RGB formats bottom-up: hand it the last row and a negative pitch. */
      out += (size_t) pitch * (GST_VIDEO_FRAME_HEIGHT (&j->vf) - 1);
      pitch = -pitch;
    }
    gboolean ok = self->pixfmt == CFHD_PIXEL_FORMAT_YUY2 && cf_decode (w->fast, j->in.data, j->in.size,
        GST_VIDEO_FRAME_WIDTH (&j->vf), GST_VIDEO_FRAME_HEIGHT (&j->vf), out, pitch);
    if (!ok && !w->lib && self->workers[0].lib) {
      g_mutex_lock (&self->lock);
      self->sdk = TRUE;
      g_queue_push_head (&self->todo, j);
      g_cond_broadcast (&self->cond);
      continue;
    }
    if (!ok && w->lib) {
      uint8_t *p = padded (&j->in);
      /* given a sample of another size, the SDK writes past the picture */
      ok = p && self->coded && coded_size (p, j->in.size) == self->coded && w->lib->decode (w->dec, p, j->in.size, out, pitch) == CFHD_ERROR_OKAY;
      free (p);
    }
    g_mutex_lock (&self->lock);
    j->ok = ok;
    j->done = TRUE;
    g_cond_broadcast (&self->cond);
  }
  g_mutex_unlock (&self->lock);
  return NULL;
}

/* Closes the workers' decoders and gives their library copies back. */
static void
c_release (CutepiCfhdDec * self)
{
  g_mutex_lock (&self->lock);
  for (int i = 0; i < self->n_active; i++)
    self->workers[i].quit = TRUE;
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
  for (int i = 0; i < self->n_active; i++) {
    Worker *w = &self->workers[i];
    if (w->thread)
      g_thread_join (w->thread);
    if (w->md)
      w->lib->md_close (w->md);
    if (w->dec)
      w->lib->close (w->dec);
    free (w->fast->mem);
    g_free (w->fast);
    if (w->lib) {
      g_mutex_lock (&lib_lock);
      lib_used[w->slot] = FALSE;
      g_mutex_unlock (&lib_lock);
    }
    memset (w, 0, sizeof *w);
  }
  self->n_active = 0;
}

static void
acquire_sdk (CutepiCfhdDec * self)
{
  g_mutex_lock (&self->lock);
  for (int i = 0, k = 0; i < self->n_active; i++) {
    Worker *w = &self->workers[i];
    if (w->lib)
      continue;
    g_mutex_lock (&lib_lock);
    while (k < nlibs && lib_used[k])
      k++;
    if (k < nlibs) {
      lib_used[k] = TRUE;
      w->slot = k;
      w->lib = &libs[k];
    }
    g_mutex_unlock (&lib_lock);
    if (w->lib && (w->lib->open (&w->dec, NULL) || w->lib->md_open (&w->md))) {
      w->dec = NULL;
      w->md = NULL;
      g_mutex_lock (&lib_lock);
      lib_used[w->slot] = FALSE;
      g_mutex_unlock (&lib_lock);
      w->lib = NULL;
    }
  }
  g_mutex_unlock (&self->lock);
}

static gboolean
c_start (GstVideoDecoder * dec)
{
  CutepiCfhdDec *self = (CutepiCfhdDec *) dec;
  self->prepared = FALSE;
  self->fallback = FALSE;
  self->rejected = 0;
  self->decoded = 0;
  self->sdk = FALSE;
  self->n_active = self->n_workers > 0 ? self->n_workers : (gint) MIN (g_get_num_processors (), MAX_WORKERS);
  memset (self->workers, 0, sizeof self->workers);
  for (int i = 0; i < self->n_active; i++) {
    Worker *w = &self->workers[i];
    w->self = self;
    w->fast = g_new0 (cf_dec, 1);
    w->thread = g_thread_new ("cfhd-worker", worker_main, w);
  }
  return TRUE;
}

static void fb_stop (CutepiCfhdDec * self);

/* Decodes one sample with FFmpeg's CineForm decoder into vf. */
static gboolean
fb_decode (CutepiCfhdDec * self, const uint8_t * sample, size_t size, GstVideoFrame * vf)
{
  if (!self->fb) {
    /* one thread: with more it holds pictures back, and this waits for each sample's picture. No errors allowed: the
     * wait then ends at once for a damaged sample */
    gchar *d = g_strdup_printf ("appsrc name=s format=time ! avdec_cfhd max-threads=1 max-errors=0 ! videoconvert ! video/x-raw,format=%s ! "
        "appsink name=k sync=false max-buffers=2", self->pixfmt == CFHD_PIXEL_FORMAT_BGRA ? "BGRA" : "YUY2");
    GError *e = NULL;
    self->fb = gst_parse_launch_full (d, NULL, GST_PARSE_FLAG_FATAL_ERRORS, &e);  /* no avdec_cfhd: no pipeline */
    g_free (d);
    if (!self->fb) {
      GST_ERROR_OBJECT (self, "no FFmpeg CineForm fallback: %s", e ? e->message : "?");
      g_clear_error (&e);
      return FALSE;
    }
    self->fb_src = gst_bin_get_by_name (GST_BIN (self->fb), "s");
    self->fb_sink = gst_bin_get_by_name (GST_BIN (self->fb), "k");
    g_object_set (self->fb_src, "caps", self->input_state->caps, NULL);
    gst_element_set_state (self->fb, GST_STATE_PLAYING);
  }
  gst_app_src_push_buffer (GST_APP_SRC (self->fb_src), gst_buffer_new_memdup (sample, size));
  GstSample *smp = gst_app_sink_try_pull_sample (GST_APP_SINK (self->fb_sink), 5 * GST_SECOND);
  if (!smp) {
    fb_stop (self);             /* a picture arriving late would be taken for the next frame's: start afresh */
    return FALSE;
  }
  GstVideoInfo vi;
  GstVideoFrame in;
  gboolean ok = gst_video_info_from_caps (&vi, gst_sample_get_caps (smp)) &&
      gst_video_frame_map (&in, &vi, gst_sample_get_buffer (smp), GST_MAP_READ);
  if (ok) {
    ok = gst_video_frame_copy (vf, &in);
    gst_video_frame_unmap (&in);
  }
  gst_sample_unref (smp);
  return ok;
}

static void
fb_stop (CutepiCfhdDec * self)
{
  if (!self->fb)
    return;
  gst_element_set_state (self->fb, GST_STATE_NULL);
  gst_clear_object (&self->fb_src);
  gst_clear_object (&self->fb_sink);
  gst_clear_object (&self->fb);
}

/* Wait for the oldest job and hand its frame downstream (or drop it). Called with the stream lock. */
static GstFlowReturn
finish_oldest (CutepiCfhdDec * self)
{
  g_mutex_lock (&self->lock);
  Job *j = g_queue_pop_head (&self->pending);
  if (!j) {
    g_mutex_unlock (&self->lock);
    return GST_FLOW_OK;
  }
  while (!j->done)
    g_cond_wait (&self->cond, &self->lock);
  g_mutex_unlock (&self->lock);
  gboolean ok = j->ok;
  if (ok) {
    self->decoded++;
  } else {
    self->rejected++;
    if (!self->decoded) {
      if (!self->fallback)
        GST_WARNING_OBJECT (self, "CineForm sample %u rejected by the SDK: FFmpeg's decoder takes the rest of the stream",
            j->frame->system_frame_number);
      self->fallback = TRUE;
    }
    ok = fb_decode (self, j->in.data, j->in.size, &j->vf);
  }
  gst_video_frame_unmap (&j->vf);
  GstVideoCodecFrame *f = j->frame;
  gst_buffer_unmap (f->input_buffer, &j->in);
  g_free (j);
  if (!ok)
    return gst_video_decoder_drop_frame (GST_VIDEO_DECODER (self), f);
  return gst_video_decoder_finish_frame (GST_VIDEO_DECODER (self), f);
}

static GstFlowReturn
finish_all (CutepiCfhdDec * self)
{
  GstFlowReturn ret = GST_FLOW_OK;
  while (self->pending.length) {
    GstFlowReturn r = finish_oldest (self);
    if (r != GST_FLOW_OK && ret == GST_FLOW_OK)
      ret = r;
  }
  return ret;
}

static gboolean c_flush (GstVideoDecoder * dec);

static gboolean
c_stop (GstVideoDecoder * dec)
{
  CutepiCfhdDec *self = (CutepiCfhdDec *) dec;
  c_flush (dec);
  c_release (self);
  fb_stop (self);
  self->fallback = FALSE;
  g_clear_pointer (&self->input_state, gst_video_codec_state_unref);
  return TRUE;
}

/* Another stream or picture size: shows what is in flight as it was, and starts again from the first decoder. */
static GstFlowReturn
forget (CutepiCfhdDec * self)
{
  GstFlowReturn ret = finish_all (self);
  fb_stop (self);
  g_mutex_lock (&self->lock);
  self->sdk = FALSE;
  g_mutex_unlock (&self->lock);
  self->fallback = self->prepared = FALSE;
  self->decoded = 0;
  return ret;
}

static gboolean
c_set_format (GstVideoDecoder * dec, GstVideoCodecState * state)
{
  CutepiCfhdDec *self = (CutepiCfhdDec *) dec;
  forget (self);
  g_clear_pointer (&self->input_state, gst_video_codec_state_unref);
  self->input_state = gst_video_codec_state_ref (state);
  return TRUE;
}

/* First sample: choose the output (BGRA when the stream carries alpha, else YUY2), prepare every decoder
 * single-threaded, and negotiate. */
static gboolean
prepare (CutepiCfhdDec * self, uint8_t * sample, size_t size)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  const guint enc_fmt = header_tag (sample, size, 84);
  const gboolean rgba = enc_fmt == 4;   /* encoded format: RGBA 4:4:4:4 */
  const gboolean rgb = enc_fmt == 3;    /* encoded format: RGB 4:4:4 -> SDK converts to BT.709 YUY2 */
  self->coded = coded_size (sample, size);
  self->pixfmt = rgba ? CFHD_PIXEL_FORMAT_BGRA : CFHD_PIXEL_FORMAT_YUY2;
  int w = 0, h = 0;
  gboolean fast_ok = !rgba && self->coded && cf_parse (self->workers[0].fast, sample, size);
  if (fast_ok) {
    w = self->workers[0].fast->width;
    h = self->workers[0].fast->height;
  } else if (self->coded) {
    acquire_sdk (self);
    for (int i = 0; i < self->n_active && self->workers[i].lib; i++) {
      Worker *wk = &self->workers[i];
      CFHD_PixelFormat actual;
      if (wk->lib->prepare (wk->dec, 0, 0, self->pixfmt, CFHD_DECODED_RESOLUTION_FULL, CFHD_DECODING_FLAGS_NONE,
              sample, size, &w, &h, &actual) || actual != self->pixfmt) {
        GST_WARNING_OBJECT (self, "the SDK cannot prepare for this stream: FFmpeg's decoder takes it");
        self->fallback = TRUE;
        break;
      }
      unsigned int one = 1;
      wk->lib->md_init (wk->md, METADATATYPE_ORIGINAL, sample, size);
      wk->lib->md_set (wk->dec, wk->md, TAG_CPU_MAX, METADATATYPE_UINT32, &one, sizeof one);
    }
  }
  if (!self->coded)
    self->fallback = TRUE;
  if (self->fallback || (!fast_ok && !self->workers[0].lib)) {
    const GstVideoInfo *vi = &self->input_state->info;
    w = GST_VIDEO_INFO_WIDTH (vi);
    h = GST_VIDEO_INFO_HEIGHT (vi);
    if (w <= 0 || h <= 0)
      return FALSE;
  }
  GstVideoCodecState *st = gst_video_decoder_set_output_state (dec,
      self->pixfmt == CFHD_PIXEL_FORMAT_BGRA ? GST_VIDEO_FORMAT_BGRA : GST_VIDEO_FORMAT_YUY2, w, h, self->input_state);
  if (!st)                      /* GStreamer refuses the size */
    return FALSE;
  if (rgb && self->pixfmt == CFHD_PIXEL_FORMAT_YUY2) {
    st->info.colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_BT709;
    st->info.colorimetry.range = GST_VIDEO_COLOR_RANGE_16_235;
  }
  if (st->info.fps_n > 0) {
    guint lat = self->fallback ? 0 : (guint) (2 * self->n_active);
    GstClockTime t = gst_util_uint64_scale ((guint64) lat * GST_SECOND, st->info.fps_d, st->info.fps_n);
    gst_video_decoder_set_latency (dec, t, t);
  }
  gst_video_codec_state_unref (st);
  GST_INFO_OBJECT (self, "CineForm %dx%d to %s with %d decoders", w, h,
      self->pixfmt == CFHD_PIXEL_FORMAT_BGRA ? "BGRA" : "YUY2", self->n_active);
  return gst_video_decoder_negotiate (dec);
}

/* Maps frame's output buffer into vf. */
static GstFlowReturn
map_output (GstVideoDecoder * dec, GstVideoCodecFrame * frame, GstVideoFrame * vf)
{
  GstFlowReturn r = gst_video_decoder_allocate_output_frame (dec, frame);
  if (r != GST_FLOW_OK)
    return r;
  GstVideoCodecState *st = gst_video_decoder_get_output_state (dec);
  gboolean ok = gst_video_frame_map (vf, &st->info, frame->output_buffer, GST_MAP_WRITE);
  gst_video_codec_state_unref (st);
  return ok ? GST_FLOW_OK : GST_FLOW_ERROR;
}

static GstFlowReturn
c_handle_frame (GstVideoDecoder * dec, GstVideoCodecFrame * frame)
{
  CutepiCfhdDec *self = (CutepiCfhdDec *) dec;
  Job *j = g_new0 (Job, 1);
  GstFlowReturn ret = GST_FLOW_OK, r;
  if (!gst_buffer_map (frame->input_buffer, &j->in, GST_MAP_READ)) {
    g_free (j);
    return gst_video_decoder_drop_frame (dec, frame);
  }
  const guint32 coded = coded_size (j->in.data, j->in.size);
  if (self->prepared && coded && coded != self->coded && (ret = forget (self)) != GST_FLOW_OK)
    goto fail;
  if (!self->prepared) {
    uint8_t *p = padded (&j->in);
    self->prepared = p && prepare (self, p, j->in.size);
    free (p);
    if (!self->prepared) {
      GST_ELEMENT_ERROR (self, STREAM, DECODE, ("not a CineForm sample this decoder can prepare for"), (NULL));
      ret = GST_FLOW_NOT_NEGOTIATED;
      goto fail;
    }
  }
  /* Drain already-completed oldest jobs first, then enforce max in-flight (2 per worker). */
  for (;;) {
    g_mutex_lock (&self->lock);
    Job *head = g_queue_peek_head (&self->pending);
    guint limit = self->fallback ? 1 : (guint) (2 * self->n_active);
    gboolean drain = (head && head->done) || self->pending.length >= limit;
    g_mutex_unlock (&self->lock);
    if (!drain)
      break;
    ret = finish_oldest (self);
    if (ret != GST_FLOW_OK && ret != GST_FLOW_FLUSHING)
      goto fail;
  }
  if ((r = map_output (dec, frame, &j->vf)) != GST_FLOW_OK) {
    ret = r;
    goto fail;
  }
  if (self->fallback) {
    gboolean ok = fb_decode (self, j->in.data, j->in.size, &j->vf);
    gst_video_frame_unmap (&j->vf);
    gst_buffer_unmap (frame->input_buffer, &j->in);
    g_free (j);
    return ok ? gst_video_decoder_finish_frame (dec, frame) : gst_video_decoder_drop_frame (dec, frame);
  }
  j->frame = frame;
  g_mutex_lock (&self->lock);
  g_queue_push_tail (&self->pending, j);
  g_queue_push_tail (&self->todo, j);
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
  return ret == GST_FLOW_FLUSHING ? GST_FLOW_OK : ret;

fail:
  gst_buffer_unmap (frame->input_buffer, &j->in);
  g_free (j);
  gst_video_decoder_release_frame (dec, frame);
  return ret;
}

static GstFlowReturn
c_finish (GstVideoDecoder * dec)
{
  return finish_all ((CutepiCfhdDec *) dec);
}

static gboolean
c_flush (GstVideoDecoder * dec)
{
  CutepiCfhdDec *self = (CutepiCfhdDec *) dec;
  /* Let the decoders finish what they hold, then throw the frames away. */
  g_mutex_lock (&self->lock);
  for (GList * l = self->pending.head; l; l = l->next)
    while (!((Job *) l->data)->done)
      g_cond_wait (&self->cond, &self->lock);
  Job *j;
  while ((j = g_queue_pop_head (&self->pending))) {
    gst_video_frame_unmap (&j->vf);
    gst_buffer_unmap (j->frame->input_buffer, &j->in);
    gst_video_decoder_release_frame (dec, j->frame);
    g_free (j);
  }
  self->fallback = FALSE;
  self->sdk = FALSE;
  self->prepared = FALSE;
  self->decoded = 0;
  g_mutex_unlock (&self->lock);
  fb_stop (self);
  return TRUE;
}

static gboolean
c_decide_allocation (GstVideoDecoder * dec, GstQuery * query)
{
  cutepi_align_query (query);
  cutepi_pool_query (query, 2 * (guint) ((CutepiCfhdDec *) dec)->n_active + 4);
  return GST_VIDEO_DECODER_CLASS (cutepi_cfhd_dec_parent_class)->decide_allocation (dec, query);
}

static void
c_set_property (GObject * o, guint id, const GValue * v, GParamSpec * ps)
{
  if (id == PROP_N_WORKERS)
    ((CutepiCfhdDec *) o)->n_workers = g_value_get_int (v);
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
c_get_property (GObject * o, guint id, GValue * v, GParamSpec * ps)
{
  if (id == PROP_N_WORKERS)
    g_value_set_int (v, ((CutepiCfhdDec *) o)->n_workers);
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
c_finalize (GObject * o)
{
  CutepiCfhdDec *self = (CutepiCfhdDec *) o;
  g_mutex_clear (&self->lock);
  g_cond_clear (&self->cond);
  G_OBJECT_CLASS (cutepi_cfhd_dec_parent_class)->finalize (o);
}

static void
cutepi_cfhd_dec_class_init (CutepiCfhdDecClass * k)
{
  GObjectClass *ok = G_OBJECT_CLASS (k);
  GstElementClass *ek = GST_ELEMENT_CLASS (k);
  GstVideoDecoderClass *dk = GST_VIDEO_DECODER_CLASS (k);
  ok->set_property = c_set_property;
  ok->get_property = c_get_property;
  ok->finalize = c_finalize;
  g_object_class_install_property (ok, PROP_N_WORKERS, g_param_spec_int ("n-workers", "Decoders",
          "single-threaded decoders working on frames (0 = one per core)", 0, MAX_WORKERS, 0,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  gst_element_class_add_static_pad_template (ek, &sink_tmpl);
  gst_element_class_add_static_pad_template (ek, &src_tmpl);
  gst_element_class_set_static_metadata (ek, "CineForm decoder (CineForm SDK)", "Codec/Decoder/Video",
      "Decodes CineForm with the GoPro CineForm SDK, frame-parallel", "CuTePi");
  dk->start = c_start;
  dk->stop = c_stop;
  dk->set_format = c_set_format;
  dk->handle_frame = c_handle_frame;
  dk->finish = c_finish;
  dk->drain = c_finish;
  dk->flush = c_flush;
  dk->decide_allocation = c_decide_allocation;
  GST_DEBUG_CATEGORY_INIT (cfhd_debug, "cutepicfhddec", 0, "CineForm SDK decoder");
}

static void
cutepi_cfhd_dec_init (CutepiCfhdDec * self)
{
  self->n_workers = 0;
  g_mutex_init (&self->lock);
  g_cond_init (&self->cond);
  g_queue_init (&self->todo);
  g_queue_init (&self->pending);
  gst_video_decoder_set_packetized (GST_VIDEO_DECODER (self), TRUE);
}

/* Loads one copy of the library in a new link namespace into l. */
static int
load_copy (const char *path, CfhdLib * l)
{
  void *h = dlmopen (LM_ID_NEWLM, path, RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    GST_WARNING ("CineForm library %s: %s", path, dlerror ());
    return 0;
  }
#define SYM(field, name) if (!(*(void **) &l->field = dlsym (h, name))) return 0
  SYM (open, "CFHD_OpenDecoder");
  SYM (prepare, "CFHD_PrepareToDecode");
  SYM (decode, "CFHD_DecodeSample");
  SYM (close, "CFHD_CloseDecoder");
  SYM (md_open, "CFHD_OpenMetadata");
  SYM (md_init, "CFHD_InitSampleMetadata");
  SYM (md_set, "CFHD_SetActiveMetadata");
  SYM (md_close, "CFHD_CloseMetadata");
#undef SYM
  return 1;
}

/* Registers cutepicfhddec when the CineForm library loads from path; 0 otherwise. */
int
cutepi_cfhd_register (GstPlugin * plugin, const char *path, int rank)
{
  if (!nlibs) {
    cf_init ();
    GST_DEBUG_CATEGORY_INIT (cfhd_debug, "cutepicfhddec", 0, "CineForm SDK decoder");
    while (nlibs < MAX_COPIES && load_copy (path, &libs[nlibs]))
      nlibs++;
  }
  if (!nlibs)
    return 0;
  return gst_element_register (plugin, "cutepicfhddec", rank, cutepi_cfhd_dec_get_type ());
}

#ifdef CFHD_PLUGIN
#define PACKAGE "cutepicfhd"
static gboolean
plugin_init (GstPlugin * p)
{
  const char *path = g_getenv ("CUTEPI_CFHD_LIB");
  return cutepi_cfhd_register (p, path ? path : "/usr/local/lib/cutepi/libcutepi-cfhd.so", GST_RANK_PRIMARY + 1);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepicfhd, "CineForm decoding with the CineForm SDK",
    plugin_init, "1.0", "LGPL", "raspberry-pi-video-codec-performance", "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif

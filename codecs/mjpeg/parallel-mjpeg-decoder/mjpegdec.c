/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepimjpegdec: Motion JPEG decoded on several cores (DESIGN §12.16).
 *
 * Every MJPEG frame is a complete JPEG, so this element hands frames via a
 * work-stealing queue to N workers (default: one per CPU core) and finishes
 * them in decode order. For standard 4:2:0, 4:2:2 (`Y42B`), 4:4:4 (`Y444`),
 * and grayscale JPEGs, workers decode directly with libturbojpeg (dlopen'd at
 * run time) into pooled buffers with GstVideoMeta, bypassing internal
 * GStreamer pipeline overhead; if downstream requires I420 on 4:2:2/4:4:4 or
 * for missing-DHT/exotic frames (or when libturbojpeg is absent), workers
 * go to a jpegdec inside the worker and match jpegdec identically.
 * Stills (framerate 0/1) are not taken: they keep jpegdec. */
#include <dlfcn.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include "../../../common/aligned_pool.h"
#include <string.h>

GST_DEBUG_CATEGORY_STATIC (mjpegdec_debug);
#define GST_CAT_DEFAULT mjpegdec_debug

#define MAX_WORKERS 32

/* libturbojpeg runtime ABI (zero -dev header dependency) */
enum {
  TJ_SAMP_444 = 0,
  TJ_SAMP_422 = 1,
  TJ_SAMP_420 = 2,
  TJ_SAMP_GRAY = 3,
};
enum {
  TJ_CS_RGB = 0,
  TJ_CS_YCbCr = 1,
  TJ_CS_GRAY = 2,
};
#define TJ_FLAG_FASTDCT 2048
#define TJ_FLAG_ACCURATEDCT 4096

static struct {
  gsize once;
  int loaded;
  void *(*init_dec) (void);
  int (*destroy) (void *);
  int (*header3) (void *, const unsigned char *, unsigned long, int *, int *, int *, int *);
  int (*to_yuv_planes) (void *, const unsigned char *, unsigned long, unsigned char **, int, int *, int, int);
  int (*err_code) (void *);
} TJ;

static void
tj_init_once (void)
{
  if (g_once_init_enter (&TJ.once)) {
    void *h = dlopen ("libturbojpeg.so.0", RTLD_NOW | RTLD_LOCAL);
    int ok = 0;
    if (h) {
      *(void **) &TJ.init_dec = dlsym (h, "tjInitDecompress");
      *(void **) &TJ.destroy = dlsym (h, "tjDestroy");
      *(void **) &TJ.header3 = dlsym (h, "tjDecompressHeader3");
      *(void **) &TJ.to_yuv_planes = dlsym (h, "tjDecompressToYUVPlanes");
      *(void **) &TJ.err_code = dlsym (h, "tjGetErrorCode");
      ok = TJ.init_dec && TJ.destroy && TJ.header3 && TJ.to_yuv_planes;
    }
    TJ.loaded = ok;
    g_once_init_leave (&TJ.once, 1);
  }
}

#define MAX_PIXELS (32u << 20)  /* the size comes from the file: refuse more than 32 megapixels */

typedef struct _CutepiMjpegDec CutepiMjpegDec;

typedef struct {
  GstVideoCodecFrame *frame;
  GstBuffer *in;      /* the JPEG */
  GstCaps *in_caps;   /* caps active when this frame arrived */
  GstSample *out;     /* fallback jpegdec's picture */
  GstBuffer *out_buf; /* direct libturbojpeg picture */
  GstVideoFormat out_fmt;
  gint out_w, out_h;
  gboolean too_big;   /* over MAX_PIXELS: not for jpegdec either */
  gboolean done;
} Job;

typedef struct {
  CutepiMjpegDec *self;
  GThread *thread;
  void *tj;                  /* tjhandle */
  GstElement *jpegdec;       /* the fallback, made when first needed, between two pads of ours */
  GstPad *src, *sink;
  GstCaps *caps;
  GstSample *picture;
  gboolean quit;
} Worker;

struct _CutepiMjpegDec {
  GstVideoDecoder parent;
  gint n_workers;     /* 0 = auto (one per CPU) */
  gint n_active;
  gint max_in_flight; /* 0 = 2 * n_active */
  guint latency;      /* frames of delay reported so far */
  gboolean accurate_idct;
  gboolean peer_accepts_y42b, peer_accepts_y444;
  GstVideoInterlaceMode in_interlace;
  Worker workers[MAX_WORKERS];
  GQueue pending;     /* Jobs in decode order */
  GQueue todo;        /* jobs not yet claimed by a worker */
  GMutex lock;
  GCond cond;
  GstVideoCodecState *input_state;
  GstCaps *out_caps;  /* last negotiated output caps for fallback samples */
  GstVideoFormat tj_fmt;
  gint tj_w, tj_h;
  /* Reusable output buffer pool for direct libturbojpeg frames */
  GMutex pool_lock;
  GstBufferPool *pool;
  GstVideoFormat pool_fmt;
  gint pool_w, pool_h;
  gint pool_str[GST_VIDEO_MAX_PLANES];
  gsize pool_off[GST_VIDEO_MAX_PLANES];
  guint pool_np;
};

typedef struct { GstVideoDecoderClass parent; } CutepiMjpegDecClass;
GType cutepi_mjpeg_dec_get_type (void);
G_DEFINE_TYPE (CutepiMjpegDec, cutepi_mjpeg_dec, GST_TYPE_VIDEO_DECODER);

enum { PROP_0, PROP_N_WORKERS, PROP_MAX_IN_FLIGHT, PROP_ACCURATE_IDCT };

/* Moving pictures only: a still (framerate 0/1) stays with jpegdec. */
static GstStaticPadTemplate sink_tmpl = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("image/jpeg, parsed=(boolean)true, framerate=(fraction)[1/10000, 10000/1]"));
static GstStaticPadTemplate src_tmpl = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw, format=(string){ I420, Y42B, Y444, GRAY8, RGB, BGR, xRGB, xBGR, RGBx, BGRx }"));

static gint
resolve_n_workers (CutepiMjpegDec * self)
{
  if (self->n_workers > 0)
    return CLAMP (self->n_workers, 1, MAX_WORKERS);
  return CLAMP ((gint) g_get_num_processors (), 1, MAX_WORKERS);
}

static void
drop_pool (CutepiMjpegDec * self)
{
  g_mutex_lock (&self->pool_lock);
  if (self->pool) {
    gst_buffer_pool_set_active (self->pool, FALSE);
    gst_clear_object (&self->pool);
  }
  self->pool_fmt = GST_VIDEO_FORMAT_UNKNOWN;
  self->pool_w = self->pool_h = 0;
  g_mutex_unlock (&self->pool_lock);
}

static GstBuffer *
acquire_tj_buffer (CutepiMjpegDec * self, GstVideoFormat fmt, gint w, gint h,
    gsize off[GST_VIDEO_MAX_PLANES], gint str[GST_VIDEO_MAX_PLANES], guint * np_out)
{
  GstBufferPool *pool = NULL;
  gsize local_off[GST_VIDEO_MAX_PLANES] = { 0 };
  gint local_str[GST_VIDEO_MAX_PLANES] = { 0 };
  guint np = 0;

  g_mutex_lock (&self->pool_lock);
  if (!self->pool || self->pool_fmt != fmt || self->pool_w != w || self->pool_h != h) {
    gst_clear_object (&self->pool);     /* not shut down: another worker may be about to take a buffer from it */
    GstVideoInfo vi;
    gst_video_info_set_format (&vi, fmt, (guint) w, (guint) h);
    np = GST_VIDEO_INFO_N_PLANES (&vi);
    for (guint i = 0; i < np; i++) {
      local_str[i] = GST_VIDEO_INFO_PLANE_STRIDE (&vi, i);
      local_off[i] = GST_VIDEO_INFO_PLANE_OFFSET (&vi, i);
    }
    gsize total = GST_VIDEO_INFO_SIZE (&vi);
    GstBufferPool *p = gst_buffer_pool_new ();
    GstCaps *caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING,
        gst_video_format_to_string (fmt), "width", G_TYPE_INT, w, "height", G_TYPE_INT, h, NULL);
    GstStructure *cfg = gst_buffer_pool_get_config (p);
    guint min_bufs = (guint) (2 * self->n_active + 4);
    gst_buffer_pool_config_set_params (cfg, caps, (guint) total, min_bufs, 0);
    cutepi_align_config (cfg);
    gst_buffer_pool_set_config (p, cfg);
    gst_caps_unref (caps);
    if (gst_buffer_pool_set_active (p, TRUE)) {
      self->pool = p;
      self->pool_fmt = fmt;
      self->pool_w = w;
      self->pool_h = h;
      self->pool_np = np;
      memcpy (self->pool_off, local_off, sizeof local_off);
      memcpy (self->pool_str, local_str, sizeof local_str);
    } else {
      gst_object_unref (p);
    }
  }
  if (self->pool) {
    pool = gst_object_ref (self->pool);
    np = self->pool_np;
    memcpy (local_off, self->pool_off, sizeof local_off);
    memcpy (local_str, self->pool_str, sizeof local_str);
  }
  g_mutex_unlock (&self->pool_lock);

  if (!pool)
    return NULL;
  GstBuffer *buf = NULL;
  GstFlowReturn fr = gst_buffer_pool_acquire_buffer (pool, &buf, NULL);
  gst_object_unref (pool);
  if (fr != GST_FLOW_OK || !buf)
    return NULL;
  memcpy (off, local_off, sizeof local_off);
  memcpy (str, local_str, sizeof local_str);
  *np_out = np;
  return buf;
}

/* Parse JPEG SOF marker dimensions directly so the 32 MP limit holds even without libturbojpeg or with odd subsampling. */
static gboolean
jpeg_sof_size (const guint8 * d, gsize n, int *w, int *h)
{
  if (n < 4 || d[0] != 0xFF || d[1] != 0xD8)
    return FALSE;
  gsize i = 2;
  while (i + 4 <= n) {
    while (i < n && d[i] != 0xFF) i++;
    while (i < n && d[i] == 0xFF) i++;
    if (i >= n) return FALSE;
    guint8 m = d[i++];
    if (m == 0xD9 || m == 0xDA) return FALSE;
    if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) continue;
    if (i + 2 > n) return FALSE;
    guint16 seg = GST_READ_UINT16_BE (d + i);
    if (seg < 2 || i + seg > n) return FALSE;
    if ((m >= 0xC0 && m <= 0xCF) && m != 0xC4 && m != 0xC8 && m != 0xCC) {
      if (seg < 7) return FALSE;
      *h = GST_READ_UINT16_BE (d + i + 3);
      *w = GST_READ_UINT16_BE (d + i + 5);
      return *w > 0 && *h > 0;
    }
    i += seg;
  }
  return FALSE;
}

static gboolean
try_decode_turbojpeg (Worker * w, Job * j)
{
  GstMapInfo mi;
  if (!gst_buffer_map (j->in, &mi, GST_MAP_READ))
    return FALSE;
  int sof_w = 0, sof_h = 0;
  if (jpeg_sof_size (mi.data, mi.size, &sof_w, &sof_h) && (guint64) sof_w * sof_h > MAX_PIXELS) {
    j->too_big = TRUE;
    gst_buffer_unmap (j->in, &mi);
    return FALSE;
  }
  if (!TJ.loaded) {
    gst_buffer_unmap (j->in, &mi);
    return FALSE;
  }
  if (!w->tj) {
    w->tj = TJ.init_dec ();
    if (!w->tj) {
      gst_buffer_unmap (j->in, &mi);
      return FALSE;
    }
  }
  int width = 0, height = 0, subsamp = -1, cs = -1;
  gboolean ok = TJ.header3 (w->tj, mi.data, (unsigned long) mi.size, &width, &height, &subsamp, &cs) == 0 &&
      width > 0 && height > 0;
  if (width > 0 && height > 0 && (guint64) width * height > MAX_PIXELS)
    j->too_big = TRUE;
  /* two fields in one buffer (Avid, AVI1): jpegdec weaves them */
  gint caps_h = 0;
  if (j->too_big || (j->in_caps && gst_structure_get_int (gst_caps_get_structure (j->in_caps, 0), "height", &caps_h) &&
          caps_h > height + height / 2))
    ok = FALSE;
  GstVideoFormat fmt = GST_VIDEO_FORMAT_UNKNOWN;
  if (ok) {
    if (cs == TJ_CS_YCbCr && subsamp == TJ_SAMP_420)
      fmt = GST_VIDEO_FORMAT_I420;
    else if (cs == TJ_CS_YCbCr && subsamp == TJ_SAMP_422 && g_atomic_int_get (&w->self->peer_accepts_y42b))
      fmt = GST_VIDEO_FORMAT_Y42B;
    else if (cs == TJ_CS_YCbCr && subsamp == TJ_SAMP_444 && g_atomic_int_get (&w->self->peer_accepts_y444))
      fmt = GST_VIDEO_FORMAT_Y444;
    else if (cs == TJ_CS_GRAY && subsamp == TJ_SAMP_GRAY)
      fmt = GST_VIDEO_FORMAT_GRAY8;
    else
      ok = FALSE;
  }
  if (!ok) {
    gst_buffer_unmap (j->in, &mi);
    return FALSE;
  }
  gsize off[GST_VIDEO_MAX_PLANES] = { 0 };
  gint str[GST_VIDEO_MAX_PLANES] = { 0 };
  guint np = 0;
  GstBuffer *out_buf = acquire_tj_buffer (w->self, fmt, width, height, off, str, &np);
  if (!out_buf) {
    gst_buffer_unmap (j->in, &mi);
    return FALSE;
  }
  GstMapInfo mo;
  if (!gst_buffer_map (out_buf, &mo, GST_MAP_WRITE)) {
    gst_buffer_unref (out_buf);
    gst_buffer_unmap (j->in, &mi);
    return FALSE;
  }
  unsigned char *planes[3] = {
    mo.data + off[0],
    np > 1 ? mo.data + off[1] : NULL,
    np > 2 ? mo.data + off[2] : NULL,
  };
  int strides[3] = { str[0], np > 1 ? str[1] : 0, np > 2 ? str[2] : 0 };
  int flags = g_atomic_int_get (&w->self->accurate_idct) ? TJ_FLAG_ACCURATEDCT : TJ_FLAG_FASTDCT;
  int r = TJ.to_yuv_planes (w->tj, mi.data, (unsigned long) mi.size, planes, width, strides, height, flags);
  gst_buffer_unmap (out_buf, &mo);
  gst_buffer_unmap (j->in, &mi);
  /* TJERR_WARNING == 0: picture was decoded despite minor trailing junk; keep it instead of decoding twice. */
  if (r != 0 && !(TJ.err_code && TJ.err_code (w->tj) == 0)) {
    gst_buffer_unref (out_buf);
    return FALSE;
  }
  if (!gst_buffer_get_video_meta (out_buf)) {
    GstVideoMeta *vm = gst_buffer_add_video_meta_full (out_buf, GST_VIDEO_FRAME_FLAG_NONE, fmt,
        (guint) width, (guint) height, np, off, str);
    GST_META_FLAG_SET (vm, GST_META_FLAG_POOLED);
  }
  j->out_buf = out_buf;
  j->out_fmt = fmt;
  j->out_w = width;
  j->out_h = height;
  return TRUE;
}

/* jpegdec's picture for the JPEG being pushed into it. */
static GstFlowReturn
fallback_chain (GstPad * pad, GstObject * parent, GstBuffer * buf)
{
  Worker *w = gst_pad_get_element_private (pad);
  GstCaps *caps = gst_pad_get_current_caps (pad);
  g_clear_pointer (&w->picture, gst_sample_unref);
  w->picture = gst_sample_new (buf, caps, NULL, NULL);
  gst_clear_caps (&caps);
  gst_buffer_unref (buf);
  return GST_FLOW_OK;
}

/* Decodes one JPEG with a jpegdec of the worker's own, called directly: it is done when the push returns, picture or
 * not, so a damaged JPEG costs no waiting. */
static GstSample *
fallback_decode (Worker * w, GstBuffer * jpeg, GstCaps * caps)
{
  if (!w->jpegdec) {
    if (!(w->jpegdec = gst_element_factory_make ("jpegdec", NULL))) {
      GST_ERROR_OBJECT (w->self, "no jpegdec");
      return NULL;
    }
    g_object_set (w->jpegdec, "idct-method", g_atomic_int_get (&w->self->accurate_idct) ? 0 : 1, NULL);
    gst_object_ref_sink (w->jpegdec);
    w->src = gst_object_ref_sink (gst_pad_new ("s", GST_PAD_SRC));
    w->sink = gst_object_ref_sink (gst_pad_new ("k", GST_PAD_SINK));
    gst_pad_set_element_private (w->sink, w);
    gst_pad_set_chain_function (w->sink, fallback_chain);
    GstPad *in = gst_element_get_static_pad (w->jpegdec, "sink"), *out = gst_element_get_static_pad (w->jpegdec, "src");
    gst_pad_link (w->src, in);
    gst_pad_link (out, w->sink);
    gst_object_unref (in);
    gst_object_unref (out);
    gst_pad_set_active (w->sink, TRUE);
    gst_pad_set_active (w->src, TRUE);
    gst_element_set_state (w->jpegdec, GST_STATE_PLAYING);
    gst_pad_push_event (w->src, gst_event_new_stream_start ("cutepimjpegdec"));
  }
  if (caps && (!w->caps || !gst_caps_is_equal (w->caps, caps))) {
    GstSegment seg;
    gst_segment_init (&seg, GST_FORMAT_TIME);
    gst_pad_push_event (w->src, gst_event_new_caps (caps));
    gst_pad_push_event (w->src, gst_event_new_segment (&seg));
    gst_caps_replace (&w->caps, caps);
  }
  gst_pad_push (w->src, gst_buffer_ref (jpeg));
  return g_steal_pointer (&w->picture);
}

static void
worker_close_resources (Worker * w)
{
  if (w->jpegdec) {
    gst_element_set_state (w->jpegdec, GST_STATE_NULL);
    gst_pad_set_active (w->src, FALSE);
    gst_pad_set_active (w->sink, FALSE);
    gst_clear_object (&w->src);
    gst_clear_object (&w->sink);
    gst_clear_object (&w->jpegdec);
    gst_clear_caps (&w->caps);
    g_clear_pointer (&w->picture, gst_sample_unref);
  }
  if (w->tj && TJ.destroy) {
    TJ.destroy (w->tj);
    w->tj = NULL;
  }
}

static gpointer
worker_main (gpointer data)
{
  Worker *w = data;
  CutepiMjpegDec *self = w->self;
  g_mutex_lock (&self->lock);
  for (;;) {
    while (!w->quit && !self->todo.length)
      g_cond_wait (&self->cond, &self->lock);
    if (w->quit)
      break;
    Job *j = g_queue_pop_head (&self->todo);
    g_mutex_unlock (&self->lock);

    GstSample *out = NULL;
    if (!try_decode_turbojpeg (w, j) && !j->too_big)
      out = fallback_decode (w, j->in, j->in_caps);

    g_mutex_lock (&self->lock);
    j->out = out;
    j->done = TRUE;
    g_cond_broadcast (&self->cond);
  }
  g_mutex_unlock (&self->lock);
  worker_close_resources (w);
  return NULL;
}

static gboolean
m_start (GstVideoDecoder * dec)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) dec;
  tj_init_once ();
  self->n_active = resolve_n_workers (self);
  self->tj_fmt = GST_VIDEO_FORMAT_UNKNOWN;
  self->tj_w = self->tj_h = 0;
  for (int i = 0; i < self->n_active; i++) {
    Worker *w = &self->workers[i];
    w->self = self;
    w->quit = FALSE;
    w->thread = g_thread_new ("mjpeg-decode", worker_main, w);
  }
  return TRUE;
}

static void
job_free (Job * j)
{
  if (j->in) gst_buffer_unref (j->in);
  if (j->in_caps) gst_caps_unref (j->in_caps);
  if (j->out) gst_sample_unref (j->out);
  if (j->out_buf) gst_buffer_unref (j->out_buf);
  g_free (j);
}

/* Wait for every handed-out job (no frames are finished). */
static void
wait_all (CutepiMjpegDec * self)
{
  g_mutex_lock (&self->lock);
  for (GList * l = self->pending.head; l; l = l->next)
    while (!((Job *) l->data)->done)
      g_cond_wait (&self->cond, &self->lock);
  g_mutex_unlock (&self->lock);
}

static gboolean
m_stop (GstVideoDecoder * dec)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) dec;
  wait_all (self);
  Job *j;
  while ((j = g_queue_pop_head (&self->pending))) {
    gst_video_decoder_release_frame (dec, j->frame);
    job_free (j);
  }
  g_mutex_lock (&self->lock);
  /* every slot, not n-workers: the property may have changed since start */
  for (int i = 0; i < MAX_WORKERS; i++) self->workers[i].quit = TRUE;
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
  for (int i = 0; i < MAX_WORKERS; i++) {
    Worker *w = &self->workers[i];
    if (w->thread) { g_thread_join (w->thread); w->thread = NULL; }
    worker_close_resources (w);
  }
  self->n_active = 0;
  drop_pool (self);
  if (self->input_state) { gst_video_codec_state_unref (self->input_state); self->input_state = NULL; }
  gst_clear_caps (&self->out_caps);
  return TRUE;
}

static GstFlowReturn finish_all (CutepiMjpegDec * self);

static gboolean
m_set_format (GstVideoDecoder * dec, GstVideoCodecState * state)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) dec;
  finish_all (self);            /* the old stream's pictures, under its caps */
  if ((guint64) state->info.width * state->info.height > MAX_PIXELS)    /* jpegparse has it from the picture */
    return FALSE;
  if (self->input_state) gst_video_codec_state_unref (self->input_state);
  self->input_state = gst_video_codec_state_ref (state);
  self->latency = 0;
  self->tj_fmt = GST_VIDEO_FORMAT_UNKNOWN;
  gst_clear_caps (&self->out_caps);
  GstVideoInterlaceMode im = GST_VIDEO_INTERLACE_MODE_PROGRESSIVE;
  if (state->caps && gst_caps_get_size (state->caps) > 0) {
    const gchar *is = gst_structure_get_string (gst_caps_get_structure (state->caps, 0), "interlace-mode");
    if (is) {
      GstVideoInterlaceMode parsed = gst_video_interlace_mode_from_string (is);
      if (parsed != GST_VIDEO_INTERLACE_MODE_PROGRESSIVE || !strcmp (is, "progressive"))
        im = parsed;
    }
  }
  self->in_interlace = im;
  gboolean y42b = FALSE, y444 = FALSE;
  GstCaps *peer = gst_pad_peer_query_caps (GST_VIDEO_DECODER_SRC_PAD (dec), NULL);
  if (peer) {
    GstCaps *c422 = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "Y42B", NULL);
    GstCaps *c444 = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "Y444", NULL);
    y42b = gst_caps_can_intersect (peer, c422);
    y444 = gst_caps_can_intersect (peer, c444);
    gst_caps_unref (c422);
    gst_caps_unref (c444);
    gst_caps_unref (peer);
  }
  g_atomic_int_set (&self->peer_accepts_y42b, y42b);
  g_atomic_int_set (&self->peer_accepts_y444, y444);
  return TRUE;
}

/* Wait for the oldest job and hand its picture downstream (or drop the frame). */
static GstFlowReturn
finish_oldest (CutepiMjpegDec * self)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  g_mutex_lock (&self->lock);
  Job *j = g_queue_pop_head (&self->pending);
  if (!j) { g_mutex_unlock (&self->lock); return GST_FLOW_OK; }
  while (!j->done)
    g_cond_wait (&self->cond, &self->lock);
  g_mutex_unlock (&self->lock);
  GstVideoCodecFrame *f = j->frame;
  if (j->out_buf) {
    if (self->tj_fmt != j->out_fmt || self->tj_w != j->out_w || self->tj_h != j->out_h) {
      GstVideoCodecState *st = gst_video_decoder_set_output_state (dec, j->out_fmt,
          j->out_w, j->out_h, self->input_state);
      gst_video_colorimetry_from_string (&st->info.colorimetry, "1:4:0:0");
      st->info.chroma_site = GST_VIDEO_CHROMA_SITE_JPEG;
      st->info.interlace_mode = self->in_interlace;
      gst_video_codec_state_unref (st);
      if (!gst_video_decoder_negotiate (dec)) {
        job_free (j);
        gst_video_decoder_release_frame (dec, f);
        return GST_FLOW_NOT_NEGOTIATED;
      }
      self->tj_fmt = j->out_fmt;
      self->tj_w = j->out_w;
      self->tj_h = j->out_h;
      gst_clear_caps (&self->out_caps);
    }
    f->output_buffer = j->out_buf;
    j->out_buf = NULL;
    job_free (j);
    return gst_video_decoder_finish_frame (dec, f);
  }
  if (!j->out) {
    job_free (j);
    GST_WARNING_OBJECT (self, "frame %u could not be decoded", f->system_frame_number);
    return gst_video_decoder_drop_frame (dec, f);
  }
  GstCaps *caps = gst_sample_get_caps (j->out);
  if (!self->out_caps || !gst_caps_is_equal (caps, self->out_caps)) {
    GstVideoInfo vi;
    if (!gst_video_info_from_caps (&vi, caps)) {
      job_free (j);
      return gst_video_decoder_drop_frame (dec, f);
    }
    /* A damaged 4:2:2/4:4:4 frame falls back to jpegdec (I420): drop it instead of flipping the stream's format. */
    if (self->tj_fmt != GST_VIDEO_FORMAT_UNKNOWN && GST_VIDEO_INFO_FORMAT (&vi) != self->tj_fmt) {
      job_free (j);
      return gst_video_decoder_drop_frame (dec, f);
    }
    GstVideoCodecState *st = gst_video_decoder_set_output_state (dec, GST_VIDEO_INFO_FORMAT (&vi),
        vi.width, vi.height, self->input_state);
    /* jpegdec's colorimetry (full-range JPEG) and interlacing carry over. */
    st->info.colorimetry = vi.colorimetry;
    st->info.chroma_site = vi.chroma_site;
    st->info.interlace_mode = vi.interlace_mode;
    gst_video_codec_state_unref (st);
    if (!gst_video_decoder_negotiate (dec)) {
      job_free (j);
      gst_video_decoder_release_frame (dec, f);
      return GST_FLOW_NOT_NEGOTIATED;
    }
    gst_caps_replace (&self->out_caps, caps);
    self->tj_fmt = GST_VIDEO_FORMAT_UNKNOWN;
  }
  /* jpegdec's buffer itself (with its video meta for padded strides). */
  f->output_buffer = gst_buffer_ref (gst_sample_get_buffer (j->out));
  job_free (j);
  return gst_video_decoder_finish_frame (dec, f);
}

static GstFlowReturn
finish_all (CutepiMjpegDec * self)
{
  GstFlowReturn ret = GST_FLOW_OK;
  while (self->pending.length) {
    GstFlowReturn r = finish_oldest (self);
    if (r != GST_FLOW_OK && ret == GST_FLOW_OK) ret = r;
  }
  return ret;
}

static GstFlowReturn
m_handle_frame (GstVideoDecoder * dec, GstVideoCodecFrame * frame)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) dec;
  GstFlowReturn ret = GST_FLOW_OK;
  guint limit = self->max_in_flight > 0 ? (guint) self->max_in_flight : 2 * (guint) self->n_active;
  for (;;) {
    g_mutex_lock (&self->lock);
    gboolean busy = self->pending.length >= limit;
    g_mutex_unlock (&self->lock);
    if (!busy) break;
    ret = finish_oldest (self);
    if (ret != GST_FLOW_OK) {
      gst_video_decoder_release_frame (dec, frame);
      return ret;
    }
  }
  Job *j = g_new0 (Job, 1);
  j->frame = frame;
  j->in = gst_buffer_ref (frame->input_buffer);
  j->in_caps = self->input_state && self->input_state->caps ? gst_caps_ref (self->input_state->caps) : NULL;
  g_mutex_lock (&self->lock);
  g_queue_push_tail (&self->pending, j);
  g_queue_push_tail (&self->todo, j);
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
  /* A live camera never fills the queue: send every picture that is ready, and report how far behind that leaves us. */
  for (;;) {
    g_mutex_lock (&self->lock);
    Job *oldest = g_queue_peek_head (&self->pending);
    gboolean ready = oldest && oldest->done;
    g_mutex_unlock (&self->lock);
    if (!ready) break;
    ret = finish_oldest (self);
    if (ret != GST_FLOW_OK) return ret;
  }
  const GstVideoInfo *vi = self->input_state ? &self->input_state->info : NULL;
  if (self->pending.length > self->latency && vi && vi->fps_n > 0) {
    self->latency = self->pending.length;
    GstClockTime t = gst_util_uint64_scale (self->latency * GST_SECOND, vi->fps_d, vi->fps_n);
    gst_video_decoder_set_latency (dec, t, t);
  }
  return GST_FLOW_OK;
}

static GstFlowReturn
m_finish (GstVideoDecoder * dec)
{
  return finish_all ((CutepiMjpegDec *) dec);
}

static gboolean
m_flush (GstVideoDecoder * dec)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) dec;
  wait_all (self);
  Job *j;
  while ((j = g_queue_pop_head (&self->pending))) {
    gst_video_decoder_release_frame (dec, j->frame);
    job_free (j);
  }
  return TRUE;
}

static void
m_set_property (GObject * o, guint id, const GValue * v, GParamSpec * ps)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) o;
  if (id == PROP_N_WORKERS) self->n_workers = g_value_get_int (v);
  else if (id == PROP_MAX_IN_FLIGHT) self->max_in_flight = g_value_get_int (v);
  else if (id == PROP_ACCURATE_IDCT) g_atomic_int_set (&self->accurate_idct, g_value_get_boolean (v));
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
m_get_property (GObject * o, guint id, GValue * v, GParamSpec * ps)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) o;
  if (id == PROP_N_WORKERS) g_value_set_int (v, self->n_workers);
  else if (id == PROP_MAX_IN_FLIGHT) g_value_set_int (v, self->max_in_flight);
  else if (id == PROP_ACCURATE_IDCT) g_value_set_boolean (v, g_atomic_int_get (&self->accurate_idct));
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
m_finalize (GObject * o)
{
  CutepiMjpegDec *self = (CutepiMjpegDec *) o;
  drop_pool (self);
  g_mutex_clear (&self->pool_lock);
  g_mutex_clear (&self->lock);
  g_cond_clear (&self->cond);
  G_OBJECT_CLASS (cutepi_mjpeg_dec_parent_class)->finalize (o);
}

static void
cutepi_mjpeg_dec_class_init (CutepiMjpegDecClass * k)
{
  GObjectClass *ok = G_OBJECT_CLASS (k);
  GstElementClass *ek = GST_ELEMENT_CLASS (k);
  GstVideoDecoderClass *dk = GST_VIDEO_DECODER_CLASS (k);
  ok->set_property = m_set_property;
  ok->get_property = m_get_property;
  ok->finalize = m_finalize;
  g_object_class_install_property (ok, PROP_N_WORKERS, g_param_spec_int ("n-workers", "Workers",
          "parallel decode workers (0: auto, one per CPU)", 0, MAX_WORKERS, 0,
          G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (ok, PROP_MAX_IN_FLIGHT, g_param_spec_int ("max-in-flight", "Max in flight",
          "maximum queued frames (0: 2 * workers; set 1 for lowest latency)", 0, 128, 0,
          G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (ok, PROP_ACCURATE_IDCT, g_param_spec_boolean ("accurate-idct", "Accurate IDCT",
          "use accurate ISLOW IDCT instead of IFAST matching jpegdec (TRUE for higher accuracy)", FALSE,
          G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
  gst_element_class_add_static_pad_template (ek, &sink_tmpl);
  gst_element_class_add_static_pad_template (ek, &src_tmpl);
  gst_element_class_set_static_metadata (ek, "CuTePi Motion JPEG decoder", "Codec/Decoder/Video",
      "Motion JPEG on several cores: libturbojpeg / jpegdec in parallel, frames in order", "CuTePi");
  dk->start = m_start;
  dk->stop = m_stop;
  dk->set_format = m_set_format;
  dk->handle_frame = m_handle_frame;
  dk->finish = m_finish;
  dk->drain = m_finish;
  dk->flush = m_flush;
}

static void
cutepi_mjpeg_dec_init (CutepiMjpegDec * self)
{
  self->n_workers = 0;
  self->max_in_flight = 0;
  g_mutex_init (&self->lock);
  g_mutex_init (&self->pool_lock);
  g_cond_init (&self->cond);
  g_queue_init (&self->pending);
  g_queue_init (&self->todo);
  gst_video_decoder_set_packetized (GST_VIDEO_DECODER (self), TRUE);
}

int
cutepi_mjpegdec_register (GstPlugin * plugin, int rank)
{
  GST_DEBUG_CATEGORY_INIT (mjpegdec_debug, "cutepimjpegdec", 0, "CuTePi Motion JPEG decoder");
#ifndef STANDALONE_PLUGIN
  /* In-process registration: only with jpegdec there. (A standalone plugin
   * cannot ask: the plugin scanner runs this before the registry is complete,
   * and the workers report a missing jpegdec anyway.) */
  GstElementFactory *f = gst_element_factory_find ("jpegdec");
  if (!f) return 0;
  gst_object_unref (f);
#endif
  return gst_element_register (plugin, "cutepimjpegdec", rank, cutepi_mjpeg_dec_get_type ());
}

#ifdef STANDALONE_PLUGIN
/* Standalone GStreamer plugin build (see this folder's Makefile). */
#ifndef PACKAGE
#define PACKAGE "cutepimjpegdec"
#endif
static gboolean
plugin_init (GstPlugin * p)
{
  return cutepi_mjpegdec_register (p, GST_RANK_PRIMARY + 1);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepimjpegdec, "Motion JPEG decoded on several cores, frames in order", plugin_init, "1.0", "LGPL",
    "raspberry-pi-video-codec-performance", "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif

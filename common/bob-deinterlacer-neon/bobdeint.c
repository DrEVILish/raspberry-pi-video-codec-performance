/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepibob: interlaced video to one picture per field, on the CPU with NEON / AVX2 / SSE2
 * (DESIGN §12.16).
 *
 * Each input frame (two fields woven) gives two output pictures, in the field
 * order: the field's own rows as they are, the rows between the rounded mean of
 * the field's rows above and below (line-interpolated "bob", as
 * `deinterlace method=linear fields=all`). One pass over the input: every input
 * row is read once (into a small cached ring; the hardware decoder's frames
 * sit in uncached memory, where GStreamer's deinterlace read each frame twice)
 * and both pictures are written from it. Scales across up to 4 row-band workers
 * on multi-core CPUs while keeping persistent rings (zero per-frame heap churn). */
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/allocators/gstdmabuf.h>
#include "../aligned_pool.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#ifdef __aarch64__
#include <arm_neon.h>
#endif

GST_DEBUG_CATEGORY_STATIC (bob_debug);
#define GST_CAT_DEFAULT bob_debug

#define MAX_BOB_THREADS 4

typedef struct _CutepiBob CutepiBob;

typedef struct {
  CutepiBob *b;
  int tid;
  GThread *thread;
  guint8 *ring;
  gsize ring_cap;
} BobWorker;

typedef struct {
  const guint8 *src;
  guint8 *o0, *o1;
  int ss, s0, s1, n, h, f0;
} BobPlaneArgs;

struct _CutepiBob {
  GstElement parent;
  GstPad *sinkpad, *srcpad;
  gboolean tff, dmabuf;
  gboolean tff_set;
  GstVideoInfo in, out;
  GstBufferPool *pool;
  /* Persistent row-band worker pool */
  gint n_threads;
  BobWorker workers[MAX_BOB_THREADS];
  GMutex lock;
  GCond cond_work, cond_done;
  const BobPlaneArgs *cur_plane;
  guint job_gen;
  int active_jobs;
  gboolean quit;
};
typedef struct { GstElementClass parent; } CutepiBobClass;
GType cutepi_bob_get_type (void);
G_DEFINE_TYPE (CutepiBob, cutepi_bob, GST_TYPE_ELEMENT);

enum { PROP_0, PROP_TFF, PROP_DMABUF };

#define FORMATS "{ I420, YV12, Y42B, Y444, NV12, NV21, GRAY8, A420, A444, GBR, GBRA, AYUV, " \
  "RGBA, BGRA, ARGB, ABGR, RGBx, BGRx, xRGB, xBGR, RGB, BGR, YUY2, UYVY, YVYU }"
static GstStaticPadTemplate sink_t = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS (GST_VIDEO_CAPS_MAKE (FORMATS)));
static GstStaticPadTemplate src_t = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS (GST_VIDEO_CAPS_MAKE (FORMATS) ";"
        GST_VIDEO_CAPS_MAKE_WITH_FEATURES (GST_CAPS_FEATURE_MEMORY_DMABUF, "DMA_DRM")));
static GstStaticCaps dmabuf_in = GST_STATIC_CAPS (GST_VIDEO_CAPS_MAKE ("I420"));

/* ---- a pool of CMA dma-heap buffers --------------------------------------- */
typedef struct {
  GstBufferPool parent;
  GstAllocator *alloc;
  GstVideoInfo info;
  int heap;
} BobDmaPool;
typedef struct { GstBufferPoolClass parent; } BobDmaPoolClass;
GType bob_dma_pool_get_type (void);
G_DEFINE_TYPE (BobDmaPool, bob_dma_pool, GST_TYPE_BUFFER_POOL);

static GstFlowReturn
bob_dma_pool_alloc (GstBufferPool * bp, GstBuffer ** out, GstBufferPoolAcquireParams * params)
{
  BobDmaPool *p = (BobDmaPool *) bp;
  struct dma_heap_allocation_data a = {.len = GST_VIDEO_INFO_SIZE (&p->info),.fd_flags = O_RDWR | O_CLOEXEC };
  if (ioctl (p->heap, DMA_HEAP_IOCTL_ALLOC, &a) < 0) {
    GST_ERROR_OBJECT (p, "dma-heap allocation of %" G_GSIZE_FORMAT " bytes failed", (gsize) a.len);
    return GST_FLOW_ERROR;
  }
  GstBuffer *b = gst_buffer_new ();
  gst_buffer_append_memory (b, gst_dmabuf_allocator_alloc (p->alloc, a.fd, a.len));
  GstVideoMeta *m = gst_buffer_add_video_meta_full (b, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_INFO_FORMAT (&p->info),
      GST_VIDEO_INFO_WIDTH (&p->info), GST_VIDEO_INFO_HEIGHT (&p->info), GST_VIDEO_INFO_N_PLANES (&p->info),
      p->info.offset, p->info.stride);
  GST_META_FLAG_SET (m, GST_META_FLAG_POOLED);
  *out = b;
  return GST_FLOW_OK;
}

static void
bob_dma_pool_finalize (GObject * o)
{
  BobDmaPool *p = (BobDmaPool *) o;
  if (p->heap >= 0) close (p->heap);
  gst_clear_object (&p->alloc);
  G_OBJECT_CLASS (bob_dma_pool_parent_class)->finalize (o);
}

static void
bob_dma_pool_class_init (BobDmaPoolClass * k)
{
  G_OBJECT_CLASS (k)->finalize = bob_dma_pool_finalize;
  GST_BUFFER_POOL_CLASS (k)->alloc_buffer = bob_dma_pool_alloc;
}

static void
bob_dma_pool_init (BobDmaPool * p)
{
  p->heap = -1;
}

static GstBufferPool *
bob_dma_pool_new (const GstVideoInfo * info, GstCaps * caps)
{
  int heap = open ("/dev/dma_heap/linux,cma", O_RDWR | O_CLOEXEC);
  if (heap < 0) return NULL;
  BobDmaPool *p = g_object_new (bob_dma_pool_get_type (), NULL);
  gst_object_ref_sink (p);
  p->heap = heap;
  p->alloc = gst_dmabuf_allocator_new ();
  p->info = *info;
  GstStructure *cfg = gst_buffer_pool_get_config (GST_BUFFER_POOL (p));
  gst_buffer_pool_config_set_params (cfg, caps, GST_VIDEO_INFO_SIZE (info), 6, 16);
  gst_buffer_pool_set_config (GST_BUFFER_POOL (p), cfg);
  return GST_BUFFER_POOL (p);
}

/* ---- SIMD row averaging --------------------------------------------------- */

static int bob_has_avx2 (void)
{
#if defined(__x86_64__) || defined(__i386__)
  static gsize once;
  static int avx2 = 0;
  if (g_once_init_enter (&once)) {
    avx2 = __builtin_cpu_supports ("avx2") ? 1 : 0;
    g_once_init_leave (&once, 1);
  }
  return avx2;
#else
  return 0;
#endif
}

#if defined(__x86_64__) || defined(__i386__)
static __attribute__((target("avx2"))) void
avg_row_avx2 (guint8 * d, const guint8 * a, const guint8 * b, int n)
{
  int x = 0;
  for (; x + 32 <= n; x += 32) {
    __m256i va = _mm256_loadu_si256 ((const __m256i *) (a + x));
    __m256i vb = _mm256_loadu_si256 ((const __m256i *) (b + x));
    _mm256_storeu_si256 ((__m256i *) (d + x), _mm256_avg_epu8 (va, vb));
  }
  for (; x + 16 <= n; x += 16) {
    __m128i va = _mm_loadu_si128 ((const __m128i *) (a + x));
    __m128i vb = _mm_loadu_si128 ((const __m128i *) (b + x));
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_avg_epu8 (va, vb));
  }
  for (; x < n; x++) d[x] = (guint8) ((a[x] + b[x] + 1) >> 1);
}
#endif

static void
avg_row (guint8 * d, const guint8 * a, const guint8 * b, int n)
{
#if defined(__x86_64__) || defined(__i386__)
  if (bob_has_avx2 ()) {
    avg_row_avx2 (d, a, b, n);
    return;
  }
  int x = 0;
  for (; x + 16 <= n; x += 16) {
    __m128i va = _mm_loadu_si128 ((const __m128i *) (a + x));
    __m128i vb = _mm_loadu_si128 ((const __m128i *) (b + x));
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_avg_epu8 (va, vb));
  }
  for (; x < n; x++) d[x] = (guint8) ((a[x] + b[x] + 1) >> 1);
#elif defined(__aarch64__)
  int x = 0;
  for (; x + 32 <= n; x += 32) {
    uint8x16_t r0 = vrhaddq_u8 (vld1q_u8 (a + x), vld1q_u8 (b + x));
    uint8x16_t r1 = vrhaddq_u8 (vld1q_u8 (a + x + 16), vld1q_u8 (b + x + 16));
    vst1q_u8 (d + x, r0);
    vst1q_u8 (d + x + 16, r1);
  }
  for (; x + 16 <= n; x += 16)
    vst1q_u8 (d + x, vrhaddq_u8 (vld1q_u8 (a + x), vld1q_u8 (b + x)));
  for (; x < n; x++) d[x] = (guint8) ((a[x] + b[x] + 1) >> 1);
#else
  for (int x = 0; x < n; x++) d[x] = (guint8) ((a[x] + b[x] + 1) >> 1);
#endif
}

static guint8 *
ensure_ring (BobWorker * w, int n)
{
  gsize need = 3 * (gsize) n;
  if (need > w->ring_cap) {
    w->ring = g_realloc (w->ring, need);
    w->ring_cap = need;
  }
  return w->ring;
}

static void
bob_plane_band (const BobPlaneArgs * pa, int y_start, int y_end, guint8 * ring)
{
  int n = pa->n, h = pa->h, ss = pa->ss;
  guint8 *r[3] = { ring, ring + n, ring + 2 * n };
  guint8 *out[2] = { pa->o0, pa->o1 };
  int stride[2] = { pa->s0, pa->s1 };
  int field[2] = { pa->f0, 1 - pa->f0 };
  if (y_start >= y_end || h <= 0) return;

  if (y_start > 0)
    memcpy (r[(y_start - 1) % 3], pa->src + (gsize) (y_start - 1) * ss, (gsize) n);
  memcpy (r[y_start % 3], pa->src + (gsize) y_start * ss, (gsize) n);
  if (y_start + 1 < h)
    memcpy (r[(y_start + 1) % 3], pa->src + (gsize) (y_start + 1) * ss, (gsize) n);

  for (int y = y_start; y < y_end; y++) {
    const guint8 *cur = r[y % 3];
    if (y > y_start && y + 1 < h)
      memcpy (r[(y + 1) % 3], pa->src + (gsize) (y + 1) * ss, (gsize) n);
    const guint8 *up = y > 0 ? r[(y - 1) % 3] : NULL;
    const guint8 *dn = y + 1 < h ? r[(y + 1) % 3] : NULL;
    for (int k = 0; k < 2; k++) {
      guint8 *d = out[k] + (gsize) y * stride[k];
      if ((y & 1) == field[k]) memcpy (d, cur, (gsize) n);
      else if (up && dn) avg_row (d, up, dn, n);
      else memcpy (d, up ? up : dn ? dn : cur, (gsize) n); /* cur: a plane of one row */
    }
  }
}

static gpointer
bob_worker_main (gpointer data)
{
  BobWorker *w = data;
  CutepiBob *b = w->b;
  guint seen_gen = 0;
  g_mutex_lock (&b->lock);
  for (;;) {
    while (!b->quit && b->job_gen == seen_gen)
      g_cond_wait (&b->cond_work, &b->lock);
    if (b->quit) break;
    seen_gen = b->job_gen;
    const BobPlaneArgs *pa = b->cur_plane;
    int nt = b->n_threads;
    g_mutex_unlock (&b->lock);

    int y0 = (pa->h * w->tid) / nt;
    int y1 = (pa->h * (w->tid + 1)) / nt;
    bob_plane_band (pa, y0, y1, ensure_ring (w, pa->n));

    g_mutex_lock (&b->lock);
    if (--b->active_jobs == 0)
      g_cond_signal (&b->cond_done);
  }
  g_mutex_unlock (&b->lock);
  return NULL;
}

static void
bob_workers_ensure (CutepiBob * b)
{
  if (b->workers[1].thread || b->n_threads <= 1) return;
  b->quit = FALSE;
  for (int i = 1; i < b->n_threads; i++) {
    b->workers[i].b = b;
    b->workers[i].tid = i;
    b->workers[i].thread = g_thread_new ("bob-worker", bob_worker_main, &b->workers[i]);
  }
}

static void
bob_workers_stop (CutepiBob * b)
{
  g_mutex_lock (&b->lock);
  b->quit = TRUE;
  g_cond_broadcast (&b->cond_work);
  g_mutex_unlock (&b->lock);
  for (int i = 1; i < MAX_BOB_THREADS; i++) {
    if (b->workers[i].thread) {
      g_thread_join (b->workers[i].thread);
      b->workers[i].thread = NULL;
    }
    g_clear_pointer (&b->workers[i].ring, g_free);
    b->workers[i].ring_cap = 0;
  }
  g_clear_pointer (&b->workers[0].ring, g_free);
  b->workers[0].ring_cap = 0;
  b->job_gen = 0;               /* new workers start from 0: an old number would hand them the last, dead job */
  b->quit = FALSE;
}

static GstFlowReturn
bob_chain (GstPad * pad, GstObject * parent, GstBuffer * in)
{
  CutepiBob *b = (CutepiBob *) parent;
  GstBuffer *o[2] = { NULL, NULL };
  for (int k = 0; k < 2; k++) {
    GstFlowReturn r = gst_buffer_pool_acquire_buffer (b->pool, &o[k], NULL);
    if (r != GST_FLOW_OK) {
      if (o[0]) gst_buffer_unref (o[0]);
      gst_buffer_unref (in);
      return r;
    }
  }
  GstVideoFrame fi, f0, f1;
  gboolean ok = gst_video_frame_map (&fi, &b->in, in, GST_MAP_READ);
  if (ok && !gst_video_frame_map (&f0, &b->out, o[0], GST_MAP_WRITE)) { gst_video_frame_unmap (&fi); ok = FALSE; }
  if (ok && !gst_video_frame_map (&f1, &b->out, o[1], GST_MAP_WRITE)) {
    gst_video_frame_unmap (&fi); gst_video_frame_unmap (&f0); ok = FALSE;
  }
  if (!ok) {
    gst_buffer_unref (o[0]); gst_buffer_unref (o[1]); gst_buffer_unref (in);
    GST_ELEMENT_ERROR (b, STREAM, FAILED, ("could not map frames"), (NULL));
    return GST_FLOW_ERROR;
  }
  int f0f = b->tff ? 0 : 1;
  /* no order in the caps: an interlaced picture carries its own */
  if (!b->tff_set && GST_VIDEO_INFO_FIELD_ORDER (&b->in) == GST_VIDEO_FIELD_ORDER_UNKNOWN &&
      GST_BUFFER_FLAG_IS_SET (in, GST_VIDEO_BUFFER_FLAG_INTERLACED))
    f0f = GST_BUFFER_FLAG_IS_SET (in, GST_VIDEO_BUFFER_FLAG_TFF) ? 0 : 1;
  for (guint p = 0; p < GST_VIDEO_FRAME_N_PLANES (&fi); p++) {
    int n = GST_VIDEO_FRAME_COMP_WIDTH (&fi, p) * GST_VIDEO_FRAME_COMP_PSTRIDE (&fi, p);
    if (GST_VIDEO_INFO_FORMAT (&b->in) == GST_VIDEO_FORMAT_NV12 || GST_VIDEO_INFO_FORMAT (&b->in) == GST_VIDEO_FORMAT_NV21)
      n = p == 0 ? GST_VIDEO_FRAME_WIDTH (&fi) : GST_VIDEO_FRAME_COMP_WIDTH (&fi, 1) * 2;
    if (GST_VIDEO_FRAME_N_PLANES (&fi) == 1 && GST_VIDEO_FORMAT_INFO_W_SUB (b->in.finfo, 1))
      n = GST_ROUND_UP_4 (n);   /* YUY2 and its kin: the last pair of an odd width is whole */
    int h = GST_VIDEO_FRAME_COMP_HEIGHT (&fi, p);
    BobPlaneArgs pa = {
      .src = GST_VIDEO_FRAME_PLANE_DATA (&fi, p),
      .o0 = GST_VIDEO_FRAME_PLANE_DATA (&f0, p),
      .o1 = GST_VIDEO_FRAME_PLANE_DATA (&f1, p),
      .ss = GST_VIDEO_FRAME_PLANE_STRIDE (&fi, p),
      .s0 = GST_VIDEO_FRAME_PLANE_STRIDE (&f0, p),
      .s1 = GST_VIDEO_FRAME_PLANE_STRIDE (&f1, p),
      .n = n, .h = h, .f0 = f0f,
    };
    if (b->n_threads > 1 && h >= 240 && (gsize) n * h >= 131072) {
      bob_workers_ensure (b);
      g_mutex_lock (&b->lock);
      b->cur_plane = &pa;
      b->active_jobs = b->n_threads - 1;
      b->job_gen++;
      g_cond_broadcast (&b->cond_work);
      g_mutex_unlock (&b->lock);

      bob_plane_band (&pa, 0, h / b->n_threads, ensure_ring (&b->workers[0], n));

      g_mutex_lock (&b->lock);
      while (b->active_jobs > 0)
        g_cond_wait (&b->cond_done, &b->lock);
      g_mutex_unlock (&b->lock);
    } else {
      bob_plane_band (&pa, 0, h, ensure_ring (&b->workers[0], n));
    }
  }
  gst_video_frame_unmap (&fi); gst_video_frame_unmap (&f0); gst_video_frame_unmap (&f1);
  GstClockTime pts = GST_BUFFER_PTS (in), dur = GST_BUFFER_DURATION (in);
  if (!GST_CLOCK_TIME_IS_VALID (dur) && GST_VIDEO_INFO_FPS_N (&b->in) > 0)
    dur = gst_util_uint64_scale (GST_SECOND, GST_VIDEO_INFO_FPS_D (&b->in), GST_VIDEO_INFO_FPS_N (&b->in));
  for (int k = 0; k < 2; k++) {
    GST_BUFFER_PTS (o[k]) = pts;
    GST_BUFFER_DURATION (o[k]) = GST_CLOCK_TIME_IS_VALID (dur) ? dur / 2 : GST_CLOCK_TIME_NONE;
    GST_BUFFER_DTS (o[k]) = GST_CLOCK_TIME_NONE;
  }
  if (GST_CLOCK_TIME_IS_VALID (pts) && GST_CLOCK_TIME_IS_VALID (dur)) GST_BUFFER_PTS (o[1]) = pts + dur / 2;
  if (GST_BUFFER_FLAG_IS_SET (in, GST_BUFFER_FLAG_DISCONT)) GST_BUFFER_FLAG_SET (o[0], GST_BUFFER_FLAG_DISCONT);
  gst_buffer_unref (in);
  GstFlowReturn r = gst_pad_push (b->srcpad, o[0]);
  if (r != GST_FLOW_OK) { gst_buffer_unref (o[1]); return r; }
  return gst_pad_push (b->srcpad, o[1]);
}

static gboolean
bob_setcaps (CutepiBob * b, GstCaps * caps)
{
  if (!gst_video_info_from_caps (&b->in, caps)) return FALSE;
  GstVideoFieldOrder fo = GST_VIDEO_INFO_FIELD_ORDER (&b->in);
  if (!b->tff_set) b->tff = fo != GST_VIDEO_FIELD_ORDER_BOTTOM_FIELD_FIRST;
  b->out = b->in;
  GST_VIDEO_INFO_INTERLACE_MODE (&b->out) = GST_VIDEO_INTERLACE_MODE_PROGRESSIVE;
  if (GST_VIDEO_INFO_FPS_N (&b->out) > 0) GST_VIDEO_INFO_FPS_N (&b->out) *= 2;
  if (b->pool) {
    gst_buffer_pool_set_active (b->pool, FALSE);
    GST_OBJECT_LOCK (b);
    gst_clear_object (&b->pool);
    GST_OBJECT_UNLOCK (b);
  }
  GstCaps *oc;
  if (b->dmabuf) {
    GstVideoFormat f = GST_VIDEO_INFO_FORMAT (&b->in);
    guint32 fourcc = gst_video_dma_drm_fourcc_from_format (f);
    GstStaticCaps *ok_in = &dmabuf_in;
    GstCaps *okc = gst_static_caps_get (ok_in);
    gboolean fits = gst_caps_can_intersect (caps, okc);
    gst_caps_unref (okc);
    if (!fits || fourcc == 0) {
      GST_ELEMENT_ERROR (b, CORE, NEGOTIATION, ("%s cannot leave as a DMABuf", gst_video_format_to_string (f)), (NULL));
      return FALSE;
    }
    GstVideoAlignment al;
    gst_video_alignment_reset (&al);
    for (guint i = 0; i < GST_VIDEO_MAX_PLANES; i++) al.stride_align[i] = i == 0 ? 63 : 31;
    if (!gst_video_info_align (&b->out, &al)) return FALSE;
    oc = gst_video_info_to_caps (&b->out);
    gchar *drm = gst_video_dma_drm_fourcc_to_string (fourcc, 0);
    gst_caps_set_simple (oc, "format", G_TYPE_STRING, "DMA_DRM", "drm-format", G_TYPE_STRING, drm,
        "interlace-mode", G_TYPE_STRING, "progressive", NULL);
    g_free (drm);
    gst_caps_set_features_simple (oc, gst_caps_features_new_single_static_str (GST_CAPS_FEATURE_MEMORY_DMABUF));
    b->pool = bob_dma_pool_new (&b->out, oc);
    if (!b->pool) {
      gst_caps_unref (oc);
      GST_ELEMENT_ERROR (b, RESOURCE, OPEN_READ_WRITE, ("no CMA dma-heap"), ("%s", g_strerror (errno)));
      return FALSE;
    }
  } else {
    oc = gst_video_info_to_caps (&b->out);
    gst_caps_set_simple (oc, "interlace-mode", G_TYPE_STRING, "progressive", NULL);
    b->pool = gst_video_buffer_pool_new ();
    GstStructure *cfg = gst_buffer_pool_get_config (b->pool);
    gst_buffer_pool_config_set_params (cfg, oc, b->out.size, 4, 0);
    cutepi_align_config (cfg);
    gst_buffer_pool_config_add_option (cfg, GST_BUFFER_POOL_OPTION_VIDEO_META);
    gst_buffer_pool_set_config (b->pool, cfg);
  }
  gboolean ok = gst_pad_push_event (b->srcpad, gst_event_new_caps (oc));
  if (!gst_buffer_pool_set_active (b->pool, TRUE)) {
    GST_ELEMENT_ERROR (b, RESOURCE, NO_SPACE_LEFT, ("no memory for the output pictures"), (NULL));
    ok = FALSE;
  }
  gst_caps_unref (oc);
  return ok;
}

static gboolean
bob_sink_event (GstPad * pad, GstObject * parent, GstEvent * ev)
{
  CutepiBob *b = (CutepiBob *) parent;
  if (GST_EVENT_TYPE (ev) == GST_EVENT_CAPS) {
    GstCaps *c;
    gst_event_parse_caps (ev, &c);
    gboolean ok = bob_setcaps (b, c);
    gst_event_unref (ev);
    return ok;
  }
  return gst_pad_event_default (pad, parent, ev);
}

static gboolean
bob_sink_query (GstPad * pad, GstObject * parent, GstQuery * q)
{
  CutepiBob *b = (CutepiBob *) parent;
  if (GST_QUERY_TYPE (q) == GST_QUERY_CAPS) {
    GstCaps *filter, *r;
    gst_query_parse_caps (q, &filter);
    if (b->dmabuf) {
      r = gst_static_caps_get (&dmabuf_in);
    } else {
      GstCaps *peer = gst_pad_peer_query_caps (b->srcpad, NULL), *tmpl = gst_pad_get_pad_template_caps (pad);
      r = gst_caps_intersect (peer, tmpl);
      gst_caps_unref (peer); gst_caps_unref (tmpl);
    }
    r = gst_caps_make_writable (r);
    for (guint i = 0; i < gst_caps_get_size (r); i++)
      gst_structure_remove_fields (gst_caps_get_structure (r, i), "framerate", "interlace-mode", "field-order", NULL);
    if (filter) {
      GstCaps *t = gst_caps_intersect_full (filter, r, GST_CAPS_INTERSECT_FIRST);
      gst_caps_unref (r);
      r = t;
    }
    gst_query_set_caps_result (q, r);
    gst_caps_unref (r);
    return TRUE;
  }
  if (GST_QUERY_TYPE (q) == GST_QUERY_ACCEPT_CAPS) {
    GstCaps *c;
    gst_query_parse_accept_caps (q, &c);
    GstCaps *tmpl = b->dmabuf ? gst_static_caps_get (&dmabuf_in) : gst_pad_get_pad_template_caps (pad);
    gst_query_set_accept_caps_result (q, gst_caps_can_intersect (c, tmpl));
    gst_caps_unref (tmpl);
    return TRUE;
  }
  if (GST_QUERY_TYPE (q) == GST_QUERY_ALLOCATION) {
    gst_query_add_allocation_meta (q, GST_VIDEO_META_API_TYPE, NULL);
    return TRUE;
  }
  return gst_pad_query_default (pad, parent, q);
}

static GstStateChangeReturn
bob_change_state (GstElement * e, GstStateChange t)
{
  CutepiBob *b = (CutepiBob *) e;
  if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {  /* wake a chain waiting for a picture the application still holds */
    GST_OBJECT_LOCK (b);
    GstBufferPool *pool = b->pool ? gst_object_ref (b->pool) : NULL;
    GST_OBJECT_UNLOCK (b);
    if (pool) gst_buffer_pool_set_flushing (pool, TRUE);
    gst_clear_object (&pool);
  }
  GstStateChangeReturn r = GST_ELEMENT_CLASS (cutepi_bob_parent_class)->change_state (e, t);
  if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {
    bob_workers_stop (b);
    if (b->pool) {
      gst_buffer_pool_set_active (b->pool, FALSE);
      gst_clear_object (&b->pool);
    }
  }
  return r;
}

static void
bob_finalize (GObject * o)
{
  CutepiBob *b = (CutepiBob *) o;
  bob_workers_stop (b);
  g_mutex_clear (&b->lock);
  g_cond_clear (&b->cond_work);
  g_cond_clear (&b->cond_done);
  G_OBJECT_CLASS (cutepi_bob_parent_class)->finalize (o);
}

static void
bob_set_property (GObject * o, guint id, const GValue * v, GParamSpec * ps)
{
  if (id == PROP_TFF) {
    ((CutepiBob *) o)->tff = g_value_get_boolean (v);
    ((CutepiBob *) o)->tff_set = TRUE;
  }
  else if (id == PROP_DMABUF) ((CutepiBob *) o)->dmabuf = g_value_get_boolean (v);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
bob_get_property (GObject * o, guint id, GValue * v, GParamSpec * ps)
{
  if (id == PROP_TFF) g_value_set_boolean (v, ((CutepiBob *) o)->tff);
  else if (id == PROP_DMABUF) g_value_set_boolean (v, ((CutepiBob *) o)->dmabuf);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
cutepi_bob_class_init (CutepiBobClass * k)
{
  GObjectClass *ok = G_OBJECT_CLASS (k);
  ok->set_property = bob_set_property;
  ok->get_property = bob_get_property;
  ok->finalize = bob_finalize;
  g_object_class_install_property (ok, PROP_TFF, g_param_spec_boolean ("tff", "Top field first",
          "The top field is shown first (when not set, the stream's field order is used, else top first)", TRUE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (ok, PROP_DMABUF, g_param_spec_boolean ("dmabuf", "DMABuf output",
          "Write the pictures into CMA dma-heap buffers and pass them on as DMA_DRM DMABufs (I420 only)", FALSE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  GST_ELEMENT_CLASS (k)->change_state = bob_change_state;
  gst_element_class_add_static_pad_template (GST_ELEMENT_CLASS (k), &sink_t);
  gst_element_class_add_static_pad_template (GST_ELEMENT_CLASS (k), &src_t);
  gst_element_class_set_static_metadata (GST_ELEMENT_CLASS (k), "CuTePi bob deinterlacer", "Filter/Effect/Video/Deinterlace",
      "One picture per field, the rows between line-interpolated (NEON/AVX2/SSE2, multi-band)", "CuTePi");
}

static void
cutepi_bob_init (CutepiBob * b)
{
  b->tff = TRUE;
  b->n_threads = CLAMP ((gint) g_get_num_processors (), 1, MAX_BOB_THREADS);
  g_mutex_init (&b->lock);
  g_cond_init (&b->cond_work);
  g_cond_init (&b->cond_done);
  b->sinkpad = gst_pad_new_from_static_template (&sink_t, "sink");
  gst_pad_set_chain_function (b->sinkpad, bob_chain);
  gst_pad_set_event_function (b->sinkpad, bob_sink_event);
  gst_pad_set_query_function (b->sinkpad, bob_sink_query);
  gst_element_add_pad (GST_ELEMENT (b), b->sinkpad);
  b->srcpad = gst_pad_new_from_static_template (&src_t, "src");
  gst_pad_use_fixed_caps (b->srcpad);
  gst_element_add_pad (GST_ELEMENT (b), b->srcpad);
}

int
cutepi_bob_register (GstPlugin * plugin)
{
  GST_DEBUG_CATEGORY_INIT (bob_debug, "cutepibob", 0, "CuTePi bob deinterlacer");
  return gst_element_register (plugin, "cutepibob", GST_RANK_NONE, cutepi_bob_get_type ());
}

#ifdef STANDALONE_PLUGIN
#ifndef PACKAGE
#define PACKAGE "cutepibob"
#endif
static gboolean
plugin_init (GstPlugin * p)
{
  return cutepi_bob_register (p);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepibob, "NEON/SIMD bob deinterlacer, one picture per field", plugin_init, "1.0", "LGPL",
    "raspberry-pi-video-codec-performance", "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif

/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepiqtrledec: fast copy-on-write, SIMD-accelerated QuickTime Animation (qtrle) decoder.
 *
 * QuickTime RLE frames are sequential deltas on the previous canvas, so stock avdec_qtrle
 * incurs avcodec frame-copy overhead via GstVideoDecoder::finish_frame plus an external
 * videoconvert byte-reorder pass (ARGB -> RGBA) before GPU/display upload.
 *
 * cutepiqtrledec:
 *  - Modifies the previous frame in-place when refcount == 1 (zero memcpy of unchanged regions),
 *    falling back to a multi-band pooled copy when downstream retains buffers.
 *  - Directly negotiates ARGB (default bit-exact), RGBA, or BGRA on 32-bit streams using inline
 *    AVX2/SSSE3/NEON swizzle, eliminating videoconvert without copying twice.
 *  - Decodes four bands of the picture at once: a scan over the opcodes finds where in the packet each band starts.
 *  - Accelerates 32-bit RLE runs and 24-bit RGB triplet fills with SIMD/word stores. */
#include <gst/gst.h>
#include <gst/video/gstvideodecoder.h>
#include <gst/video/video.h>
#include "../../../common/aligned_pool.h"
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

GST_DEBUG_CATEGORY_STATIC (qtrledec_debug);
#define GST_CAT_DEFAULT qtrledec_debug

#define MAX_THREADS 4

enum {
  SWIZZLE_NONE = 0, /* raw ARGB or 24-bit RGB */
  SWIZZLE_RGBA = 1, /* ARGB -> RGBA */
  SWIZZLE_BGRA = 2, /* ARGB -> BGRA */
};

typedef struct _CutepiQtrleDec CutepiQtrleDec;

typedef struct {
  CutepiQtrleDec *self;
  int tid;
  GThread *thread;
} BandWorker;

#define N_CANVAS 4
#define N_PACKETS 8

typedef struct {
  GstBuffer *buf;
  size_t start[MAX_THREADS];            /* where each band's first line is; 0: no line of it in this packet */
  int y0, y1;                           /* the lines it changes */
} Packet;

/* What all threads do for one picture, each to its own band of rows: copy the previous picture (src) or clear
 * (no src, clear), then decode the packets in order. */
typedef struct {
  const uint8_t *src;
  uint8_t *dst;
  int sstride, dstride, w, h, bpp, swizzle, nt, n;
  gboolean clear;
  struct { const uint8_t *data; size_t size; const Packet *pk; } in[N_PACKETS + 1];
} BandArgs;

struct _CutepiQtrleDec {
  GstVideoDecoder parent;
  GstVideoCodecState *input_state;
  GstVideoCodecState *out_state;
  /* A packet holds only what changed, so a new picture needs the one before it. Copying that at 2160p takes the whole
   * memory bus of a Raspberry Pi 4. Keep the last few pictures instead (our reference also stops anyone downstream
   * from writing to them), reuse one that only we still hold, and decode the packets it missed into it. */
  struct { GstBuffer *buf; guint64 serial; } canvas[N_CANVAS];
  Packet packets[N_PACKETS];            /* packet number n at n % N_PACKETS */
  guint64 serial;                       /* packets decoded so far */
  gint depth;
  gint swizzle;

  gint n_threads;
  BandWorker workers[MAX_THREADS];
  GMutex lock;
  GCond cond_work, cond_done;
  const BandArgs *cur;
  guint job_gen;
  int active_jobs;
  gboolean quit;
};

typedef struct { GstVideoDecoderClass parent; } CutepiQtrleDecClass;
GType cutepi_qtrle_dec_get_type (void);
G_DEFINE_TYPE (CutepiQtrleDec, cutepi_qtrle_dec, GST_TYPE_VIDEO_DECODER);

static GstStaticPadTemplate sink_tmpl = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-rle, layout=(string)quicktime, depth=(int){ 24, 32 }"));

static GstStaticPadTemplate src_tmpl = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw, format=(string){ ARGB, RGBA, BGRA, RGB }"));

static int
qtrle_cpu_avx2 (void)
{
#if defined(__x86_64__) || defined(__i386__)
  static gsize once;
  static int has = 0;
  if (g_once_init_enter (&once)) {
    has = __builtin_cpu_supports ("avx2") ? 1 : 0;
    g_once_init_leave (&once, 1);
  }
  return has;
#else
  return 0;
#endif
}

static int
qtrle_cpu_ssse3 (void)
{
#if defined(__x86_64__) || defined(__i386__)
  static gsize once;
  static int has = 0;
  if (g_once_init_enter (&once)) {
    has = __builtin_cpu_supports ("ssse3") ? 1 : 0;
    g_once_init_leave (&once, 1);
  }
  return has;
#else
  return 0;
#endif
}

static inline uint16_t
rd_be16 (const uint8_t * p)
{
  return (uint16_t) (((uint16_t) p[0] << 8) | (uint16_t) p[1]);
}

#if defined(__x86_64__) || defined(__i386__)
static __attribute__((target("avx2"))) void
fill32_avx2 (uint8_t * dst, uint32_t px, int n)
{
  int i = 0;
  __m256i v = _mm256_set1_epi32 ((int) px);
  for (; i + 8 <= n; i += 8)
    _mm256_storeu_si256 ((__m256i *) (dst + (size_t) i * 4), v);
  if (i + 4 <= n) {
    _mm_storeu_si128 ((__m128i *) (dst + (size_t) i * 4), _mm256_castsi256_si128 (v));
    i += 4;
  }
  for (; i < n; i++)
    memcpy (dst + (size_t) i * 4, &px, 4);
}

static __attribute__((target("avx2"))) void
copy_swizzle32_rgba_avx2 (uint8_t * dst, const uint8_t * src, int n)
{
  const __m256i mask = _mm256_setr_epi8 (
      1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12,
      1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12);
  int i = 0;
  for (; i + 8 <= n; i += 8) {
    __m256i v = _mm256_loadu_si256 ((const __m256i *) (src + (size_t) i * 4));
    _mm256_storeu_si256 ((__m256i *) (dst + (size_t) i * 4), _mm256_shuffle_epi8 (v, mask));
  }
  if (i + 4 <= n) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (src + (size_t) i * 4));
    _mm_storeu_si128 ((__m128i *) (dst + (size_t) i * 4),
        _mm_shuffle_epi8 (v, _mm256_castsi256_si128 (mask)));
    i += 4;
  }
  for (; i < n; i++) {
    const uint8_t *s = src + (size_t) i * 4;
    uint8_t *d = dst + (size_t) i * 4;
    d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0];
  }
}

static __attribute__((target("ssse3"))) void
copy_swizzle32_rgba_ssse3 (uint8_t * dst, const uint8_t * src, int n)
{
  const __m128i mask = _mm_setr_epi8 (1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12);
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (src + (size_t) i * 4));
    _mm_storeu_si128 ((__m128i *) (dst + (size_t) i * 4), _mm_shuffle_epi8 (v, mask));
  }
  for (; i < n; i++) {
    const uint8_t *s = src + (size_t) i * 4;
    uint8_t *d = dst + (size_t) i * 4;
    d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0];
  }
}

static __attribute__((target("avx2"))) void
copy_swizzle32_bgra_avx2 (uint8_t * dst, const uint8_t * src, int n)
{
  const __m256i mask = _mm256_setr_epi8 (
      3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
      3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  int i = 0;
  for (; i + 8 <= n; i += 8) {
    __m256i v = _mm256_loadu_si256 ((const __m256i *) (src + (size_t) i * 4));
    _mm256_storeu_si256 ((__m256i *) (dst + (size_t) i * 4), _mm256_shuffle_epi8 (v, mask));
  }
  if (i + 4 <= n) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (src + (size_t) i * 4));
    _mm_storeu_si128 ((__m128i *) (dst + (size_t) i * 4),
        _mm_shuffle_epi8 (v, _mm256_castsi256_si128 (mask)));
    i += 4;
  }
  for (; i < n; i++) {
    const uint8_t *s = src + (size_t) i * 4;
    uint8_t *d = dst + (size_t) i * 4;
    d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];
  }
}

static __attribute__((target("ssse3"))) void
copy_swizzle32_bgra_ssse3 (uint8_t * dst, const uint8_t * src, int n)
{
  const __m128i mask = _mm_setr_epi8 (3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (src + (size_t) i * 4));
    _mm_storeu_si128 ((__m128i *) (dst + (size_t) i * 4), _mm_shuffle_epi8 (v, mask));
  }
  for (; i < n; i++) {
    const uint8_t *s = src + (size_t) i * 4;
    uint8_t *d = dst + (size_t) i * 4;
    d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];
  }
}
#endif

static inline void
fill32 (uint8_t * dst, uint32_t px, int n)
{
  if (n <= 0) return;
#if defined(__x86_64__) || defined(__i386__)
  if (n >= 8 && qtrle_cpu_avx2 ()) {
    fill32_avx2 (dst, px, n);
    return;
  }
#ifdef __SSE2__
  int i = 0;
  if (n >= 4) {
    __m128i v = _mm_set1_epi32 ((int) px);
    for (; i + 4 <= n; i += 4)
      _mm_storeu_si128 ((__m128i *) (dst + (size_t) i * 4), v);
  }
  for (; i < n; i++)
    memcpy (dst + (size_t) i * 4, &px, 4);
#else
  for (int i = 0; i < n; i++)
    memcpy (dst + (size_t) i * 4, &px, 4);
#endif
#elif defined(__ARM_NEON)
  int i = 0;
  if (n >= 4) {
    uint32x4_t v = vdupq_n_u32 (px);
    for (; i + 4 <= n; i += 4)
      vst1q_u32 ((uint32_t *) (dst + (size_t) i * 4), v);
  }
  for (; i < n; i++)
    memcpy (dst + (size_t) i * 4, &px, 4);
#else
  for (int i = 0; i < n; i++)
    memcpy (dst + (size_t) i * 4, &px, 4);
#endif
}

static inline void
copy_swizzle32 (uint8_t * dst, const uint8_t * src, int n, int swizzle)
{
  if (n <= 0) return;
  if (swizzle == SWIZZLE_NONE) {        /* mostly a few pixels: a call to memcpy costs more than the copy */
    int i = 0;
    for (; i + 4 <= n; i += 4) memcpy (dst + (size_t) i * 4, src + (size_t) i * 4, 16);
    for (; i < n; i++) memcpy (dst + (size_t) i * 4, src + (size_t) i * 4, 4);
    return;
  }
  if (swizzle == SWIZZLE_RGBA) {
#if defined(__x86_64__) || defined(__i386__)
    if (n >= 8 && qtrle_cpu_avx2 ()) { copy_swizzle32_rgba_avx2 (dst, src, n); return; }
    if (n >= 4 && qtrle_cpu_ssse3 ()) { copy_swizzle32_rgba_ssse3 (dst, src, n); return; }
#elif defined(__aarch64__)
    static const uint8_t idx[16] = { 1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12 };
    uint8x16_t tbl = vld1q_u8 (idx);
    int i = 0;
    for (; i + 4 <= n; i += 4)
      vst1q_u8 (dst + (size_t) i * 4, vqtbl1q_u8 (vld1q_u8 (src + (size_t) i * 4), tbl));
    for (; i < n; i++) {
      const uint8_t *s = src + (size_t) i * 4;
      uint8_t *d = dst + (size_t) i * 4;
      d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0];
    }
    return;
#elif defined(__ARM_NEON)
    int i = 0;
    for (; i + 16 <= n; i += 16) {
      uint8x16x4_t v = vld4q_u8 (src + (size_t) i * 4);
      uint8x16x4_t o = {{ v.val[1], v.val[2], v.val[3], v.val[0] }};
      vst4q_u8 (dst + (size_t) i * 4, o);
    }
    for (; i < n; i++) {
      const uint8_t *s = src + (size_t) i * 4;
      uint8_t *d = dst + (size_t) i * 4;
      d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0];
    }
    return;
#endif
    for (int i = 0; i < n; i++) {
      const uint8_t *s = src + (size_t) i * 4;
      uint8_t *d = dst + (size_t) i * 4;
      d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0];
    }
    return;
  }

  /* SWIZZLE_BGRA: ARGB -> BGRA */
#if defined(__x86_64__) || defined(__i386__)
  if (n >= 8 && qtrle_cpu_avx2 ()) { copy_swizzle32_bgra_avx2 (dst, src, n); return; }
  if (n >= 4 && qtrle_cpu_ssse3 ()) { copy_swizzle32_bgra_ssse3 (dst, src, n); return; }
#elif defined(__ARM_NEON)
  int i = 0;
  for (; i + 4 <= n; i += 4)
    vst1q_u8 (dst + (size_t) i * 4,
        vrev32q_u8 (vld1q_u8 (src + (size_t) i * 4)));
  for (; i < n; i++) {
    const uint8_t *s = src + (size_t) i * 4;
    uint8_t *d = dst + (size_t) i * 4;
    d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];
  }
  return;
#endif
  for (int i = 0; i < n; i++) {
    const uint8_t *s = src + (size_t) i * 4;
    uint8_t *d = dst + (size_t) i * 4;
    d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];
  }
}

static inline void
fill24 (uint8_t * dst, uint8_t b0, uint8_t b1, uint8_t b2, int n)
{
  if (n <= 0) return;
  if (n >= 8) {
    uint8_t pat[24] = {
      b0, b1, b2, b0, b1, b2, b0, b1, b2, b0, b1, b2,
      b0, b1, b2, b0, b1, b2, b0, b1, b2, b0, b1, b2,
    };
    while (n >= 8) {
      memcpy (dst, pat, 24);
      dst += 24;
      n -= 8;
    }
  }
  for (int i = 0; i < n; i++, dst += 3) {
    dst[0] = b0;
    dst[1] = b1;
    dst[2] = b2;
  }
}

static inline uint32_t
load_swizzled_px32 (const uint8_t * p, int swizzle)
{
  uint8_t b[4];
  if (swizzle == SWIZZLE_RGBA) {
    b[0] = p[1]; b[1] = p[2]; b[2] = p[3]; b[3] = p[0];
  } else if (swizzle == SWIZZLE_BGRA) {
    b[0] = p[3]; b[1] = p[2]; b[2] = p[1]; b[3] = p[0];
  } else {
    b[0] = p[0]; b[1] = p[1]; b[2] = p[2]; b[3] = p[3];
  }
  uint32_t px;
  memcpy (&px, b, 4);
  return px;
}

static inline int
band_row (int h, int t, int nt)
{
  return (int) ((gint64) h * t / nt);
}

/* Reads the packet's header and walks its opcodes, without touching a pixel, to fill in pk. */
static void
qtrle_scan (const uint8_t * data, size_t size, int h, int bpp, int nt, Packet * pk)
{
  memset (pk->start, 0, sizeof pk->start);
  pk->y0 = pk->y1 = 0;
  if (size < 8) return;
  const uint8_t *p = data + 6, *end = data + size;
  int y = 0, lines = h;
  if (rd_be16 (data + 4) & 0x0008) {
    if ((size_t) (end - p) < 8) return;
    y = rd_be16 (p);
    lines = rd_be16 (p + 4);
    p += 8;
  }
  if (y >= h || lines <= 0) return;
  pk->y0 = y;
  pk->y1 = MIN (h, y + lines);
  for (int t = 0; t < nt; t++) {
    const int first = MAX (band_row (h, t, nt), pk->y0);
    if (first >= MIN (band_row (h, t + 1, nt), pk->y1)) continue;
    for (; y < first; y++) {
      if (p >= end || !*p++) return;            /* a zero skip ends the picture */
      while (p < end) {
        int op = (int8_t) *p++;
        if (op == -1) break;
        if (op == 0) {
          if (p >= end || !*p++) return;
          continue;
        }
        size_t n = op < 0 ? (size_t) bpp : (size_t) op * bpp;
        if ((size_t) (end - p) < n) return;
        p += n;
      }
    }
    pk->start[t] = (size_t) (p - data);
  }
}

/* Decodes lines y to y1, the first one starting at p. */
static inline __attribute__ ((always_inline)) void
qtrle_lines (const uint8_t * p, const uint8_t * end, uint8_t * base, int stride, int w, int y, int y1, int bpp, int swizzle)
{
  for (; y < y1 && p < end; y++) {
    uint8_t *row = base + (size_t) y * stride;
    uint8_t skip = *p++;
    if (skip == 0) return;
    int x = (int) skip - 1;

    while (p < end) {
      int rle = (int) (int8_t) (*p++);
      if (rle == -1) break;
      if (rle == 0) {
        if (p >= end) return;
        skip = *p++;
        if (skip == 0) return;
        x = MIN (x + (int) skip - 1, w);        /* a packet of skips alone could wrap it round */
        continue;
      }
      int count = rle < 0 ? -rle : rle, n = MIN (count, w - x);
      size_t need = (size_t) (rle < 0 ? 1 : count) * bpp;
      if ((size_t) (end - p) < need) return;
      if (n > 0) {
        uint8_t *d = row + (size_t) x * bpp;
        if (rle > 0 && bpp == 4) copy_swizzle32 (d, p, n, swizzle);
        else if (rle > 0) memcpy (d, p, (size_t) n * 3);
        else if (bpp == 4) fill32 (d, load_swizzled_px32 (p, swizzle), n);
        else fill24 (d, p[0], p[1], p[2], n);
      }
      p += need;
      x = MIN (x + count, w);
    }
  }
}

static void
do_band (const BandArgs * a, int t)
{
  const int y0 = band_row (a->h, t, a->nt), y1 = band_row (a->h, t + 1, a->nt);
  const size_t row_bytes = (size_t) a->w * a->bpp;
  for (int y = y0; y < y1 && (a->src || a->clear); y++)
    if (a->src) memcpy (a->dst + (size_t) y * a->dstride, a->src + (size_t) y * a->sstride, row_bytes);
    else memset (a->dst + (size_t) y * a->dstride, 0, row_bytes);
  for (int i = 0; i < a->n; i++) {
    const Packet *pk = a->in[i].pk;
    if (!pk->start[t]) continue;
    const uint8_t *p = a->in[i].data + pk->start[t], *end = a->in[i].data + a->in[i].size;
    const int from = MAX (y0, pk->y0), to = MIN (y1, pk->y1);
    if (a->bpp == 4) qtrle_lines (p, end, a->dst, a->dstride, a->w, from, to, 4, a->swizzle);
    else qtrle_lines (p, end, a->dst, a->dstride, a->w, from, to, 3, SWIZZLE_NONE);
  }
}

static gpointer
band_worker_main (gpointer data)
{
  BandWorker *w = data;
  CutepiQtrleDec *self = w->self;
  guint seen_gen = 0;
  g_mutex_lock (&self->lock);
  for (;;) {
    while (!self->quit && self->job_gen == seen_gen)
      g_cond_wait (&self->cond_work, &self->lock);
    if (self->quit) break;
    seen_gen = self->job_gen;
    const BandArgs *a = self->cur;
    g_mutex_unlock (&self->lock);

    do_band (a, w->tid);

    g_mutex_lock (&self->lock);
    if (--self->active_jobs == 0)
      g_cond_signal (&self->cond_done);
  }
  g_mutex_unlock (&self->lock);
  return NULL;
}

static void
band_workers_stop (CutepiQtrleDec * self)
{
  g_mutex_lock (&self->lock);
  self->quit = TRUE;
  g_cond_broadcast (&self->cond_work);
  g_mutex_unlock (&self->lock);
  for (int i = 1; i < MAX_THREADS; i++) {
    if (self->workers[i].thread) {
      g_thread_join (self->workers[i].thread);
      self->workers[i].thread = NULL;
    }
  }
  self->quit = FALSE;
  self->job_gen = 0;            /* new workers start counting from there */
}

static void
do_bands (CutepiQtrleDec * self, const BandArgs * a)
{
  if (a->nt > 1) {
    for (int i = 1; i < a->nt; i++)
      if (!self->workers[i].thread) {
        self->workers[i].self = self;
        self->workers[i].tid = i;
        self->workers[i].thread = g_thread_new ("qtrle-band", band_worker_main, &self->workers[i]);
      }
    g_mutex_lock (&self->lock);
    self->cur = a;
    self->active_jobs = a->nt - 1;
    self->job_gen++;
    g_cond_broadcast (&self->cond_work);
    g_mutex_unlock (&self->lock);
  }
  do_band (a, 0);
  if (a->nt > 1) {
    g_mutex_lock (&self->lock);
    while (self->active_jobs > 0)
      g_cond_wait (&self->cond_done, &self->lock);
    g_mutex_unlock (&self->lock);
  }
}

static gboolean
peer_accepts_format (GstPad * srcpad, GstCaps * peer, const gchar * fmt)
{
  (void) srcpad;
  GstCaps *c = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, fmt, NULL);
  gboolean ok = gst_caps_can_intersect (peer, c);
  gst_caps_unref (c);
  return ok;
}

static void canvases_drop (CutepiQtrleDec * self);

static gboolean
q_set_format (GstVideoDecoder * dec, GstVideoCodecState * state)
{
  CutepiQtrleDec *self = (CutepiQtrleDec *) dec;
  const GstStructure *st = gst_caps_get_structure (state->caps, 0);
  gint depth = 0;
  if (!gst_structure_get_int (st, "depth", &depth) || (depth != 24 && depth != 32)) {
    GST_ELEMENT_ERROR (self, STREAM, FORMAT, ("unsupported QuickTime RLE depth %d", depth), (NULL));
    return FALSE;
  }

  gint w = GST_VIDEO_INFO_WIDTH (&state->info);
  gint h = GST_VIDEO_INFO_HEIGHT (&state->info);
  if (w <= 0 || h <= 0) {
    if (!gst_structure_get_int (st, "width", &w) || !gst_structure_get_int (st, "height", &h) ||
        w <= 0 || h <= 0)
      return FALSE;
  }

  /* The size comes from the file, and there are five pictures in memory: refuse more than 32 megapixels. */
  if ((guint64) w * h > (32u << 20)) {
    GST_ELEMENT_ERROR (self, STREAM, FORMAT, ("picture too large: %dx%d", w, h), (NULL));
    return FALSE;
  }

  GstVideoFormat out_fmt = GST_VIDEO_FORMAT_ARGB;
  gint swizzle = SWIZZLE_NONE;
  if (depth == 24) {
    out_fmt = GST_VIDEO_FORMAT_RGB;
    swizzle = SWIZZLE_NONE;
  } else {
    GstCaps *peer = gst_pad_peer_query_caps (GST_VIDEO_DECODER_SRC_PAD (dec), NULL);
    if (peer) {
      if (peer_accepts_format (GST_VIDEO_DECODER_SRC_PAD (dec), peer, "ARGB")) {
        out_fmt = GST_VIDEO_FORMAT_ARGB;
        swizzle = SWIZZLE_NONE;
      } else if (peer_accepts_format (GST_VIDEO_DECODER_SRC_PAD (dec), peer, "RGBA")) {
        out_fmt = GST_VIDEO_FORMAT_RGBA;
        swizzle = SWIZZLE_RGBA;
      } else if (peer_accepts_format (GST_VIDEO_DECODER_SRC_PAD (dec), peer, "BGRA")) {
        out_fmt = GST_VIDEO_FORMAT_BGRA;
        swizzle = SWIZZLE_BGRA;
      }
      gst_caps_unref (peer);
    }
  }

  gboolean changed = (!self->out_state || self->depth != depth || self->swizzle != swizzle ||
      GST_VIDEO_INFO_WIDTH (&self->out_state->info) != w ||
      GST_VIDEO_INFO_HEIGHT (&self->out_state->info) != h ||
      GST_VIDEO_INFO_FORMAT (&self->out_state->info) != out_fmt);

  self->depth = depth;
  self->swizzle = swizzle;

  if (self->input_state) gst_video_codec_state_unref (self->input_state);
  self->input_state = gst_video_codec_state_ref (state);

  if (changed) canvases_drop (self);
  /* the same size too: the frame rate or the pixel shape may be new */
  if (self->out_state) gst_video_codec_state_unref (self->out_state);
  self->out_state = gst_video_decoder_set_output_state (dec, out_fmt, (guint) w, (guint) h, state);
  if (!self->out_state) return FALSE;
  if (!gst_video_decoder_negotiate (dec)) {
    gst_video_codec_state_unref (self->out_state);
    self->out_state = NULL;
    return FALSE;
  }
  return TRUE;
}

/* A new stream without a flush (gapless playlists) must not build on the last one's picture. */
static gboolean
q_sink_event (GstVideoDecoder * dec, GstEvent * ev)
{
  if (GST_EVENT_TYPE (ev) == GST_EVENT_STREAM_START) canvases_drop ((CutepiQtrleDec *) dec);
  return GST_VIDEO_DECODER_CLASS (cutepi_qtrle_dec_parent_class)->sink_event (dec, ev);
}

static gboolean
q_decide_allocation (GstVideoDecoder * dec, GstQuery * q)
{
  CutepiQtrleDec *self = (CutepiQtrleDec *) dec;
  GstCaps *caps = NULL;
  guint min = 0, max = 0, size = 0;
  GstBufferPool *pool = NULL;
  gboolean have_pool = gst_query_get_n_allocation_pools (q) > 0;
  gboolean replace = FALSE;

  gst_query_parse_allocation (q, &caps, NULL);
  if (have_pool)
    gst_query_parse_nth_allocation_pool (q, 0, &pool, &size, &min, &max);

  if (self->out_state && size < GST_VIDEO_INFO_SIZE (&self->out_state->info))
    size = (guint) GST_VIDEO_INFO_SIZE (&self->out_state->info);

  if (!pool || (max != 0 && max < MAX (min, 4) + N_CANVAS)) {
    if (pool) gst_object_unref (pool);
    pool = gst_video_buffer_pool_new ();
    min = 3;
    max = 0;
    replace = TRUE;
  } else if (min < 3) {
    min = 3;
    replace = TRUE;
  }

  if (replace && pool) {
    GstStructure *cfg = gst_buffer_pool_get_config (pool);
    gst_buffer_pool_config_set_params (cfg, caps, size, min, max);
    cutepi_align_config (cfg);
    if (gst_query_find_allocation_meta (q, GST_VIDEO_META_API_TYPE, NULL))
      gst_buffer_pool_config_add_option (cfg, GST_BUFFER_POOL_OPTION_VIDEO_META);
    gst_buffer_pool_set_config (pool, cfg);
    if (have_pool)
      gst_query_set_nth_allocation_pool (q, 0, pool, size, min, max);
    else
      gst_query_add_allocation_pool (q, pool, size, min, max);
  }
  if (pool) gst_object_unref (pool);

  cutepi_align_query (q);
  return GST_VIDEO_DECODER_CLASS (cutepi_qtrle_dec_parent_class)->decide_allocation (dec, q);
}

static GstFlowReturn
q_handle_frame (GstVideoDecoder * dec, GstVideoCodecFrame * frame)
{
  CutepiQtrleDec *self = (CutepiQtrleDec *) dec;
  if (!self->out_state) {
    gst_video_decoder_release_frame (dec, frame);
    return GST_FLOW_NOT_NEGOTIATED;
  }

  GstMapInfo im;
  if (!gst_buffer_map (frame->input_buffer, &im, GST_MAP_READ)) {
    gst_video_decoder_release_frame (dec, frame);
    return GST_FLOW_ERROR;
  }

  int w = GST_VIDEO_INFO_WIDTH (&self->out_state->info);
  int h = GST_VIDEO_INFO_HEIGHT (&self->out_state->info);
  int bpp = self->depth == 32 ? 4 : 3;

  GstBuffer *out = NULL;
  GstVideoFrame df;
  guint64 n = ++self->serial, from = 0;
  int newest = -1, slot = 0;
  const int nt = h >= 480 ? self->n_threads : 1;
  Packet *cur = &self->packets[n % N_PACKETS];
  gst_buffer_replace (&cur->buf, frame->input_buffer);
  qtrle_scan (im.data, im.size, h, bpp, nt, cur);

  for (int i = 0, best = -1; i < N_CANVAS; i++) {
    GstBuffer *b = self->canvas[i].buf;
    guint64 have = self->canvas[i].serial;
    if (!b) continue;
    if (newest < 0 || have > self->canvas[newest].serial) newest = i;
    if (n - have > N_PACKETS || (best >= 0 && have < self->canvas[best].serial) || GST_MINI_OBJECT_REFCOUNT_VALUE (b) != 1 ||
        !gst_buffer_is_all_memory_writable (b)) continue;
    gsize bytes = 0;            /* more to replay than one copy would cost? */
    gboolean missing = FALSE;
    for (guint64 k = have + 1; k <= n; k++) {
      GstBuffer *pb = self->packets[k % N_PACKETS].buf;
      if (!pb) { missing = TRUE; break; }
      bytes += gst_buffer_get_size (pb);
    }
    if (missing || (n - have > 1 && bytes > (gsize) w * h * bpp / 2)) continue;
    best = slot = i;
    from = have;
    out = b;
  }
  if (out) {
    self->canvas[slot].buf = NULL;
    GST_BUFFER_FLAGS (out) = 0;
    GST_BUFFER_OFFSET (out) = GST_BUFFER_OFFSET_END (out) = GST_BUFFER_OFFSET_NONE;
  } else {
    out = gst_video_decoder_allocate_output_buffer (dec);
    for (int i = 0; i < N_CANVAS; i++)  /* the slot to give up: an empty one, or the oldest */
      if (!self->canvas[i].buf) { slot = i; break; }
      else if (self->canvas[i].serial < self->canvas[slot].serial) slot = i;
  }
  if (!out || !gst_video_frame_map (&df, &self->out_state->info, out, GST_MAP_READWRITE)) {
    gst_clear_buffer (&out);
    gst_buffer_unmap (frame->input_buffer, &im);
    gst_video_decoder_release_frame (dec, frame);
    return GST_FLOW_ERROR;
  }
  BandArgs a = { .dst = GST_VIDEO_FRAME_PLANE_DATA (&df, 0), .dstride = GST_VIDEO_FRAME_PLANE_STRIDE (&df, 0),
    .w = w, .h = h, .bpp = bpp, .swizzle = self->swizzle, .nt = nt };
  GstVideoFrame sf;
  GstMapInfo old[N_PACKETS];
  if (!from) {
    if (newest >= 0 && gst_video_frame_map (&sf, &self->out_state->info, self->canvas[newest].buf, GST_MAP_READ)) {
      a.src = GST_VIDEO_FRAME_PLANE_DATA (&sf, 0);
      a.sstride = GST_VIDEO_FRAME_PLANE_STRIDE (&sf, 0);
    } else
      a.clear = TRUE;
    from = n - 1;
  }
  int n_old = 0;
  for (guint64 k = from + 1; k < n; k++) {
    const Packet *pk = &self->packets[k % N_PACKETS];
    if (!gst_buffer_map (pk->buf, &old[n_old], GST_MAP_READ)) continue;
    a.in[a.n].data = old[n_old].data;
    a.in[a.n].size = old[n_old++].size;
    a.in[a.n++].pk = pk;
  }
  a.in[a.n].data = im.data;
  a.in[a.n].size = im.size;
  a.in[a.n++].pk = cur;
  do_bands (self, &a);
  for (int i = 0; i < n_old; i++) gst_buffer_unmap (a.in[i].pk->buf, &old[i]);
  if (a.src) gst_video_frame_unmap (&sf);

  gst_video_frame_unmap (&df);
  gst_buffer_unmap (frame->input_buffer, &im);

  /* Drop old cached packets once their combined size exceeds half a picture (they would never be replayed). */
  gsize kept = 0, limit = (gsize) w * h * bpp / 2;
  for (int back = 0; back < N_PACKETS && n >= (guint64) back; back++) {
    Packet *pk = &self->packets[(n - back) % N_PACKETS];
    if (!pk->buf) continue;
    gsize sz = gst_buffer_get_size (pk->buf);
    if (kept + sz > limit)
      gst_clear_buffer (&pk->buf);
    else
      kept += sz;
  }

  gst_buffer_replace (&self->canvas[slot].buf, out);
  self->canvas[slot].serial = n;
  frame->output_buffer = out;
  return gst_video_decoder_finish_frame (dec, frame);
}

static void
canvases_drop (CutepiQtrleDec * self)
{
  for (int i = 0; i < N_CANVAS; i++) gst_clear_buffer (&self->canvas[i].buf);
  for (int i = 0; i < N_PACKETS; i++) gst_clear_buffer (&self->packets[i].buf);
}

static gboolean
q_flush (GstVideoDecoder * dec)
{
  CutepiQtrleDec *self = (CutepiQtrleDec *) dec;
  canvases_drop (self);
  return TRUE;
}

static gboolean
q_stop (GstVideoDecoder * dec)
{
  CutepiQtrleDec *self = (CutepiQtrleDec *) dec;
  canvases_drop (self);
  band_workers_stop (self);
  if (self->input_state) {
    gst_video_codec_state_unref (self->input_state);
    self->input_state = NULL;
  }
  if (self->out_state) {
    gst_video_codec_state_unref (self->out_state);
    self->out_state = NULL;
  }
  self->depth = 0;
  self->swizzle = SWIZZLE_NONE;
  return TRUE;
}

static void
q_finalize (GObject * o)
{
  CutepiQtrleDec *self = (CutepiQtrleDec *) o;
  canvases_drop (self);
  band_workers_stop (self);
  g_mutex_clear (&self->lock);
  g_cond_clear (&self->cond_work);
  g_cond_clear (&self->cond_done);
  G_OBJECT_CLASS (cutepi_qtrle_dec_parent_class)->finalize (o);
}

static void
cutepi_qtrle_dec_class_init (CutepiQtrleDecClass * k)
{
  GObjectClass *ok = G_OBJECT_CLASS (k);
  GstElementClass *ek = GST_ELEMENT_CLASS (k);
  GstVideoDecoderClass *vk = GST_VIDEO_DECODER_CLASS (k);

  ok->finalize = q_finalize;
  gst_element_class_add_static_pad_template (ek, &sink_tmpl);
  gst_element_class_add_static_pad_template (ek, &src_tmpl);
  gst_element_class_set_static_metadata (ek, "Fast QuickTime RLE decoder", "Codec/Decoder/Video",
      "Copy-on-write, SIMD-accelerated QuickTime Animation (qtrle) decoder with direct RGBA output", "CuTePi");

  vk->set_format = q_set_format;
  vk->sink_event = q_sink_event;
  vk->decide_allocation = q_decide_allocation;
  vk->handle_frame = q_handle_frame;
  vk->flush = q_flush;
  vk->stop = q_stop;
}

static void
cutepi_qtrle_dec_init (CutepiQtrleDec * self)
{
  self->n_threads = CLAMP ((gint) g_get_num_processors (), 1, MAX_THREADS);
  g_mutex_init (&self->lock);
  g_cond_init (&self->cond_work);
  g_cond_init (&self->cond_done);
  gst_video_decoder_set_packetized (GST_VIDEO_DECODER (self), TRUE);
}

static gboolean
plugin_init (GstPlugin * p)
{
  GST_DEBUG_CATEGORY_INIT (qtrledec_debug, "cutepiqtrledec", 0, "cutepiqtrledec");
  return gst_element_register (p, "cutepiqtrledec", GST_RANK_PRIMARY + 1, cutepi_qtrle_dec_get_type ());
}

#ifndef PACKAGE
#define PACKAGE "cutepiqtrledec"
#endif
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepiqtrledec, "Fast QuickTime RLE decoder",
    plugin_init, "1.0", "LGPL", "raspberry-pi-video-codec-performance",
    "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")

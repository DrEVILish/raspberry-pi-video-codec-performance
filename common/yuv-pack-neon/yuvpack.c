/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepiyuvpack: 10/12-bit & 4:2:2 YUV -> I420 and ARGB/BGRA/ABGR/A420 -> RGBA packer,
 * in one NEON / AVX2 / SSSE3 / SSE2 pass.
 *
 * Packs 10/12-bit 4:2:0/4:2:2/4:4:4 and 8-bit 4:2:2 frames to 8-bit I420 with rounding,
 * saturating shift-and-narrow and chroma box-averaging, plus multi-band ARGB/BGRA/ABGR -> RGBA
 * swizzle and colorimetry-aware A420 -> RGBA conversion. Any other format passes through. */
#include <gst/gst.h>
#include <gst/base/gstbasetransform.h>
#include <gst/video/video.h>
#include "../aligned_pool.h"
#include <math.h>
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#define MAX_PACK_THREADS 4

typedef struct _CutepiYuvPack CutepiYuvPack;

typedef struct {
  CutepiYuvPack *self;
  int tid;
  GThread *thread;
} PackWorker;

typedef enum {
  PACK_MODE_PASS = 0,
  PACK_MODE_YUV_TO_I420,
  PACK_MODE_RGB_SWIZZLE,
  PACK_MODE_A420_TO_RGBA,
  PACK_MODE_A444_TO_RGBA,
} PackMode;

typedef struct {
  int16_t cy, crv, cgu, cgv, cbu;
  int16_t y_off;
} A420Coeffs;

typedef struct {
  const GstVideoFrame *s;
  GstVideoFrame *d;
  PackMode mode;
  GstVideoFormat in_fmt;
  int w, h, cw, chh;
  int shift; /* 0 (8-bit Y42B), 2 (10-bit), 4 (12-bit) */
  int ch_sub; /* 0 = 4:2:0, 1 = 4:2:2, 2 = 4:4:4 */
  A420Coeffs a420;
} PackArgs;

struct _CutepiYuvPack {
  GstBaseTransform parent;
  GstVideoInfo in, out;
  PackMode mode;
  A420Coeffs a420;
  gint n_threads;
  PackWorker workers[MAX_PACK_THREADS];
  GMutex lock;
  GCond cond_work, cond_done;
  const PackArgs *cur_args;
  guint job_gen;
  int active_jobs;
  gboolean quit;
};
typedef struct { GstBaseTransformClass parent; } CutepiYuvPackClass;
GType cutepi_yuv_pack_get_type (void);
G_DEFINE_TYPE (CutepiYuvPack, cutepi_yuv_pack, GST_TYPE_BASE_TRANSFORM);

#define PACKED_FORMATS "{ I420_10LE, I422_10LE, Y42B, Y444_10LE, Y444_12LE }"
#define RGB_SWIZZLE_FORMATS "{ ARGB, BGRA, ABGR }"
#define ALPHA_YUV_FORMATS "{ A420, A444_10LE, A444_12LE }"
static GstStaticPadTemplate sink_tmpl = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw(ANY)"));
static GstStaticPadTemplate src_tmpl = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw(ANY)"));

static gboolean
is_packed (const gchar * f)
{
  return f && (!strcmp (f, "I420_10LE") || !strcmp (f, "I422_10LE") || !strcmp (f, "Y42B") ||
      !strcmp (f, "Y444_10LE") || !strcmp (f, "Y444_12LE"));
}

static gboolean
is_rgb_swizzle (const gchar * f)
{
  return f && (!strcmp (f, "ARGB") || !strcmp (f, "BGRA") || !strcmp (f, "ABGR"));
}

static gboolean
is_alpha_yuv (const gchar * f)
{
  return f && (!strcmp (f, "A420") || !strcmp (f, "A444_10LE") || !strcmp (f, "A444_12LE"));
}

static GstCaps *
p_transform_caps (GstBaseTransform * bt, GstPadDirection dir, GstCaps * caps, GstCaps * filter)
{
  (void) bt;
  GstCaps *out = gst_caps_new_empty ();
  for (guint i = 0; i < gst_caps_get_size (caps); i++) {
    GstStructure *s = gst_caps_get_structure (caps, i);
    GstCapsFeatures *f = gst_caps_get_features (caps, i);
    gst_caps_append_structure_full (out, gst_structure_copy (s), f ? gst_caps_features_copy (f) : NULL);
    if (f && !gst_caps_features_is_equal (f, GST_CAPS_FEATURES_MEMORY_SYSTEM_MEMORY))
      continue;
    const GValue *fv = gst_structure_get_value (s, "format");
    gboolean any = !fv;
    gboolean packed = FALSE, i420 = FALSE, rgb_swiz = FALSE, a420 = FALSE, rgba = FALSE;
    if (fv && G_VALUE_HOLDS_STRING (fv)) {
      const gchar *n = g_value_get_string (fv);
      packed = is_packed (n);
      i420 = !strcmp (n, "I420");
      rgb_swiz = is_rgb_swizzle (n);
      a420 = is_alpha_yuv (n);
      rgba = !strcmp (n, "RGBA");
    } else if (fv && GST_VALUE_HOLDS_LIST (fv)) {
      for (guint k = 0; k < gst_value_list_get_size (fv); k++) {
        const gchar *n = g_value_get_string (gst_value_list_get_value (fv, k));
        packed |= is_packed (n);
        i420 |= !strcmp (n, "I420");
        rgb_swiz |= is_rgb_swizzle (n);
        a420 |= is_alpha_yuv (n);
        rgba |= !strcmp (n, "RGBA");
      }
    }
    if (dir == GST_PAD_SINK) {
      if (packed || any) {
        GstStructure *t = gst_structure_copy (s);
        gst_structure_set (t, "format", G_TYPE_STRING, "I420", NULL);
        gst_caps_append_structure (out, t);
      }
      if (rgb_swiz || any) {
        GstStructure *t = gst_structure_copy (s);
        gst_structure_set (t, "format", G_TYPE_STRING, "RGBA", NULL);
        gst_caps_append_structure (out, t);
      }
      if (a420 || any) {
        GstStructure *t = gst_structure_copy (s);
        gst_structure_remove_fields (t, "colorimetry", "chroma-site", NULL);
        gst_structure_set (t, "format", G_TYPE_STRING, "RGBA", NULL);
        gst_caps_append_structure (out, t);
      }
    } else if (dir == GST_PAD_SRC) {
      if (i420 || any) {
        GstStructure *t = gst_structure_copy (s);
        GValue l = G_VALUE_INIT;
        g_value_init (&l, GST_TYPE_LIST);
        gst_value_deserialize (&l, PACKED_FORMATS);
        gst_structure_set_value (t, "format", &l);
        g_value_unset (&l);
        gst_caps_append_structure (out, t);
      }
      if (rgba || any) {
        GstStructure *t = gst_structure_copy (s);
        GValue l = G_VALUE_INIT;
        g_value_init (&l, GST_TYPE_LIST);
        gst_value_deserialize (&l, RGB_SWIZZLE_FORMATS);
        gst_structure_set_value (t, "format", &l);
        g_value_unset (&l);
        gst_caps_append_structure (out, t);

        GstStructure *ta = gst_structure_copy (s);
        gst_structure_remove_fields (ta, "colorimetry", "chroma-site", NULL);
        g_value_init (&l, GST_TYPE_LIST);
        gst_value_deserialize (&l, ALPHA_YUV_FORMATS);
        gst_structure_set_value (ta, "format", &l);
        g_value_unset (&l);
        gst_caps_append_structure (out, ta);
      }
    }
  }
  out = gst_caps_simplify (out);
  if (filter) {
    GstCaps *t = gst_caps_intersect_full (filter, out, GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref (out);
    out = t;
  }
  return out;
}

static GstCaps *
p_fixate_caps (GstBaseTransform * bt, GstPadDirection dir, GstCaps * caps, GstCaps * othercaps)
{
  (void) bt;
  othercaps = gst_caps_make_writable (othercaps);
  if (dir == GST_PAD_SINK) {
    const gchar *f = gst_structure_get_string (gst_caps_get_structure (caps, 0), "format");
    if (is_packed (f)) {
      GstCaps *want = gst_caps_from_string ("video/x-raw, format=(string)I420");
      GstCaps *t = gst_caps_intersect_full (othercaps, want, GST_CAPS_INTERSECT_FIRST);
      gst_caps_unref (want);
      if (!gst_caps_is_empty (t)) {
        gst_caps_unref (othercaps);
        othercaps = t;
      } else
        gst_caps_unref (t);
    }
  }
  return gst_caps_fixate (othercaps);
}

static void
compute_a420_coeffs (A420Coeffs * out, const GstVideoColorimetry * c, gint h)
{
  gboolean full = (c->range == GST_VIDEO_COLOR_RANGE_0_255);
  GstVideoColorMatrix mat = c->matrix;
  if (mat == GST_VIDEO_COLOR_MATRIX_UNKNOWN)
    mat = (h >= 720) ? GST_VIDEO_COLOR_MATRIX_BT709 : GST_VIDEO_COLOR_MATRIX_BT601;

  gdouble Kr = 0.299, Kb = 0.114;
  if (!gst_video_color_matrix_get_Kr_Kb (mat, &Kr, &Kb)) {
    Kr = 0.299;
    Kb = 0.114;
  }
  gdouble Kg = 1.0 - Kr - Kb;
  gdouble y_scale = full ? 1.0 : (255.0 / 219.0);
  gdouble uv_scale = full ? 1.0 : (255.0 / 224.0);

  out->y_off = full ? 0 : 16;
  out->cy = (int16_t) lrint (y_scale * 8192.0);
  out->crv = (int16_t) lrint (2.0 * (1.0 - Kr) * uv_scale * 8192.0);
  out->cgu = (int16_t) lrint (-2.0 * Kb * (1.0 - Kb) / Kg * uv_scale * 8192.0);
  out->cgv = (int16_t) lrint (-2.0 * Kr * (1.0 - Kr) / Kg * uv_scale * 8192.0);
  out->cbu = (int16_t) lrint (2.0 * (1.0 - Kb) * uv_scale * 8192.0);
}

static gboolean
p_set_caps (GstBaseTransform * bt, GstCaps * incaps, GstCaps * outcaps)
{
  CutepiYuvPack *self = (CutepiYuvPack *) bt;
  if (!gst_video_info_from_caps (&self->in, incaps) || !gst_video_info_from_caps (&self->out, outcaps))
    return FALSE;
  gboolean same = gst_caps_is_equal (incaps, outcaps);
  if (same) {
    self->mode = PACK_MODE_PASS;
    gst_base_transform_set_passthrough (bt, TRUE);
    return TRUE;
  }

  GstVideoFormat in_f = GST_VIDEO_INFO_FORMAT (&self->in);
  GstVideoFormat out_f = GST_VIDEO_INFO_FORMAT (&self->out);
  if (GST_VIDEO_INFO_WIDTH (&self->in) != GST_VIDEO_INFO_WIDTH (&self->out) ||
      GST_VIDEO_INFO_HEIGHT (&self->in) != GST_VIDEO_INFO_HEIGHT (&self->out))
    return FALSE;

  if (out_f == GST_VIDEO_FORMAT_I420 && (in_f == GST_VIDEO_FORMAT_I420_10LE ||
          in_f == GST_VIDEO_FORMAT_I422_10LE || in_f == GST_VIDEO_FORMAT_Y42B ||
          in_f == GST_VIDEO_FORMAT_Y444_10LE || in_f == GST_VIDEO_FORMAT_Y444_12LE)) {
    self->mode = PACK_MODE_YUV_TO_I420;
  } else if (out_f == GST_VIDEO_FORMAT_RGBA && (in_f == GST_VIDEO_FORMAT_ARGB ||
          in_f == GST_VIDEO_FORMAT_BGRA || in_f == GST_VIDEO_FORMAT_ABGR)) {
    self->mode = PACK_MODE_RGB_SWIZZLE;
  } else if (out_f == GST_VIDEO_FORMAT_RGBA && in_f == GST_VIDEO_FORMAT_A420) {
    self->mode = PACK_MODE_A420_TO_RGBA;
    compute_a420_coeffs (&self->a420, &self->in.colorimetry, GST_VIDEO_INFO_HEIGHT (&self->in));
  } else if (out_f == GST_VIDEO_FORMAT_RGBA && (in_f == GST_VIDEO_FORMAT_A444_10LE || in_f == GST_VIDEO_FORMAT_A444_12LE)) {
    self->mode = PACK_MODE_A444_TO_RGBA;
    compute_a420_coeffs (&self->a420, &self->in.colorimetry, GST_VIDEO_INFO_HEIGHT (&self->in));
  } else {
    return FALSE;
  }

  gst_base_transform_set_passthrough (bt, FALSE);
  return TRUE;
}

static gboolean
p_transform_size (GstBaseTransform * bt, GstPadDirection dir, GstCaps * caps,
    gsize size, GstCaps * othercaps, gsize * othersize)
{
  (void) bt; (void) dir; (void) caps; (void) size;
  GstVideoInfo info;
  if (!gst_video_info_from_caps (&info, othercaps))
    return FALSE;
  *othersize = GST_VIDEO_INFO_SIZE (&info);
  return TRUE;
}

static gboolean
p_propose_allocation (GstBaseTransform * bt, GstQuery * decide, GstQuery * q)
{
  gst_query_add_allocation_meta (q, GST_VIDEO_META_API_TYPE, NULL);
  return GST_BASE_TRANSFORM_CLASS (cutepi_yuv_pack_parent_class)->propose_allocation (bt, decide, q);
}

static inline uint8_t
narrow (unsigned v, int shift)
{
  unsigned t = shift ? (v + (1u << (shift - 1))) >> shift : v;
  return t > 255 ? 255 : t;
}

static int
pack_has_avx2 (void)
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

static int
pack_has_ssse3 (void)
{
#if defined(__x86_64__) || defined(__i386__)
  static gsize once;
  static int ssse3 = 0;
  if (g_once_init_enter (&once)) {
    ssse3 = __builtin_cpu_supports ("ssse3") ? 1 : 0;
    g_once_init_leave (&once, 1);
  }
  return ssse3;
#else
  return 0;
#endif
}

#if defined(__x86_64__) || defined(__i386__)
static __attribute__((target("avx2"))) void
row10_avx2 (const uint16_t * s, uint8_t * d, int w)
{
  int x = 0;
  __m256i two = _mm256_set1_epi16 (2);
  for (; x + 32 <= w; x += 32) {
    __m256i v0 = _mm256_srli_epi16 (_mm256_adds_epu16 (_mm256_loadu_si256 ((const __m256i *) (s + x)), two), 2);
    __m256i v1 = _mm256_srli_epi16 (_mm256_adds_epu16 (_mm256_loadu_si256 ((const __m256i *) (s + x + 16)), two), 2);
    __m256i pk = _mm256_permute4x64_epi64 (_mm256_packus_epi16 (v0, v1), 0xD8);
    _mm256_storeu_si256 ((__m256i *) (d + x), pk);
  }
  __m128i two128 = _mm_set1_epi16 (2);
  for (; x + 16 <= w; x += 16) {
    __m128i v0 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x)), two128), 2);
    __m128i v1 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x + 8)), two128), 2);
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_packus_epi16 (v0, v1));
  }
  for (; x < w; x++) d[x] = narrow (s[x], 2);
}

static __attribute__((target("avx2"))) void
row12_avx2 (const uint16_t * s, uint8_t * d, int w)
{
  int x = 0;
  __m256i eight = _mm256_set1_epi16 (8);
  for (; x + 32 <= w; x += 32) {
    __m256i v0 = _mm256_srli_epi16 (_mm256_adds_epu16 (_mm256_loadu_si256 ((const __m256i *) (s + x)), eight), 4);
    __m256i v1 = _mm256_srli_epi16 (_mm256_adds_epu16 (_mm256_loadu_si256 ((const __m256i *) (s + x + 16)), eight), 4);
    __m256i pk = _mm256_permute4x64_epi64 (_mm256_packus_epi16 (v0, v1), 0xD8);
    _mm256_storeu_si256 ((__m256i *) (d + x), pk);
  }
  __m128i eight128 = _mm_set1_epi16 (8);
  for (; x + 16 <= w; x += 16) {
    __m128i v0 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x)), eight128), 4);
    __m128i v1 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x + 8)), eight128), 4);
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_packus_epi16 (v0, v1));
  }
  for (; x < w; x++) d[x] = narrow (s[x], 4);
}

static __attribute__((target("avx2"))) void
row10_avg_avx2 (const uint16_t * a, const uint16_t * b, uint8_t * d, int w)
{
  int x = 0;
  __m256i two = _mm256_set1_epi16 (2);
  for (; x + 32 <= w; x += 32) {
    __m256i m0 = _mm256_avg_epu16 (_mm256_loadu_si256 ((const __m256i *) (a + x)),
        _mm256_loadu_si256 ((const __m256i *) (b + x)));
    __m256i m1 = _mm256_avg_epu16 (_mm256_loadu_si256 ((const __m256i *) (a + x + 16)),
        _mm256_loadu_si256 ((const __m256i *) (b + x + 16)));
    __m256i v0 = _mm256_srli_epi16 (_mm256_adds_epu16 (m0, two), 2);
    __m256i v1 = _mm256_srli_epi16 (_mm256_adds_epu16 (m1, two), 2);
    __m256i pk = _mm256_permute4x64_epi64 (_mm256_packus_epi16 (v0, v1), 0xD8);
    _mm256_storeu_si256 ((__m256i *) (d + x), pk);
  }
  __m128i two128 = _mm_set1_epi16 (2);
  for (; x + 16 <= w; x += 16) {
    __m128i m0 = _mm_avg_epu16 (_mm_loadu_si128 ((const __m128i *) (a + x)), _mm_loadu_si128 ((const __m128i *) (b + x)));
    __m128i m1 = _mm_avg_epu16 (_mm_loadu_si128 ((const __m128i *) (a + x + 8)), _mm_loadu_si128 ((const __m128i *) (b + x + 8)));
    __m128i v0 = _mm_srli_epi16 (_mm_adds_epu16 (m0, two128), 2);
    __m128i v1 = _mm_srli_epi16 (_mm_adds_epu16 (m1, two128), 2);
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_packus_epi16 (v0, v1));
  }
  for (; x < w; x++) d[x] = narrow ((a[x] + b[x] + 1) >> 1, 2);
}

static __attribute__((target("avx2"))) void
row_444_to_420_avx2 (const uint16_t * a, const uint16_t * b, uint8_t * d, int cw, int full_w, int shift)
{
  int n_pairs = full_w / 2;
  int cx = 0;
  int rshift = shift + 2;
  __m256i ones = _mm256_set1_epi16 (1);
  __m256i rnd = _mm256_set1_epi32 (1 << (shift + 1));
  for (; cx + 16 <= n_pairs; cx += 16) {
    int sx = cx * 2;
    __m256i sa0 = _mm256_add_epi32 (
        _mm256_madd_epi16 (_mm256_loadu_si256 ((const __m256i *) (a + sx)), ones),
        _mm256_madd_epi16 (_mm256_loadu_si256 ((const __m256i *) (b + sx)), ones));
    __m256i sa1 = _mm256_add_epi32 (
        _mm256_madd_epi16 (_mm256_loadu_si256 ((const __m256i *) (a + sx + 16)), ones),
        _mm256_madd_epi16 (_mm256_loadu_si256 ((const __m256i *) (b + sx + 16)), ones));
    __m256i s0 = _mm256_srli_epi32 (_mm256_add_epi32 (sa0, rnd), rshift);
    __m256i s1 = _mm256_srli_epi32 (_mm256_add_epi32 (sa1, rnd), rshift);
    __m256i p16 = _mm256_permute4x64_epi64 (_mm256_packus_epi32 (s0, s1), 0xD8);
    __m128i lo = _mm256_castsi256_si128 (p16);
    __m128i hi = _mm256_extracti128_si256 (p16, 1);
    _mm_storeu_si128 ((__m128i *) (d + cx), _mm_packus_epi16 (lo, hi));
  }
  __m128i ones128 = _mm_set1_epi16 (1);
  __m128i rnd128 = _mm_set1_epi32 (1 << (shift + 1));
  for (; cx + 8 <= n_pairs; cx += 8) {
    int sx = cx * 2;
    __m128i sa0 = _mm_add_epi32 (
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (a + sx)), ones128),
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (b + sx)), ones128));
    __m128i sa1 = _mm_add_epi32 (
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (a + sx + 8)), ones128),
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (b + sx + 8)), ones128));
    __m128i s0 = _mm_srli_epi32 (_mm_add_epi32 (sa0, rnd128), rshift);
    __m128i s1 = _mm_srli_epi32 (_mm_add_epi32 (sa1, rnd128), rshift);
    _mm_storel_epi64 ((__m128i *) (d + cx), _mm_packus_epi16 (_mm_packs_epi32 (s0, s1), _mm_setzero_si128 ()));
  }
  for (; cx < cw; cx++) {
    int x0 = cx * 2;
    int x1 = x0 + 1 < full_w ? x0 + 1 : full_w - 1;
    unsigned sum = (unsigned) a[x0] + a[x1] + b[x0] + b[x1];
    d[cx] = narrow (sum, rshift);
  }
}

static __attribute__((target("avx2"))) void
row8_avg_avx2 (const uint8_t * a, const uint8_t * b, uint8_t * d, int w)
{
  int x = 0;
  for (; x + 32 <= w; x += 32) {
    __m256i va = _mm256_loadu_si256 ((const __m256i *) (a + x));
    __m256i vb = _mm256_loadu_si256 ((const __m256i *) (b + x));
    _mm256_storeu_si256 ((__m256i *) (d + x), _mm256_avg_epu8 (va, vb));
  }
  for (; x + 16 <= w; x += 16) {
    __m128i va = _mm_loadu_si128 ((const __m128i *) (a + x));
    __m128i vb = _mm_loadu_si128 ((const __m128i *) (b + x));
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_avg_epu8 (va, vb));
  }
  for (; x < w; x++) d[x] = (uint8_t) ((a[x] + b[x] + 1) >> 1);
}

static __attribute__((target("avx2"))) void
swizzle_rgba_avx2 (const uint8_t * s, uint8_t * d, int w, int i0, int i1, int i2, int i3)
{
  const __m256i m = _mm256_setr_epi8 (
      i0, i1, i2, i3, 4 + i0, 4 + i1, 4 + i2, 4 + i3, 8 + i0, 8 + i1, 8 + i2, 8 + i3, 12 + i0, 12 + i1, 12 + i2, 12 + i3,
      i0, i1, i2, i3, 4 + i0, 4 + i1, 4 + i2, 4 + i3, 8 + i0, 8 + i1, 8 + i2, 8 + i3, 12 + i0, 12 + i1, 12 + i2, 12 + i3);
  int x = 0;
  for (; x + 8 <= w; x += 8) {
    __m256i v = _mm256_loadu_si256 ((const __m256i *) (s + (size_t) x * 4));
    _mm256_storeu_si256 ((__m256i *) (d + (size_t) x * 4), _mm256_shuffle_epi8 (v, m));
  }
  for (; x + 4 <= w; x += 4) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (s + (size_t) x * 4));
    _mm_storeu_si128 ((__m128i *) (d + (size_t) x * 4), _mm_shuffle_epi8 (v, _mm256_castsi256_si128 (m)));
  }
  for (; x < w; x++) {
    const uint8_t *sp = s + (size_t) x * 4;
    uint8_t *dp = d + (size_t) x * 4;
    dp[0] = sp[i0]; dp[1] = sp[i1]; dp[2] = sp[i2]; dp[3] = sp[i3];
  }
}

static __attribute__((target("ssse3"))) void
swizzle_rgba_ssse3 (const uint8_t * s, uint8_t * d, int w, int i0, int i1, int i2, int i3)
{
  const __m128i m = _mm_setr_epi8 (
      i0, i1, i2, i3, 4 + i0, 4 + i1, 4 + i2, 4 + i3, 8 + i0, 8 + i1, 8 + i2, 8 + i3, 12 + i0, 12 + i1, 12 + i2, 12 + i3);
  int x = 0;
  for (; x + 4 <= w; x += 4) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (s + (size_t) x * 4));
    _mm_storeu_si128 ((__m128i *) (d + (size_t) x * 4), _mm_shuffle_epi8 (v, m));
  }
  for (; x < w; x++) {
    const uint8_t *sp = s + (size_t) x * 4;
    uint8_t *dp = d + (size_t) x * 4;
    dp[0] = sp[i0]; dp[1] = sp[i1]; dp[2] = sp[i2]; dp[3] = sp[i3];
  }
}

static __attribute__((target("avx2"))) void
a420_to_rgba_avx2 (const uint8_t * y0, const uint8_t * y1, const uint8_t * u, const uint8_t * v,
    const uint8_t * a0, const uint8_t * a1, uint8_t * d0, uint8_t * d1, int w, const A420Coeffs * c)
{
  const int even_w = w & ~1;
  int x = 0;
  const __m128i zero128 = _mm_setzero_si128 ();
  const __m128i c128 = _mm_set1_epi16 (128);
  const __m128i v_crv = _mm_set1_epi16 (c->crv);
  const __m128i v_cgu = _mm_set1_epi16 (c->cgu);
  const __m128i v_cgv = _mm_set1_epi16 (c->cgv);
  const __m128i v_cbu = _mm_set1_epi16 (c->cbu);
  const __m256i vyoff = _mm256_set1_epi16 (c->y_off);
  const __m256i vcy = _mm256_set1_epi16 (c->cy);
  const __m256i vnine = _mm256_set1_epi16 (9);

  for (; x + 16 <= even_w; x += 16) {
    int cx = x >> 1;
    __m128i u8 = _mm_loadl_epi64 ((const __m128i *) (u + cx));
    __m128i v8 = _mm_loadl_epi64 ((const __m128i *) (v + cx));
    __m128i us = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (u8, zero128), c128), 7);
    __m128i vs = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (v8, zero128), c128), 7);
    __m128i rv8 = _mm_mulhi_epi16 (vs, v_crv);
    __m128i guv8 = _mm_add_epi16 (_mm_mulhi_epi16 (us, v_cgu), _mm_mulhi_epi16 (vs, v_cgv));
    __m128i bu8 = _mm_mulhi_epi16 (us, v_cbu);

    __m256i rv16 = _mm256_inserti128_si256 (_mm256_castsi128_si256 (_mm_unpacklo_epi16 (rv8, rv8)),
        _mm_unpackhi_epi16 (rv8, rv8), 1);
    __m256i guv16 = _mm256_inserti128_si256 (_mm256_castsi128_si256 (_mm_unpacklo_epi16 (guv8, guv8)),
        _mm_unpackhi_epi16 (guv8, guv8), 1);
    __m256i bu16 = _mm256_inserti128_si256 (_mm256_castsi128_si256 (_mm_unpacklo_epi16 (bu8, bu8)),
        _mm_unpackhi_epi16 (bu8, bu8), 1);

#define A420_ROW_AVX2(yp, ap, dp) do { \
    __m256i ys = _mm256_slli_epi16 (_mm256_sub_epi16 (_mm256_cvtepu8_epi16 (_mm_loadu_si128 ((const __m128i *) ((yp) + x))), vyoff), 7); \
    __m256i yv = _mm256_mulhi_epi16 (ys, vcy); \
    __m256i r16 = _mm256_srai_epi16 (_mm256_add_epi16 (_mm256_add_epi16 (yv, rv16), vnine), 4); \
    __m256i g16 = _mm256_srai_epi16 (_mm256_add_epi16 (_mm256_add_epi16 (yv, guv16), vnine), 4); \
    __m256i b16 = _mm256_srai_epi16 (_mm256_add_epi16 (_mm256_add_epi16 (yv, bu16), vnine), 4); \
    __m128i r8 = _mm_packus_epi16 (_mm256_castsi256_si128 (r16), _mm256_extracti128_si256 (r16, 1)); \
    __m128i g8 = _mm_packus_epi16 (_mm256_castsi256_si128 (g16), _mm256_extracti128_si256 (g16, 1)); \
    __m128i b8 = _mm_packus_epi16 (_mm256_castsi256_si128 (b16), _mm256_extracti128_si256 (b16, 1)); \
    __m128i a8 = _mm_loadu_si128 ((const __m128i *) ((ap) + x)); \
    __m128i rg0 = _mm_unpacklo_epi8 (r8, g8), rg1 = _mm_unpackhi_epi8 (r8, g8); \
    __m128i ba0 = _mm_unpacklo_epi8 (b8, a8), ba1 = _mm_unpackhi_epi8 (b8, a8); \
    __m128i outp = _mm_unpacklo_epi16 (rg0, ba0); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4), outp); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4 + 16), _mm_unpackhi_epi16 (rg0, ba0)); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4 + 32), _mm_unpacklo_epi16 (rg1, ba1)); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4 + 48), _mm_unpackhi_epi16 (rg1, ba1)); \
  } while (0)

    A420_ROW_AVX2 (y0, a0, d0);
    if (y1)
      A420_ROW_AVX2 (y1, a1, d1);
#undef A420_ROW_AVX2
  }

  const __m128i vyoff128 = _mm256_castsi256_si128 (vyoff);
  const __m128i vcy128 = _mm256_castsi256_si128 (vcy);
  const __m128i vnine128 = _mm256_castsi256_si128 (vnine);
  for (; x + 8 <= even_w; x += 8) {
    int cx = x >> 1;
    uint32_t u32, v32;
    memcpy (&u32, u + cx, 4);
    memcpy (&v32, v + cx, 4);
    __m128i us = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) u32), zero128), c128), 7);
    __m128i vs = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) v32), zero128), c128), 7);
    __m128i rv4 = _mm_mulhi_epi16 (vs, v_crv);
    __m128i guv4 = _mm_add_epi16 (_mm_mulhi_epi16 (us, v_cgu), _mm_mulhi_epi16 (vs, v_cgv));
    __m128i bu4 = _mm_mulhi_epi16 (us, v_cbu);
    __m128i rv8 = _mm_unpacklo_epi16 (rv4, rv4);
    __m128i guv8 = _mm_unpacklo_epi16 (guv4, guv4);
    __m128i bu8 = _mm_unpacklo_epi16 (bu4, bu4);

#define A420_ROW_SSE2(yp, ap, dp) do { \
    __m128i ys = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (_mm_loadl_epi64 ((const __m128i *) ((yp) + x)), zero128), vyoff128), 7); \
    __m128i yv = _mm_mulhi_epi16 (ys, vcy128); \
    __m128i r16 = _mm_srai_epi16 (_mm_add_epi16 (_mm_add_epi16 (yv, rv8), vnine128), 4); \
    __m128i g16 = _mm_srai_epi16 (_mm_add_epi16 (_mm_add_epi16 (yv, guv8), vnine128), 4); \
    __m128i b16 = _mm_srai_epi16 (_mm_add_epi16 (_mm_add_epi16 (yv, bu8), vnine128), 4); \
    __m128i r8 = _mm_packus_epi16 (r16, zero128); \
    __m128i g8 = _mm_packus_epi16 (g16, zero128); \
    __m128i b8 = _mm_packus_epi16 (b16, zero128); \
    __m128i a8 = _mm_loadl_epi64 ((const __m128i *) ((ap) + x)); \
    __m128i rg = _mm_unpacklo_epi8 (r8, g8); \
    __m128i ba = _mm_unpacklo_epi8 (b8, a8); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4), _mm_unpacklo_epi16 (rg, ba)); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4 + 16), _mm_unpackhi_epi16 (rg, ba)); \
  } while (0)

    A420_ROW_SSE2 (y0, a0, d0);
    if (y1)
      A420_ROW_SSE2 (y1, a1, d1);
#undef A420_ROW_SSE2
  }

  for (; x < w; x++) {
    int cx = x >> 1;
    int16_t us = (int16_t) (((int) u[cx] - 128) << 7);
    int16_t vs = (int16_t) (((int) v[cx] - 128) << 7);
    int16_t rv = (int16_t) (((int32_t) vs * c->crv) >> 16);
    int16_t guv = (int16_t) ((((int32_t) us * c->cgu) >> 16) + (((int32_t) vs * c->cgv) >> 16));
    int16_t bu = (int16_t) (((int32_t) us * c->cbu) >> 16);
    int ys0 = ((int) y0[x] - c->y_off) << 7;
    int yv0 = (ys0 * c->cy) >> 16;
    int r0 = (yv0 + rv + 9) >> 4, g0 = (yv0 + guv + 9) >> 4, b0 = (yv0 + bu + 9) >> 4;
    d0[x * 4 + 0] = (uint8_t) (r0 < 0 ? 0 : (r0 > 255 ? 255 : r0));
    d0[x * 4 + 1] = (uint8_t) (g0 < 0 ? 0 : (g0 > 255 ? 255 : g0));
    d0[x * 4 + 2] = (uint8_t) (b0 < 0 ? 0 : (b0 > 255 ? 255 : b0));
    d0[x * 4 + 3] = a0[x];
    if (y1) {
      int ys1 = ((int) y1[x] - c->y_off) << 7;
      int yv1 = (ys1 * c->cy) >> 16;
      int r1 = (yv1 + rv + 9) >> 4, g1 = (yv1 + guv + 9) >> 4, b1 = (yv1 + bu + 9) >> 4;
      d1[x * 4 + 0] = (uint8_t) (r1 < 0 ? 0 : (r1 > 255 ? 255 : r1));
      d1[x * 4 + 1] = (uint8_t) (g1 < 0 ? 0 : (g1 > 255 ? 255 : g1));
      d1[x * 4 + 2] = (uint8_t) (b1 < 0 ? 0 : (b1 > 255 ? 255 : b1));
      d1[x * 4 + 3] = a1[x];
    }
  }
}
#endif

static void
row10 (const uint16_t * s, uint8_t * d, int w)
{
#if defined(__x86_64__) || defined(__i386__)
  if (pack_has_avx2 ()) { row10_avx2 (s, d, w); return; }
  int x = 0;
  __m128i two = _mm_set1_epi16 (2);
  for (; x + 16 <= w; x += 16) {
    __m128i v0 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x)), two), 2);
    __m128i v1 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x + 8)), two), 2);
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_packus_epi16 (v0, v1));
  }
  for (; x < w; x++) d[x] = narrow (s[x], 2);
#elif defined(__ARM_NEON)
  int x = 0;
  for (; x + 32 <= w; x += 32) {
    uint8x16_t o0 = vcombine_u8 (vqrshrn_n_u16 (vld1q_u16 (s + x), 2), vqrshrn_n_u16 (vld1q_u16 (s + x + 8), 2));
    uint8x16_t o1 = vcombine_u8 (vqrshrn_n_u16 (vld1q_u16 (s + x + 16), 2), vqrshrn_n_u16 (vld1q_u16 (s + x + 24), 2));
    vst1q_u8 (d + x, o0);
    vst1q_u8 (d + x + 16, o1);
  }
  for (; x + 16 <= w; x += 16)
    vst1q_u8 (d + x, vcombine_u8 (vqrshrn_n_u16 (vld1q_u16 (s + x), 2), vqrshrn_n_u16 (vld1q_u16 (s + x + 8), 2)));
  for (; x < w; x++) d[x] = narrow (s[x], 2);
#else
  for (int x = 0; x < w; x++) d[x] = narrow (s[x], 2);
#endif
}

static void
row12 (const uint16_t * s, uint8_t * d, int w)
{
#if defined(__x86_64__) || defined(__i386__)
  if (pack_has_avx2 ()) { row12_avx2 (s, d, w); return; }
  int x = 0;
  __m128i eight = _mm_set1_epi16 (8);
  for (; x + 16 <= w; x += 16) {
    __m128i v0 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x)), eight), 4);
    __m128i v1 = _mm_srli_epi16 (_mm_adds_epu16 (_mm_loadu_si128 ((const __m128i *) (s + x + 8)), eight), 4);
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_packus_epi16 (v0, v1));
  }
  for (; x < w; x++) d[x] = narrow (s[x], 4);
#elif defined(__ARM_NEON)
  int x = 0;
  for (; x + 32 <= w; x += 32) {
    uint8x16_t o0 = vcombine_u8 (vqrshrn_n_u16 (vld1q_u16 (s + x), 4), vqrshrn_n_u16 (vld1q_u16 (s + x + 8), 4));
    uint8x16_t o1 = vcombine_u8 (vqrshrn_n_u16 (vld1q_u16 (s + x + 16), 4), vqrshrn_n_u16 (vld1q_u16 (s + x + 24), 4));
    vst1q_u8 (d + x, o0);
    vst1q_u8 (d + x + 16, o1);
  }
  for (; x + 16 <= w; x += 16)
    vst1q_u8 (d + x, vcombine_u8 (vqrshrn_n_u16 (vld1q_u16 (s + x), 4), vqrshrn_n_u16 (vld1q_u16 (s + x + 8), 4)));
  for (; x < w; x++) d[x] = narrow (s[x], 4);
#else
  for (int x = 0; x < w; x++) d[x] = narrow (s[x], 4);
#endif
}

static void
row10_avg (const uint16_t * a, const uint16_t * b, uint8_t * d, int w)
{
#if defined(__x86_64__) || defined(__i386__)
  if (pack_has_avx2 ()) { row10_avg_avx2 (a, b, d, w); return; }
  int x = 0;
  __m128i two = _mm_set1_epi16 (2);
  for (; x + 16 <= w; x += 16) {
    __m128i m0 = _mm_avg_epu16 (_mm_loadu_si128 ((const __m128i *) (a + x)), _mm_loadu_si128 ((const __m128i *) (b + x)));
    __m128i m1 = _mm_avg_epu16 (_mm_loadu_si128 ((const __m128i *) (a + x + 8)), _mm_loadu_si128 ((const __m128i *) (b + x + 8)));
    __m128i v0 = _mm_srli_epi16 (_mm_adds_epu16 (m0, two), 2);
    __m128i v1 = _mm_srli_epi16 (_mm_adds_epu16 (m1, two), 2);
    _mm_storeu_si128 ((__m128i *) (d + x), _mm_packus_epi16 (v0, v1));
  }
  for (; x < w; x++) d[x] = narrow ((a[x] + b[x] + 1) >> 1, 2);
#elif defined(__ARM_NEON)
  int x = 0;
  for (; x + 32 <= w; x += 32) {
    uint8x16_t o0 = vcombine_u8 (vqrshrn_n_u16 (vrhaddq_u16 (vld1q_u16 (a + x), vld1q_u16 (b + x)), 2),
        vqrshrn_n_u16 (vrhaddq_u16 (vld1q_u16 (a + x + 8), vld1q_u16 (b + x + 8)), 2));
    uint8x16_t o1 = vcombine_u8 (vqrshrn_n_u16 (vrhaddq_u16 (vld1q_u16 (a + x + 16), vld1q_u16 (b + x + 16)), 2),
        vqrshrn_n_u16 (vrhaddq_u16 (vld1q_u16 (a + x + 24), vld1q_u16 (b + x + 24)), 2));
    vst1q_u8 (d + x, o0);
    vst1q_u8 (d + x + 16, o1);
  }
  for (; x + 16 <= w; x += 16)
    vst1q_u8 (d + x, vcombine_u8 (vqrshrn_n_u16 (vrhaddq_u16 (vld1q_u16 (a + x), vld1q_u16 (b + x)), 2),
            vqrshrn_n_u16 (vrhaddq_u16 (vld1q_u16 (a + x + 8), vld1q_u16 (b + x + 8)), 2)));
  for (; x < w; x++) d[x] = narrow ((a[x] + b[x] + 1) >> 1, 2);
#else
  for (int x = 0; x < w; x++) d[x] = narrow ((a[x] + b[x] + 1) >> 1, 2);
#endif
}

static void
row_444_to_420 (const uint16_t * a, const uint16_t * b, uint8_t * d, int cw, int full_w, int shift)
{
  int rshift = shift + 2;
#if defined(__x86_64__) || defined(__i386__)
  if (pack_has_avx2 ()) { row_444_to_420_avx2 (a, b, d, cw, full_w, shift); return; }
  int n_pairs = full_w / 2;
  int cx = 0;
  __m128i ones = _mm_set1_epi16 (1);
  __m128i rnd = _mm_set1_epi32 (1 << (shift + 1));
  for (; cx + 8 <= n_pairs; cx += 8) {
    int sx = cx * 2;
    __m128i sa0 = _mm_add_epi32 (
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (a + sx)), ones),
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (b + sx)), ones));
    __m128i sa1 = _mm_add_epi32 (
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (a + sx + 8)), ones),
        _mm_madd_epi16 (_mm_loadu_si128 ((const __m128i *) (b + sx + 8)), ones));
    __m128i s0 = _mm_srli_epi32 (_mm_add_epi32 (sa0, rnd), rshift);
    __m128i s1 = _mm_srli_epi32 (_mm_add_epi32 (sa1, rnd), rshift);
    _mm_storel_epi64 ((__m128i *) (d + cx), _mm_packus_epi16 (_mm_packs_epi32 (s0, s1), _mm_setzero_si128 ()));
  }
  for (; cx < cw; cx++) {
    int x0 = cx * 2;
    int x1 = x0 + 1 < full_w ? x0 + 1 : full_w - 1;
    d[cx] = narrow ((unsigned) a[x0] + a[x1] + b[x0] + b[x1], rshift);
  }
#elif defined(__ARM_NEON)
  int n_pairs = full_w / 2;
  int cx = 0;
  for (; cx + 8 <= n_pairs; cx += 8) {
    int sx = cx * 2;
    uint32x4_t p0 = vaddq_u32 (vpaddlq_u16 (vld1q_u16 (a + sx)), vpaddlq_u16 (vld1q_u16 (b + sx)));
    uint32x4_t p1 = vaddq_u32 (vpaddlq_u16 (vld1q_u16 (a + sx + 8)), vpaddlq_u16 (vld1q_u16 (b + sx + 8)));
    uint16x8_t q16 = shift == 2
        ? vcombine_u16 (vqrshrn_n_u32 (p0, 4), vqrshrn_n_u32 (p1, 4))
        : vcombine_u16 (vqrshrn_n_u32 (p0, 6), vqrshrn_n_u32 (p1, 6));
    vst1_u8 (d + cx, vqmovn_u16 (q16));
  }
  for (; cx < cw; cx++) {
    int x0 = cx * 2;
    int x1 = x0 + 1 < full_w ? x0 + 1 : full_w - 1;
    d[cx] = narrow ((unsigned) a[x0] + a[x1] + b[x0] + b[x1], rshift);
  }
#else
  for (int cx = 0; cx < cw; cx++) {
    int x0 = cx * 2;
    int x1 = x0 + 1 < full_w ? x0 + 1 : full_w - 1;
    d[cx] = narrow ((unsigned) a[x0] + a[x1] + b[x0] + b[x1], rshift);
  }
#endif
}

static void
row8_avg (const uint8_t * a, const uint8_t * b, uint8_t * d, int w)
{
#if defined(__x86_64__) || defined(__i386__)
  if (pack_has_avx2 ()) { row8_avg_avx2 (a, b, d, w); return; }
  int x = 0;
  for (; x + 16 <= w; x += 16)
    _mm_storeu_si128 ((__m128i *) (d + x),
        _mm_avg_epu8 (_mm_loadu_si128 ((const __m128i *) (a + x)), _mm_loadu_si128 ((const __m128i *) (b + x))));
  for (; x < w; x++) d[x] = (uint8_t) ((a[x] + b[x] + 1) >> 1);
#elif defined(__ARM_NEON)
  int x = 0;
  for (; x + 32 <= w; x += 32) {
    uint8x16_t o0 = vrhaddq_u8 (vld1q_u8 (a + x), vld1q_u8 (b + x));
    uint8x16_t o1 = vrhaddq_u8 (vld1q_u8 (a + x + 16), vld1q_u8 (b + x + 16));
    vst1q_u8 (d + x, o0);
    vst1q_u8 (d + x + 16, o1);
  }
  for (; x + 16 <= w; x += 16)
    vst1q_u8 (d + x, vrhaddq_u8 (vld1q_u8 (a + x), vld1q_u8 (b + x)));
  for (; x < w; x++) d[x] = (uint8_t) ((a[x] + b[x] + 1) >> 1);
#else
  for (int x = 0; x < w; x++) d[x] = (uint8_t) ((a[x] + b[x] + 1) >> 1);
#endif
}

static void
swizzle_rgba_row (const uint8_t * s, uint8_t * d, int w, GstVideoFormat in_fmt)
{
  int i0 = 1, i1 = 2, i2 = 3, i3 = 0;
  if (in_fmt == GST_VIDEO_FORMAT_BGRA) {
    i0 = 2; i1 = 1; i2 = 0; i3 = 3;
  } else if (in_fmt == GST_VIDEO_FORMAT_ABGR) {
    i0 = 3; i1 = 2; i2 = 1; i3 = 0;
  }
#if defined(__x86_64__) || defined(__i386__)
  if (w >= 8 && pack_has_avx2 ()) { swizzle_rgba_avx2 (s, d, w, i0, i1, i2, i3); return; }
  if (w >= 4 && pack_has_ssse3 ()) { swizzle_rgba_ssse3 (s, d, w, i0, i1, i2, i3); return; }
#elif defined(__aarch64__)
  uint8_t idx[16] = {
    (uint8_t) i0, (uint8_t) i1, (uint8_t) i2, (uint8_t) i3,
    (uint8_t) (4 + i0), (uint8_t) (4 + i1), (uint8_t) (4 + i2), (uint8_t) (4 + i3),
    (uint8_t) (8 + i0), (uint8_t) (8 + i1), (uint8_t) (8 + i2), (uint8_t) (8 + i3),
    (uint8_t) (12 + i0), (uint8_t) (12 + i1), (uint8_t) (12 + i2), (uint8_t) (12 + i3),
  };
  uint8x16_t tbl = vld1q_u8 (idx);
  int x = 0;
  for (; x + 4 <= w; x += 4)
    vst1q_u8 (d + (size_t) x * 4, vqtbl1q_u8 (vld1q_u8 (s + (size_t) x * 4), tbl));
  for (; x < w; x++) {
    const uint8_t *sp = s + (size_t) x * 4;
    uint8_t *dp = d + (size_t) x * 4;
    dp[0] = sp[i0]; dp[1] = sp[i1]; dp[2] = sp[i2]; dp[3] = sp[i3];
  }
  return;
#elif defined(__ARM_NEON)
  int x = 0;
  for (; x + 16 <= w; x += 16) {
    uint8x16x4_t v = vld4q_u8 (s + (size_t) x * 4);
    uint8x16x4_t o = {{ v.val[i0], v.val[i1], v.val[i2], v.val[i3] }};
    vst4q_u8 (d + (size_t) x * 4, o);
  }
  for (; x < w; x++) {
    const uint8_t *sp = s + (size_t) x * 4;
    uint8_t *dp = d + (size_t) x * 4;
    dp[0] = sp[i0]; dp[1] = sp[i1]; dp[2] = sp[i2]; dp[3] = sp[i3];
  }
  return;
#endif
  for (int x = 0; x < w; x++) {
    const uint8_t *sp = s + (size_t) x * 4;
    uint8_t *dp = d + (size_t) x * 4;
    dp[0] = sp[i0]; dp[1] = sp[i1]; dp[2] = sp[i2]; dp[3] = sp[i3];
  }
}

static void
a420_to_rgba_pair (const uint8_t * y0, const uint8_t * y1, const uint8_t * u, const uint8_t * v,
    const uint8_t * a0, const uint8_t * a1, uint8_t * d0, uint8_t * d1, int w, const A420Coeffs * c)
{
#if defined(__x86_64__) || defined(__i386__)
  if (pack_has_avx2 ()) {
    a420_to_rgba_avx2 (y0, y1, u, v, a0, a1, d0, d1, w, c);
    return;
  }
  const int even_w = w & ~1;
  int x = 0;
  const __m128i zero128 = _mm_setzero_si128 ();
  const __m128i c128 = _mm_set1_epi16 (128);
  const __m128i v_crv = _mm_set1_epi16 (c->crv);
  const __m128i v_cgu = _mm_set1_epi16 (c->cgu);
  const __m128i v_cgv = _mm_set1_epi16 (c->cgv);
  const __m128i v_cbu = _mm_set1_epi16 (c->cbu);
  const __m128i vyoff = _mm_set1_epi16 (c->y_off);
  const __m128i vcy = _mm_set1_epi16 (c->cy);
  const __m128i vnine = _mm_set1_epi16 (9);

  for (; x + 8 <= even_w; x += 8) {
    int cx = x >> 1;
    uint32_t u32, v32;
    memcpy (&u32, u + cx, 4);
    memcpy (&v32, v + cx, 4);
    __m128i us = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) u32), zero128), c128), 7);
    __m128i vs = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) v32), zero128), c128), 7);
    __m128i rv4 = _mm_mulhi_epi16 (vs, v_crv);
    __m128i guv4 = _mm_add_epi16 (_mm_mulhi_epi16 (us, v_cgu), _mm_mulhi_epi16 (vs, v_cgv));
    __m128i bu4 = _mm_mulhi_epi16 (us, v_cbu);
    __m128i rv8 = _mm_unpacklo_epi16 (rv4, rv4);
    __m128i guv8 = _mm_unpacklo_epi16 (guv4, guv4);
    __m128i bu8 = _mm_unpacklo_epi16 (bu4, bu4);

#define A420_ROW_SSE(yp, ap, dp) do { \
    __m128i ys = _mm_slli_epi16 (_mm_sub_epi16 (_mm_unpacklo_epi8 (_mm_loadl_epi64 ((const __m128i *) ((yp) + x)), zero128), vyoff), 7); \
    __m128i yv = _mm_mulhi_epi16 (ys, vcy); \
    __m128i r16 = _mm_srai_epi16 (_mm_add_epi16 (_mm_add_epi16 (yv, rv8), vnine), 4); \
    __m128i g16 = _mm_srai_epi16 (_mm_add_epi16 (_mm_add_epi16 (yv, guv8), vnine), 4); \
    __m128i b16 = _mm_srai_epi16 (_mm_add_epi16 (_mm_add_epi16 (yv, bu8), vnine), 4); \
    __m128i r8 = _mm_packus_epi16 (r16, zero128); \
    __m128i g8 = _mm_packus_epi16 (g16, zero128); \
    __m128i b8 = _mm_packus_epi16 (b16, zero128); \
    __m128i a8 = _mm_loadl_epi64 ((const __m128i *) ((ap) + x)); \
    __m128i rg = _mm_unpacklo_epi8 (r8, g8); \
    __m128i ba = _mm_unpacklo_epi8 (b8, a8); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4), _mm_unpacklo_epi16 (rg, ba)); \
    _mm_storeu_si128 ((__m128i *) ((dp) + (size_t) x * 4 + 16), _mm_unpackhi_epi16 (rg, ba)); \
  } while (0)

    A420_ROW_SSE (y0, a0, d0);
    if (y1)
      A420_ROW_SSE (y1, a1, d1);
#undef A420_ROW_SSE
  }
#elif defined(__ARM_NEON)
  const int even_w = w & ~1;
  int x = 0;
  const int16x8_t c128 = vdupq_n_s16 (128);
  const int16x8_t v_crv = vdupq_n_s16 (c->crv);
  const int16x8_t v_cgu = vdupq_n_s16 (c->cgu);
  const int16x8_t v_cgv = vdupq_n_s16 (c->cgv);
  const int16x8_t v_cbu = vdupq_n_s16 (c->cbu);
  const int16x8_t vyoff = vdupq_n_s16 (c->y_off);
  const int16x8_t vcy = vdupq_n_s16 (c->cy);

  for (; x + 16 <= even_w; x += 16) {
    int cx = x >> 1;
    int16x8_t us = vshlq_n_s16 (vsubq_s16 (vreinterpretq_s16_u16 (vmovl_u8 (vld1_u8 (u + cx))), c128), 6);
    int16x8_t vs = vshlq_n_s16 (vsubq_s16 (vreinterpretq_s16_u16 (vmovl_u8 (vld1_u8 (v + cx))), c128), 6);
    int16x8_t rv8 = vqrdmulhq_s16 (vs, v_crv);
    int16x8_t guv8 = vaddq_s16 (vqrdmulhq_s16 (us, v_cgu), vqrdmulhq_s16 (vs, v_cgv));
    int16x8_t bu8 = vqrdmulhq_s16 (us, v_cbu);
    int16x8x2_t rv = vzipq_s16 (rv8, rv8);
    int16x8x2_t guv = vzipq_s16 (guv8, guv8);
    int16x8x2_t bu = vzipq_s16 (bu8, bu8);

#define A420_ROW_NEON(yp, ap, dp) do { \
    uint8x16_t yu = vld1q_u8 ((yp) + x); \
    int16x8_t ylo = vshlq_n_s16 (vsubq_s16 (vreinterpretq_s16_u16 (vmovl_u8 (vget_low_u8 (yu))), vyoff), 6); \
    int16x8_t yhi = vshlq_n_s16 (vsubq_s16 (vreinterpretq_s16_u16 (vmovl_u8 (vget_high_u8 (yu))), vyoff), 6); \
    int16x8_t yv0 = vqrdmulhq_s16 (ylo, vcy); \
    int16x8_t yv1 = vqrdmulhq_s16 (yhi, vcy); \
    uint8x16_t r8 = vcombine_u8 (vqrshrun_n_s16 (vaddq_s16 (yv0, rv.val[0]), 4), \
        vqrshrun_n_s16 (vaddq_s16 (yv1, rv.val[1]), 4)); \
    uint8x16_t g8 = vcombine_u8 (vqrshrun_n_s16 (vaddq_s16 (yv0, guv.val[0]), 4), \
        vqrshrun_n_s16 (vaddq_s16 (yv1, guv.val[1]), 4)); \
    uint8x16_t b8 = vcombine_u8 (vqrshrun_n_s16 (vaddq_s16 (yv0, bu.val[0]), 4), \
        vqrshrun_n_s16 (vaddq_s16 (yv1, bu.val[1]), 4)); \
    uint8x16x4_t px = {{ r8, g8, b8, vld1q_u8 ((ap) + x) }}; \
    vst4q_u8 ((dp) + (size_t) x * 4, px); \
  } while (0)

    A420_ROW_NEON (y0, a0, d0);
    if (y1)
      A420_ROW_NEON (y1, a1, d1);
#undef A420_ROW_NEON
  }
#else
  int x = 0;
#endif

  for (; x < w; x++) {
    int cx = x >> 1;
    int16_t us = (int16_t) (((int) u[cx] - 128) << 7);
    int16_t vs = (int16_t) (((int) v[cx] - 128) << 7);
    int16_t rv = (int16_t) (((int32_t) vs * c->crv) >> 16);
    int16_t guv = (int16_t) ((((int32_t) us * c->cgu) >> 16) + (((int32_t) vs * c->cgv) >> 16));
    int16_t bu = (int16_t) (((int32_t) us * c->cbu) >> 16);
    int ys0 = ((int) y0[x] - c->y_off) << 7;
    int yv0 = (ys0 * c->cy) >> 16;
    int r0 = (yv0 + rv + 9) >> 4, g0 = (yv0 + guv + 9) >> 4, b0 = (yv0 + bu + 9) >> 4;
    d0[x * 4 + 0] = (uint8_t) (r0 < 0 ? 0 : (r0 > 255 ? 255 : r0));
    d0[x * 4 + 1] = (uint8_t) (g0 < 0 ? 0 : (g0 > 255 ? 255 : g0));
    d0[x * 4 + 2] = (uint8_t) (b0 < 0 ? 0 : (b0 > 255 ? 255 : b0));
    d0[x * 4 + 3] = a0[x];
    if (y1) {
      int ys1 = ((int) y1[x] - c->y_off) << 7;
      int yv1 = (ys1 * c->cy) >> 16;
      int r1 = (yv1 + rv + 9) >> 4, g1 = (yv1 + guv + 9) >> 4, b1 = (yv1 + bu + 9) >> 4;
      d1[x * 4 + 0] = (uint8_t) (r1 < 0 ? 0 : (r1 > 255 ? 255 : r1));
      d1[x * 4 + 1] = (uint8_t) (g1 < 0 ? 0 : (g1 > 255 ? 255 : g1));
      d1[x * 4 + 2] = (uint8_t) (b1 < 0 ? 0 : (b1 > 255 ? 255 : b1));
      d1[x * 4 + 3] = a1[x];
    }
  }
}

/* One row of 10/12-bit A444 to RGBA: the A420 maths with one more bit kept, rounded once at the end; alpha is cut. */
static void
a444_to_rgba_row (const uint16_t * y, const uint16_t * u, const uint16_t * v, const uint16_t * a, uint8_t * d, int w,
    int bits, const A420Coeffs * c)
{
  const int k = 15 - bits, yoff = c->y_off << (bits - 8), mid = 1 << (bits - 1);
  int x = 0;
#ifdef __ARM_NEON
  const int16x8_t vk = vdupq_n_s16 (k), vy0 = vdupq_n_s16 (yoff), vmid = vdupq_n_s16 (mid), vcut = vdupq_n_s16 (8 - bits);
#define IN(p, o) vshlq_s16 (vsubq_s16 (vreinterpretq_s16_u16 (vld1q_u16 ((p) + x)), o), vk)
  for (; x + 8 <= w; x += 8) {
    int16x8_t yv = vqrdmulhq_n_s16 (IN (y, vy0), c->cy), us = IN (u, vmid), vs = IN (v, vmid);
    int16x8_t g = vaddq_s16 (vqrdmulhq_n_s16 (us, c->cgu), vqrdmulhq_n_s16 (vs, c->cgv));
    uint8x8x4_t px = {{ vqrshrun_n_s16 (vaddq_s16 (yv, vqrdmulhq_n_s16 (vs, c->crv)), 5),
        vqrshrun_n_s16 (vaddq_s16 (yv, g), 5), vqrshrun_n_s16 (vaddq_s16 (yv, vqrdmulhq_n_s16 (us, c->cbu)), 5),
        vqmovn_u16 (vshlq_u16 (vld1q_u16 (a + x), vcut)) }};
    vst4_u8 (d + (size_t) x * 4, px);
  }
#undef IN
#endif
#define MUL(s, m) (((s) * (m) * 2 + 0x8000) >> 16)
  for (; x < w; x++) {
    const int ys = (y[x] - yoff) * (1 << k), us = (u[x] - mid) * (1 << k), vs = (v[x] - mid) * (1 << k);
    const int yv = MUL (ys, c->cy) + 16;
    const int r = (yv + MUL (vs, c->crv)) >> 5, g = (yv + MUL (us, c->cgu) + MUL (vs, c->cgv)) >> 5;
    const int b = (yv + MUL (us, c->cbu)) >> 5;
    d[x * 4 + 0] = CLAMP (r, 0, 255);
    d[x * 4 + 1] = CLAMP (g, 0, 255);
    d[x * 4 + 2] = CLAMP (b, 0, 255);
    d[x * 4 + 3] = MIN (a[x] >> (bits - 8), 255);
  }
#undef MUL
}

#define ROW(fr, p, y) ((uint8_t *) GST_VIDEO_FRAME_PLANE_DATA (fr, p) + (size_t) (y) * GST_VIDEO_FRAME_PLANE_STRIDE (fr, p))

/* The two picture rows that make chroma row y. In an interlaced picture both must be of row y's own field. */
#define CHROMA_ROWS(y, r0, r1) \
  int r0 = MIN (lace ? ((y) >> 1) * 4 + ((y) & 1) : 2 * (y), a->h - 1); \
  int r1 = r0 + (lace ? 2 : 1) < a->h ? r0 + (lace ? 2 : 1) : r0

static void
pack_band (const PackArgs * a, int tid, int nt)
{
  const gboolean lace = GST_VIDEO_FRAME_IS_INTERLACED (a->s);
  if (a->mode == PACK_MODE_RGB_SWIZZLE) {
    int y0 = (a->h * tid) / nt;
    int y1 = (a->h * (tid + 1)) / nt;
    for (int y = y0; y < y1; y++)
      swizzle_rgba_row (ROW (a->s, 0, y), ROW (a->d, 0, y), a->w, a->in_fmt);
    return;
  }

  if (a->mode == PACK_MODE_A444_TO_RGBA) {
    for (int y = (a->h * tid) / nt; y < (a->h * (tid + 1)) / nt; y++)
      a444_to_rgba_row ((const uint16_t *) ROW (a->s, 0, y), (const uint16_t *) ROW (a->s, 1, y),
          (const uint16_t *) ROW (a->s, 2, y), (const uint16_t *) ROW (a->s, 3, y), ROW (a->d, 0, y), a->w,
          a->in_fmt == GST_VIDEO_FORMAT_A444_10LE ? 10 : 12, &a->a420);
    return;
  }

  if (a->mode == PACK_MODE_A420_TO_RGBA && lace) {      /* row by row: neighbours have their own field's chroma */
    for (int y = (a->h * tid) / nt; y < (a->h * (tid + 1)) / nt; y++) {
      int cy = MIN ((y >> 2) * 2 + (y & 1), a->chh - 1);
      a420_to_rgba_pair (ROW (a->s, 0, y), NULL, ROW (a->s, 1, cy), ROW (a->s, 2, cy), ROW (a->s, 3, y), NULL,
          ROW (a->d, 0, y), NULL, a->w, &a->a420);
    }
    return;
  }

  if (a->mode == PACK_MODE_A420_TO_RGBA) {
    int cy0 = (a->chh * tid) / nt;
    int cy1 = (a->chh * (tid + 1)) / nt;
    for (int cy = cy0; cy < cy1; cy++) {
      int y0 = cy * 2;
      int y1 = y0 + 1;
      gboolean has_y1 = (y1 < a->h);
      a420_to_rgba_pair (
          ROW (a->s, 0, y0), has_y1 ? ROW (a->s, 0, y1) : NULL,
          ROW (a->s, 1, cy), ROW (a->s, 2, cy),
          ROW (a->s, 3, y0), has_y1 ? ROW (a->s, 3, y1) : NULL,
          ROW (a->d, 0, y0), has_y1 ? ROW (a->d, 0, y1) : NULL,
          a->w, &a->a420);
    }
    return;
  }

  int y0 = (a->h * tid) / nt;
  int y1 = (a->h * (tid + 1)) / nt;
  for (int y = y0; y < y1; y++) {
    if (a->shift == 4)
      row12 ((const uint16_t *) ROW (a->s, 0, y), ROW (a->d, 0, y), a->w);
    else if (a->shift == 2)
      row10 ((const uint16_t *) ROW (a->s, 0, y), ROW (a->d, 0, y), a->w);
    else
      memcpy (ROW (a->d, 0, y), ROW (a->s, 0, y), (size_t) a->w);
  }
  int cy0 = (a->chh * tid) / nt;
  int cy1 = (a->chh * (tid + 1)) / nt;
  for (int p = 1; p < 3; p++) {
    for (int y = cy0; y < cy1; y++) {
      if (a->ch_sub == 0) {
        row10 ((const uint16_t *) ROW (a->s, p, y), ROW (a->d, p, y), a->cw);
      } else if (a->ch_sub == 1) {
        CHROMA_ROWS (y, y_a, y_next);
        if (a->shift == 2)
          row10_avg ((const uint16_t *) ROW (a->s, p, y_a), (const uint16_t *) ROW (a->s, p, y_next),
              ROW (a->d, p, y), a->cw);
        else
          row8_avg (ROW (a->s, p, y_a), ROW (a->s, p, y_next), ROW (a->d, p, y), a->cw);
      } else {
        CHROMA_ROWS (y, y_a, y_next);
        row_444_to_420 ((const uint16_t *) ROW (a->s, p, y_a), (const uint16_t *) ROW (a->s, p, y_next),
            ROW (a->d, p, y), a->cw, a->w, a->shift);
      }
    }
  }
}

#undef ROW

static gpointer
pack_worker_main (gpointer data)
{
  PackWorker *w = data;
  CutepiYuvPack *self = w->self;
  guint seen_gen = 0;
  g_mutex_lock (&self->lock);
  for (;;) {
    while (!self->quit && self->job_gen == seen_gen)
      g_cond_wait (&self->cond_work, &self->lock);
    if (self->quit) break;
    seen_gen = self->job_gen;
    const PackArgs *a = self->cur_args;
    int nt = self->n_threads;
    g_mutex_unlock (&self->lock);

    pack_band (a, w->tid, nt);

    g_mutex_lock (&self->lock);
    if (--self->active_jobs == 0)
      g_cond_signal (&self->cond_done);
  }
  g_mutex_unlock (&self->lock);
  return NULL;
}

static void
pack_workers_ensure (CutepiYuvPack * self)
{
  if (self->workers[1].thread || self->n_threads <= 1) return;
  self->quit = FALSE;
  for (int i = 1; i < self->n_threads; i++) {
    self->workers[i].self = self;
    self->workers[i].tid = i;
    self->workers[i].thread = g_thread_new ("yuvpack-worker", pack_worker_main, &self->workers[i]);
  }
}

static void
pack_workers_stop (CutepiYuvPack * self)
{
  g_mutex_lock (&self->lock);
  self->quit = TRUE;
  g_cond_broadcast (&self->cond_work);
  g_mutex_unlock (&self->lock);
  for (int i = 1; i < MAX_PACK_THREADS; i++) {
    if (self->workers[i].thread) {
      g_thread_join (self->workers[i].thread);
      self->workers[i].thread = NULL;
    }
  }
  self->job_gen = 0;            /* new workers start from 0: an old number would hand them the last, dead job */
  self->quit = FALSE;
}

static GstFlowReturn
p_transform (GstBaseTransform * bt, GstBuffer * inbuf, GstBuffer * outbuf)
{
  CutepiYuvPack *self = (CutepiYuvPack *) bt;
  GstVideoFrame s, d;
  if (!gst_video_frame_map (&s, &self->in, inbuf, GST_MAP_READ))
    return GST_FLOW_ERROR;
  if (!gst_video_frame_map (&d, &self->out, outbuf, GST_MAP_WRITE)) {
    gst_video_frame_unmap (&s);
    return GST_FLOW_ERROR;
  }
  GstVideoFormat f = GST_VIDEO_INFO_FORMAT (&self->in);
  int w = GST_VIDEO_INFO_WIDTH (&self->in), h = GST_VIDEO_INFO_HEIGHT (&self->in);
  int shift = 2, ch_sub = 1;
  if (f == GST_VIDEO_FORMAT_Y42B) { shift = 0; ch_sub = 1; }
  else if (f == GST_VIDEO_FORMAT_I420_10LE) { shift = 2; ch_sub = 0; }
  else if (f == GST_VIDEO_FORMAT_I422_10LE) { shift = 2; ch_sub = 1; }
  else if (f == GST_VIDEO_FORMAT_Y444_10LE) { shift = 2; ch_sub = 2; }
  else if (f == GST_VIDEO_FORMAT_Y444_12LE) { shift = 4; ch_sub = 2; }

  PackArgs args = {
    .s = &s, .d = &d,
    .mode = self->mode,
    .in_fmt = f,
    .w = w, .h = h, .cw = (w + 1) / 2, .chh = (h + 1) / 2,
    .shift = shift,
    .ch_sub = ch_sub,
    .a420 = self->a420,
  };
  if (self->n_threads > 1 && h >= 480) {
    pack_workers_ensure (self);
    g_mutex_lock (&self->lock);
    self->cur_args = &args;
    self->active_jobs = self->n_threads - 1;
    self->job_gen++;
    g_cond_broadcast (&self->cond_work);
    g_mutex_unlock (&self->lock);

    pack_band (&args, 0, self->n_threads);

    g_mutex_lock (&self->lock);
    while (self->active_jobs > 0)
      g_cond_wait (&self->cond_done, &self->lock);
    g_mutex_unlock (&self->lock);
  } else {
    pack_band (&args, 0, 1);
  }
  gst_video_frame_unmap (&d);
  gst_video_frame_unmap (&s);
  return GST_FLOW_OK;
}

static gboolean
p_stop (GstBaseTransform * bt)
{
  pack_workers_stop ((CutepiYuvPack *) bt);
  return TRUE;
}

static void
p_finalize (GObject * o)
{
  CutepiYuvPack *self = (CutepiYuvPack *) o;
  pack_workers_stop (self);
  g_mutex_clear (&self->lock);
  g_cond_clear (&self->cond_work);
  g_cond_clear (&self->cond_done);
  G_OBJECT_CLASS (cutepi_yuv_pack_parent_class)->finalize (o);
}

static gboolean
p_decide_allocation (GstBaseTransform * t, GstQuery * q)
{
  cutepi_align_query (q);
  if (!GST_BASE_TRANSFORM_CLASS (cutepi_yuv_pack_parent_class)->decide_allocation (t, q))
    return FALSE;
  /* a display's pool may pad its rows; it says so only when asked */
  GstBufferPool *pool = NULL;
  if (gst_query_get_n_allocation_pools (q) > 0)
    gst_query_parse_nth_allocation_pool (q, 0, &pool, NULL, NULL, NULL);
  if (pool && gst_buffer_pool_has_option (pool, GST_BUFFER_POOL_OPTION_VIDEO_META)) {
    GstStructure *cfg = gst_buffer_pool_get_config (pool);
    gst_buffer_pool_config_add_option (cfg, GST_BUFFER_POOL_OPTION_VIDEO_META);
    gst_buffer_pool_set_config (pool, cfg);
  }
  gst_clear_object (&pool);
  return TRUE;
}

static void
cutepi_yuv_pack_class_init (CutepiYuvPackClass * k)
{
  GstElementClass *ek = GST_ELEMENT_CLASS (k);
  GstBaseTransformClass *bk = GST_BASE_TRANSFORM_CLASS (k);
  G_OBJECT_CLASS (k)->finalize = p_finalize;
  gst_element_class_add_static_pad_template (ek, &sink_tmpl);
  gst_element_class_add_static_pad_template (ek, &src_tmpl);
  gst_element_class_set_static_metadata (ek, "10/12-bit/4:2:2/4:4:4/ARGB/A420 converter", "Filter/Converter/Video",
      "Packs 10/12-bit & 4:2:2 YUV to I420 and converts ARGB/BGRA/ABGR/A420 to RGBA in one NEON/AVX2/SSSE3/SSE2 pass", "CuTePi");
  bk->transform_caps = p_transform_caps;
  bk->fixate_caps = p_fixate_caps;
  bk->set_caps = p_set_caps;
  bk->transform_size = p_transform_size;
  bk->propose_allocation = p_propose_allocation;
  bk->decide_allocation = p_decide_allocation;
  bk->transform = p_transform;
  bk->stop = p_stop;
  bk->passthrough_on_same_caps = TRUE;
}

static void
cutepi_yuv_pack_init (CutepiYuvPack * self)
{
  self->n_threads = CLAMP ((gint) g_get_num_processors (), 1, MAX_PACK_THREADS);
  g_mutex_init (&self->lock);
  g_cond_init (&self->cond_work);
  g_cond_init (&self->cond_done);
}

int
cutepi_yuvpack_register (GstPlugin * plugin)
{
  return gst_element_register (plugin, "cutepiyuvpack", GST_RANK_NONE, cutepi_yuv_pack_get_type ());
}

#ifdef YUVPACK_PLUGIN
#define PACKAGE "cutepiyuvpack"
static gboolean
plugin_init (GstPlugin * p)
{
  return cutepi_yuvpack_register (p);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepiyuvpack, "10-bit/4:2:2 to I420", plugin_init, "1.0",
    "LGPL", "raspberry-pi-video-codec-performance", "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif

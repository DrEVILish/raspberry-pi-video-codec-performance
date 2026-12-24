/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* fast_png.h: decodes 8-bit non-interlaced RGB/RGBA PNG pictures row by row, for cutepipngvdec and cutepianimdec.
 *
 * All work happens in cached memory and each finished row is written once, which is what counts on a Pi 4.
 * Returns 0 for everything else (palette, gray, 16-bit, interlaced, tRNS, damage): use libpng16 then. */
#pragma once

#include <glib.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include "stream_inflate.h"

typedef SiSlice FastPngSlice;

typedef struct {
  uint8_t *raw;      /* two unfiltered rows and one RGBA row */
  size_t rcap;
  StreamInflate *si;
} FastPngScratch;

#if defined(__x86_64__) || defined(__i386__)
static struct {
  int cpu_avx2, cpu_ssse3;
} fast_png_lib;

__attribute__((constructor)) static void
fast_png_init (void)
{
  __builtin_cpu_init ();
  fast_png_lib.cpu_avx2 = !!__builtin_cpu_supports ("avx2");
  fast_png_lib.cpu_ssse3 = !!__builtin_cpu_supports ("ssse3");
}
#endif

static inline void
fast_png_scratch_free (FastPngScratch * sc)
{
  g_free (sc->raw);
  sc->raw = NULL;
  sc->rcap = 0;
  if (sc->si)
    free (sc->si->out);
  g_free (sc->si);
  sc->si = NULL;
}

static inline uint32_t
fast_png_be32 (const uint8_t * p)
{
  return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

/* ---- SIMD PNG row helpers ------------------------------------------------ */

#if defined(__x86_64__) || defined(__i386__)
static __attribute__((target("avx2"))) void
fast_png_up_avx2 (uint8_t * dst, const uint8_t * raw, const uint8_t * prev, size_t n)
{
  size_t x = 0;
  for (; x + 32 <= n; x += 32) {
    __m256i r = _mm256_loadu_si256 ((const __m256i *) (raw + x));
    __m256i p = _mm256_loadu_si256 ((const __m256i *) (prev + x));
    _mm256_storeu_si256 ((__m256i *) (dst + x), _mm256_add_epi8 (r, p));
  }
  for (; x + 16 <= n; x += 16) {
    __m128i r = _mm_loadu_si128 ((const __m128i *) (raw + x));
    __m128i p = _mm_loadu_si128 ((const __m128i *) (prev + x));
    _mm_storeu_si128 ((__m128i *) (dst + x), _mm_add_epi8 (r, p));
  }
  for (; x < n; x++)
    dst[x] = (uint8_t) (raw[x] + prev[x]);
}

static __attribute__((target("ssse3"))) void
fast_png_sub4_ssse3 (uint8_t * dst, const uint8_t * raw, size_t n)
{
  size_t x = 0;
  __m128i prev = _mm_setzero_si128 ();
  for (; x + 16 <= n; x += 16) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (raw + x));
    v = _mm_add_epi8 (v, _mm_slli_si128 (v, 4));
    v = _mm_add_epi8 (v, _mm_slli_si128 (v, 8));
    v = _mm_add_epi8 (v, prev);
    _mm_storeu_si128 ((__m128i *) (dst + x), v);
    prev = _mm_shuffle_epi32 (v, 0xFF);
  }
  for (; x < n; x += 4) {
    for (int k = 0; k < 4; k++)
      dst[x + k] = (uint8_t) (raw[x + k] + (x ? dst[x + k - 4] : 0));
  }
}

static __attribute__((target("ssse3"))) void
fast_png_paeth4_ssse3 (uint8_t * dst, const uint8_t * raw, const uint8_t * prev, size_t n)
{
  if (n < 4)
    return;
  for (int k = 0; k < 4; k++)
    dst[k] = (uint8_t) (raw[k] + prev[k]);
  __m128i zero = _mm_setzero_si128 ();
  uint32_t d0, p0;
  memcpy (&d0, dst, 4);
  memcpy (&p0, prev, 4);
  __m128i a = _mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) d0), zero);
  __m128i c = _mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) p0), zero);
  for (size_t x = 4; x < n; x += 4) {
    uint32_t rb, rr;
    memcpy (&rb, prev + x, 4);
    memcpy (&rr, raw + x, 4);
    __m128i b = _mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) rb), zero);
    __m128i rv = _mm_unpacklo_epi8 (_mm_cvtsi32_si128 ((int) rr), zero);
    __m128i da = _mm_sub_epi16 (b, c);
    __m128i db = _mm_sub_epi16 (a, c);
    __m128i dc = _mm_add_epi16 (da, db);
    __m128i pa = _mm_abs_epi16 (da);
    __m128i pb = _mm_abs_epi16 (db);
    __m128i pc = _mm_abs_epi16 (dc);
    /* mask_a = (pa <= pb) && (pa <= pc); mask_b = (pb <= pc) */
    __m128i mask_a = _mm_andnot_si128 (_mm_or_si128 (_mm_cmpgt_epi16 (pa, pb), _mm_cmpgt_epi16 (pa, pc)),
        _mm_set1_epi16 (-1));
    __m128i mask_b = _mm_andnot_si128 (_mm_cmpgt_epi16 (pb, pc), _mm_set1_epi16 (-1));
    __m128i bc = _mm_or_si128 (_mm_and_si128 (mask_b, b), _mm_andnot_si128 (mask_b, c));
    __m128i pred = _mm_or_si128 (_mm_and_si128 (mask_a, a), _mm_andnot_si128 (mask_a, bc));
    __m128i res16 = _mm_and_si128 (_mm_add_epi16 (rv, pred), _mm_set1_epi16 (0x00FF));
    __m128i res8 = _mm_packus_epi16 (res16, zero);
    uint32_t out = (uint32_t) _mm_cvtsi128_si32 (res8);
    memcpy (dst + x, &out, 4);
    a = res16;
    c = b;
  }
}

static __attribute__((target("ssse3"))) void
fast_png_rgb_to_rgba_ssse3 (uint8_t * dst, const uint8_t * src, uint32_t w)
{
  const __m128i shuf = _mm_setr_epi8 (0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1);
  const __m128i alpha = _mm_set1_epi32 ((int) 0xFF000000u);
  uint32_t x = 0;
  for (; x + 6 <= w; x += 4) {
    __m128i v = _mm_loadu_si128 ((const __m128i *) (src + (size_t) x * 3));
    __m128i out = _mm_or_si128 (_mm_shuffle_epi8 (v, shuf), alpha);
    _mm_storeu_si128 ((__m128i *) (dst + (size_t) x * 4), out);
  }
  for (; x < w; x++) {
    dst[x * 4 + 0] = src[x * 3 + 0];
    dst[x * 4 + 1] = src[x * 3 + 1];
    dst[x * 4 + 2] = src[x * 3 + 2];
    dst[x * 4 + 3] = 255;
  }
}
#endif

#ifdef __aarch64__
static void
fast_png_sub4_neon (uint8_t * dst, const uint8_t * raw, size_t n)
{
  size_t x = 0;
  uint8x16_t zero = vdupq_n_u8 (0);
  uint8x16_t prev = zero;
  for (; x + 16 <= n; x += 16) {
    uint8x16_t v = vld1q_u8 (raw + x);
    v = vaddq_u8 (v, vextq_u8 (zero, v, 12));
    v = vaddq_u8 (v, vextq_u8 (zero, v, 8));
    v = vaddq_u8 (v, prev);
    vst1q_u8 (dst + x, v);
    prev = vreinterpretq_u8_u32 (vdupq_laneq_u32 (vreinterpretq_u32_u8 (v), 3));
  }
  for (; x < n; x++)
    dst[x] = (uint8_t) (raw[x] + (x >= 4 ? dst[x - 4] : 0));
}

static void
fast_png_up_neon (uint8_t * dst, const uint8_t * raw, const uint8_t * prev, size_t n)
{
  size_t x = 0;
  for (; x + 16 <= n; x += 16)
    vst1q_u8 (dst + x, vaddq_u8 (vld1q_u8 (raw + x), vld1q_u8 (prev + x)));
  for (; x < n; x++)
    dst[x] = (uint8_t) (raw[x] + prev[x]);
}

static void
fast_png_rgb_to_rgba_neon (uint8_t * dst, const uint8_t * src, uint32_t w)
{
  static const uint8_t idx[16] = { 0, 1, 2, 255, 3, 4, 5, 255, 6, 7, 8, 255, 9, 10, 11, 255 };
  uint8x16_t t = vld1q_u8 (idx), a = vreinterpretq_u8_u32 (vdupq_n_u32 (0xff000000u));
  uint32_t x = 0;
  for (; x + 18 <= w; x += 16, src += 48, dst += 64) {
    uint8x16x4_t o = { {
        vorrq_u8 (vqtbl1q_u8 (vld1q_u8 (src), t), a), vorrq_u8 (vqtbl1q_u8 (vld1q_u8 (src + 12), t), a),
        vorrq_u8 (vqtbl1q_u8 (vld1q_u8 (src + 24), t), a), vorrq_u8 (vqtbl1q_u8 (vld1q_u8 (src + 36), t), a) } };
    vst1q_u8_x4 (dst, o);
  }
  w -= x;
  x = 0;
  for (; x < w; x++) {
    dst[x * 4 + 0] = src[x * 3 + 0];
    dst[x * 4 + 1] = src[x * 3 + 1];
    dst[x * 4 + 2] = src[x * 3 + 2];
    dst[x * 4 + 3] = 255;
  }
}

static inline uint8x8_t
fast_png_load_neon (const uint8_t * p, size_t bpp)
{
  uint32_t v = 0;
  memcpy (&v, p, bpp);
  return vcreate_u8 (v);
}

/* What Average (3) or Paeth (4) predicts from the pixels to the left, above, and above left. */
static inline __attribute__((always_inline)) uint8x8_t
fast_png_pred_neon (int ftype, uint8x8_t a, uint8x8_t b, uint8x8_t c)
{
  if (ftype == 3)
    return vhadd_u8 (a, b);
  uint8x8_t pa = vabd_u8 (b, c), pb = vabd_u8 (a, c);
  uint8x8_t pc = vqmovn_u16 (vabdq_u16 (vaddl_u8 (a, b), vshll_n_u8 (c, 1)));  /* clamping keeps every comparison */
  uint8x8_t use_a = vand_u8 (vcle_u8 (pa, pb), vcle_u8 (pa, pc));
  return vbsl_u8 (use_a, a, vbsl_u8 (vcle_u8 (pb, pc), b, c));
}

/* Average and Paeth: each pixel needs the one before it, so a row is one long chain. A second row (t1 not 0: d1 from
 * r1), one pixel behind the first, runs in the time the first spends waiting. d1 may be prev. */
static inline __attribute__((always_inline)) void
fast_png_serial_neon (int t0, uint8_t * d0, const uint8_t * r0, const uint8_t * prev, int t1, uint8_t * d1,
    const uint8_t * r1, size_t n, size_t bpp)
{
  uint8x8_t a0 = vdup_n_u8 (0), c0 = a0, a1 = a0, c1 = a0;
  for (size_t x = 0; x < n; x += bpp) {
    uint8x8_t b0 = fast_png_load_neon (prev + x, bpp), left = a0;
    if (t1 && x) {
      a1 = vadd_u8 (fast_png_load_neon (r1 + x - bpp, bpp), fast_png_pred_neon (t1, a1, left, c1));
      c1 = left;
      uint32_t o = vget_lane_u32 (vreinterpret_u32_u8 (a1), 0);
      memcpy (d1 + x - bpp, &o, bpp);
    }
    a0 = vadd_u8 (fast_png_load_neon (r0 + x, bpp), fast_png_pred_neon (t0, a0, b0, c0));
    c0 = b0;
    uint32_t o = vget_lane_u32 (vreinterpret_u32_u8 (a0), 0);
    memcpy (d0 + x, &o, bpp);
  }
  if (t1) {
    a1 = vadd_u8 (fast_png_load_neon (r1 + n - bpp, bpp), fast_png_pred_neon (t1, a1, a0, c1));
    uint32_t o = vget_lane_u32 (vreinterpret_u32_u8 (a1), 0);
    memcpy (d1 + n - bpp, &o, bpp);
  }
}

static void
fast_png_filter_neon (int t0, uint8_t * d0, const uint8_t * r0, const uint8_t * prev, int t1, uint8_t * d1,
    const uint8_t * r1, size_t n, int bpp)
{
#define CASE(a, b) case a * 8 + b: \
    if (bpp == 4) fast_png_serial_neon (a, d0, r0, prev, b, d1, r1, n, 4); \
    else fast_png_serial_neon (a, d0, r0, prev, b, d1, r1, n, 3); \
    break;
  switch (t0 * 8 + t1) {
    CASE (3, 0) CASE (4, 0) CASE (3, 3) CASE (3, 4) CASE (4, 3) CASE (4, 4)
  }
#undef CASE
}
#endif

static inline uint8_t
fast_png_paeth_scalar (int a, int b, int c)
{
  int p = a + b - c;
  int pa = p >= a ? p - a : a - p;
  int pb = p >= b ? p - b : b - p;
  int pc = p >= c ? p - c : c - p;
  if (pa <= pb && pa <= pc)
    return (uint8_t) a;
  if (pb <= pc)
    return (uint8_t) b;
  return (uint8_t) c;
}

static inline void
fast_png_rgb_to_rgba (uint8_t * dst, const uint8_t * src, uint32_t w)
{
#if defined(__x86_64__) || defined(__i386__)
  if (fast_png_lib.cpu_ssse3) {
    fast_png_rgb_to_rgba_ssse3 (dst, src, w);
    return;
  }
#elif defined(__aarch64__)
  fast_png_rgb_to_rgba_neon (dst, src, w);
  return;
#endif
  for (uint32_t x = 0; x < w; x++) {
    dst[x * 4 + 0] = src[x * 3 + 0];
    dst[x * 4 + 1] = src[x * 3 + 1];
    dst[x * 4 + 2] = src[x * 3 + 2];
    dst[x * 4 + 3] = 255;
  }
}

static inline int
fast_png_unfilter_row (uint8_t ftype, uint8_t * dst, const uint8_t * raw, const uint8_t * prev, size_t rowb, int bpp)
{
  switch (ftype) {
    case 0: /* None */
      if (dst != raw)
        memcpy (dst, raw, rowb);
      return 1;
    case 1: /* Sub */
      if (bpp == 4) {
#if defined(__x86_64__) || defined(__i386__)
        if (fast_png_lib.cpu_ssse3) {
          fast_png_sub4_ssse3 (dst, raw, rowb);
          return 1;
        }
#elif defined(__aarch64__)
        fast_png_sub4_neon (dst, raw, rowb);
        return 1;
#endif
      }
      for (int k = 0; k < bpp && (size_t) k < rowb; k++)
        dst[k] = raw[k];
      for (size_t x = (size_t) bpp; x < rowb; x++)
        dst[x] = (uint8_t) (raw[x] + dst[x - bpp]);
      return 1;
    case 2: /* Up */
      if (!prev) {
        if (dst != raw)
          memcpy (dst, raw, rowb);
        return 1;
      }
#if defined(__x86_64__) || defined(__i386__)
      if (fast_png_lib.cpu_avx2) {
        fast_png_up_avx2 (dst, raw, prev, rowb);
        return 1;
      }
      {
        size_t x = 0;
        for (; x + 16 <= rowb; x += 16) {
          __m128i r = _mm_loadu_si128 ((const __m128i *) (raw + x));
          __m128i p = _mm_loadu_si128 ((const __m128i *) (prev + x));
          _mm_storeu_si128 ((__m128i *) (dst + x), _mm_add_epi8 (r, p));
        }
        for (; x < rowb; x++)
          dst[x] = (uint8_t) (raw[x] + prev[x]);
        return 1;
      }
#elif defined(__aarch64__)
      fast_png_up_neon (dst, raw, prev, rowb);
      return 1;
#else
      for (size_t x = 0; x < rowb; x++)
        dst[x] = (uint8_t) (raw[x] + prev[x]);
      return 1;
#endif
    case 3: /* Average: floored (a + b) >> 1 */
      if (!prev) {
        for (int k = 0; k < bpp && (size_t) k < rowb; k++)
          dst[k] = raw[k];
        for (size_t x = (size_t) bpp; x < rowb; x++)
          dst[x] = (uint8_t) (raw[x] + (dst[x - bpp] >> 1));
        return 1;
      }
#ifdef __aarch64__
      fast_png_filter_neon (3, dst, raw, prev, 0, NULL, NULL, rowb, bpp);
      return 1;
#endif
      for (int k = 0; k < bpp && (size_t) k < rowb; k++)
        dst[k] = (uint8_t) (raw[k] + (prev[k] >> 1));
      if (bpp == 4) {
        uint32_t a;
        memcpy (&a, dst, 4);
        for (size_t x = 4; x < rowb; x += 4) {
          uint32_t b, r;
          memcpy (&b, prev + x, 4);
          memcpy (&r, raw + x, 4);
          /* Exact byte-wise floor((a + b) / 2) via SWAR without carry across bytes */
          uint32_t avg = (a & b) + (((a ^ b) >> 1) & 0x7F7F7F7Fu);
          /* Byte-wise sum r + avg without carry across bytes */
          uint32_t res = ((r & 0x7F7F7F7Fu) + (avg & 0x7F7F7F7Fu)) ^ ((r ^ avg) & 0x80808080u);
          memcpy (dst + x, &res, 4);
          a = res;
        }
      } else {
        for (size_t x = (size_t) bpp; x < rowb; x++)
          dst[x] = (uint8_t) (raw[x] + (((unsigned) dst[x - bpp] + (unsigned) prev[x]) >> 1));
      }
      return 1;
    case 4: /* Paeth */
      if (!prev) {
        return fast_png_unfilter_row (1, dst, raw, NULL, rowb, bpp);
      }
#if defined(__x86_64__) || defined(__i386__)
      if (bpp == 4 && fast_png_lib.cpu_ssse3) {
        fast_png_paeth4_ssse3 (dst, raw, prev, rowb);
        return 1;
      }
#elif defined(__aarch64__)
      fast_png_filter_neon (4, dst, raw, prev, 0, NULL, NULL, rowb, bpp);
      return 1;
#endif
      for (int k = 0; k < bpp && (size_t) k < rowb; k++)
        dst[k] = (uint8_t) (raw[k] + prev[k]);
      for (size_t x = (size_t) bpp; x < rowb; x++)
        dst[x] = (uint8_t) (raw[x] + fast_png_paeth_scalar (dst[x - bpp], prev[x], prev[x - bpp]));
      return 1;
    default:
      return 0;
  }
}

typedef struct {
  uint8_t *row[2];              /* unfiltered rows, used in turn */
  const uint8_t *prev;          /* the row above, or NULL */
  uint8_t *rgba, *dst;          /* one expanded row; where the next one goes */
  uint32_t w, left;
  int bpp, stride;
} FastPngRows;

/* Rows are finished in cached memory and copied out whole: 1.4 times as fast on a Pi 4 as storing the RGBA pixels
 * straight into the frame. */
static size_t
fast_png_take_rows (void *user, const uint8_t * data, size_t n)
{
  FastPngRows *r = user;
  size_t rowb = (size_t) r->w * r->bpp, used = 0;
#ifdef __aarch64__
  int paired = 0;               /* cur was unfiltered with the row before it */
#endif
  for (; n - used > rowb; used += rowb + 1) {
    const uint8_t *cur = data + used + 1;
    if (!r->left)
      return (size_t) -1;
    if (data[used]) {
      uint8_t *row = r->row[r->left & 1];
#ifdef __aarch64__
      const uint8_t *next = cur + rowb;
      if (paired) {
        paired = 0;
      } else if (r->prev && r->left > 1 && n - used > 2 * rowb + 1 && (data[used] == 3 || data[used] == 4) &&
          (*next == 3 || *next == 4)) {
        fast_png_filter_neon (data[used], row, cur, r->prev, *next, r->row[(r->left - 1) & 1], next + 1, rowb, r->bpp);
        paired = 1;
      } else
#endif
      if (!fast_png_unfilter_row (data[used], row, cur, r->prev, rowb, r->bpp))
        return (size_t) -1;
      cur = row;
    }
    if (r->bpp == 3)
      fast_png_rgb_to_rgba (r->rgba, cur, r->w);
    memcpy (r->dst, r->bpp == 3 ? r->rgba : cur, (size_t) r->w * 4);
    r->dst += r->stride;
    r->left--;
    r->prev = cur;
  }
  /* data moves before the next call */
  if (used && r->prev >= data && r->prev < data + n)
    r->prev = memcpy (r->row[(r->left + 1) & 1], r->prev, rowb);
  return used;
}

/* Decode raw zlib IDAT slices for an already-validated 8-bit non-interlaced RGB/RGBA image.
 * Returns 1 on success, 0 to fall back to libpng16. */
static inline int
fast_png_decode_raw_rgba (FastPngScratch * sc, const uint8_t * base, const FastPngSlice * slices, guint n_slices,
    uint32_t w, uint32_t h, int color_type, uint8_t * dst, int dst_stride)
{
  if (!w || !h || !n_slices || (color_type != 2 && color_type != 6))
    return 0;
  int bpp = color_type == 6 ? 4 : 3;
  size_t rowb = (size_t) w * (size_t) bpp;
  size_t raw_need = 2 * rowb + (size_t) w * 4;
  if (raw_need > sc->rcap) {
    uint8_t *nr = g_try_realloc (sc->raw, raw_need);
    if (!nr)
      return 0;
    sc->raw = nr;
    sc->rcap = raw_need;
  }
  if (!sc->si)
    sc->si = g_new0 (StreamInflate, 1);
  FastPngRows r = { {sc->raw, sc->raw + rowb}, NULL, sc->raw + 2 * rowb, dst, w, h, bpp, dst_stride };
  return stream_inflate (sc->si, base, slices, n_slices, rowb, fast_png_take_rows, &r) && !r.left;
}

/* Decode a complete in-memory PNG file to straight-alpha RGBA when eligible.
 * Returns 1 on success, 0 to fall back to libpng16. */
static inline int
fast_png_decode_rgba (FastPngScratch * sc, const uint8_t * data, size_t len, uint32_t want_w, uint32_t want_h,
    uint8_t * dst, int dst_stride)
{
  static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
  if (len < 33 || memcmp (data, sig, 8) != 0)
    return 0;
  uint32_t ihdr_len = fast_png_be32 (data + 8);
  if (ihdr_len != 13 || memcmp (data + 12, "IHDR", 4) != 0)
    return 0;
  const uint8_t *ih = data + 16;
  uint32_t w = fast_png_be32 (ih);
  uint32_t h = fast_png_be32 (ih + 4);
  if (w != want_w || h != want_h)
    return 0;
  uint8_t bit_depth = ih[8], color_type = ih[9], comp = ih[10], filt = ih[11], interlace = ih[12];
  if (bit_depth != 8 || (color_type != 2 && color_type != 6) || comp != 0 || filt != 0 || interlace != 0)
    return 0;

  FastPngSlice stack_slices[8];
  FastPngSlice *slices = stack_slices;
  guint cap_slices = 8, n_slices = 0;
  int seen_idat = 0, seen_iend = 0;
  size_t pos = 8;
  while (pos + 12 <= len) {
    uint32_t clen = fast_png_be32 (data + pos);
    const uint8_t *ctype = data + pos + 4;
    if ((size_t) clen > len - pos - 12)
      break;
    if (memcmp (ctype, "IDAT", 4) == 0) {
      seen_idat = 1;
      if (n_slices == cap_slices) {
        guint ncap = cap_slices * 2;
        FastPngSlice *ns = (slices == stack_slices)
            ? g_new (FastPngSlice, ncap)
            : g_realloc (slices, ncap * sizeof (FastPngSlice));
        if (slices == stack_slices)
          memcpy (ns, stack_slices, n_slices * sizeof (FastPngSlice));
        slices = ns;
        cap_slices = ncap;
      }
      slices[n_slices].off = pos + 8;
      slices[n_slices].len = clen;
      n_slices++;
    } else if (memcmp (ctype, "IEND", 4) == 0) {
      seen_iend = 1;
      break;
    } else if (!seen_idat) {
      /* Colour chunks are left alone, as pngdec and FFmpeg do: libpng would change the pixels to sRGB. */
      if (memcmp (ctype, "tRNS", 4) == 0) {
        if (slices != stack_slices)
          g_free (slices);
        return 0;
      }
    }
    pos += 12 + (size_t) clen;
  }
  int ok = 0;
  if (seen_iend && n_slices > 0)
    ok = fast_png_decode_raw_rgba (sc, data, slices, n_slices, w, h, color_type, dst, dst_stride);
  if (slices != stack_slices)
    g_free (slices);
  return ok;
}

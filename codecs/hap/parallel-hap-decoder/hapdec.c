/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepihapdec: frame-parallel, SIMD-accelerated HAP / HAP Alpha / HAP Q decoder.
 *
 * Vidvox HAP stores each frame as independent 4x4 DXT1 (Hap1), DXT5 (Hap5), or
 * YCoCg-DXT5 (HapY) texture blocks compressed with Snappy (single stream or
 * chunked). Stock avdec_hap runs sequentially through FFmpeg's frame/slice loop;
 * cutepihapdec decodes complete frames across a work-stealing thread pool straight
 * into pooled output buffers using a bounds-checked Snappy decompressor and
 * SSSE3/NEON table-driven DXT block kernels matching FFmpeg texturedsp bit-for-bit. */
#include <gst/gst.h>
#include <gst/video/gstvideodecoder.h>
#include <gst/video/video.h>
#include "../../../common/aligned_pool.h"
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#ifdef __aarch64__
#include <arm_neon.h>
#endif

GST_DEBUG_CATEGORY_STATIC (hapdec_debug);
#define GST_CAT_DEFAULT hapdec_debug

#define MAX_WORKERS 32

typedef enum {
  HAP_FMT_NONE = 0,
  HAP_FMT_1 = 0x0B,  /* RGB DXT1 -> RGBx */
  HAP_FMT_5 = 0x0E,  /* RGBA DXT5 -> RGBA */
  HAP_FMT_Y = 0x0F,  /* YCoCg DXT5 -> RGBx */
} HapTexFmt;

enum {
  HAP_ST_DECODE_INSTRUCTIONS = 0x01,
  HAP_ST_COMPRESSOR_TABLE    = 0x02,
  HAP_ST_SIZE_TABLE          = 0x03,
  HAP_ST_OFFSET_TABLE        = 0x04,
};

enum {
  HAP_COMP_NONE    = 0xA0,
  HAP_COMP_SNAPPY  = 0xB0,
  HAP_COMP_COMPLEX = 0xC0,
};

/* Exact FFmpeg libavcodec/texturedsp.c 5->8 and 6->8 lookup tables. */
static const uint8_t LUT5[32] = {
  0, 8, 16, 25, 33, 41, 49, 58, 66, 74, 82, 90, 99, 107, 115, 123,
  132, 140, 148, 156, 164, 173, 181, 189, 197, 205, 214, 222, 230, 238, 247, 255
};

static const uint8_t LUT6[64] = {
  0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 45, 49, 53, 57, 61,
  65, 69, 73, 77, 81, 85, 89, 93, 97, 101, 105, 109, 113, 117, 121, 125,
  130, 134, 138, 142, 146, 150, 154, 158, 162, 166, 170, 174, 178, 182, 186, 190,
  194, 198, 202, 206, 210, 214, 219, 223, 227, 231, 235, 239, 243, 247, 251, 255
};

static uint8_t dxt_c_shuf[256][16] __attribute__((aligned(16)));
static uint8_t dxt_a_shuf[64][8] __attribute__((aligned(16)));
static uint8_t ycocg_y_shuf[64][16] __attribute__((aligned(16)));
#if defined(__x86_64__) || defined(__i386__)
static int hap_cpu_ssse3 = 0;
#endif

static void
hap_init_tables (void)
{
  static gsize once;
  if (g_once_init_enter (&once)) {
    for (int m = 0; m < 256; m++) {
      for (int p = 0; p < 4; p++) {
        uint8_t base = (uint8_t) (((m >> (p * 2)) & 3) * 4);
        dxt_c_shuf[m][p * 4 + 0] = base + 0;
        dxt_c_shuf[m][p * 4 + 1] = base + 1;
        dxt_c_shuf[m][p * 4 + 2] = base + 2;
        dxt_c_shuf[m][p * 4 + 3] = base + 3;
      }
    }
    for (int m = 0; m < 64; m++) {
      uint8_t a0 = (uint8_t) (m & 7);
      uint8_t a1 = (uint8_t) ((m >> 3) & 7);
      dxt_a_shuf[m][0] = 0x80; dxt_a_shuf[m][1] = 0x80; dxt_a_shuf[m][2] = 0x80; dxt_a_shuf[m][3] = a0;
      dxt_a_shuf[m][4] = 0x80; dxt_a_shuf[m][5] = 0x80; dxt_a_shuf[m][6] = 0x80; dxt_a_shuf[m][7] = a1;
      /* Broadcast 8-bit Y to R, G, B 16-bit lanes and 0x80 to A 16-bit lane (for delta + 255). */
      for (int c = 0; c < 3; c++) {
        ycocg_y_shuf[m][c * 2 + 0] = a0;
        ycocg_y_shuf[m][c * 2 + 1] = 0x80;
        ycocg_y_shuf[m][8 + c * 2 + 0] = a1;
        ycocg_y_shuf[m][8 + c * 2 + 1] = 0x80;
      }
      ycocg_y_shuf[m][6] = 0x80; ycocg_y_shuf[m][7] = 0x80;
      ycocg_y_shuf[m][14] = 0x80; ycocg_y_shuf[m][15] = 0x80;
    }
#if defined(__x86_64__) || defined(__i386__)
    hap_cpu_ssse3 = __builtin_cpu_supports ("ssse3") ? 1 : 0;
#endif
    g_once_init_leave (&once, 1);
  }
}

typedef struct _CutepiHapDec CutepiHapDec;

typedef struct {
  GstVideoCodecFrame *frame;
  GstBuffer *in;
  GstBuffer *out_buf;
  HapTexFmt fmt;
  gint w, h;
  gboolean done;
} Job;

typedef struct {
  CutepiHapDec *self;
  GThread *thread;
  uint8_t *dxt;
  size_t dxt_cap;
  gboolean quit;
} Worker;

struct _CutepiHapDec {
  GstVideoDecoder parent;
  gint n_workers;     /* 0 = auto (one per CPU) */
  gint n_active;
  gint max_in_flight; /* 0 = 2 * n_active */
  Worker workers[MAX_WORKERS];
  GQueue pending;
  GQueue todo;
  GMutex lock;
  GCond cond;
  GstVideoCodecState *input_state;
  HapTexFmt in_fmt;
  gint in_w, in_h;
  HapTexFmt neg_fmt;
  gint neg_w, neg_h;
  /* Reusable output buffer pool */
  GMutex pool_lock;
  GstBufferPool *pool;
  GstVideoFormat pool_vfmt;
  gint pool_w, pool_h;
  gint pool_stride;
  gsize pool_size;
};

typedef struct { GstVideoDecoderClass parent; } CutepiHapDecClass;
GType cutepi_hap_dec_get_type (void);
G_DEFINE_TYPE (CutepiHapDec, cutepi_hap_dec, GST_TYPE_VIDEO_DECODER);

enum { PROP_0, PROP_N_WORKERS, PROP_MAX_IN_FLIGHT };

static GstStaticPadTemplate sink_tmpl = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-hap, variant=(string){ Hap1, Hap5, HapY }"));
static GstStaticPadTemplate src_tmpl = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw, format=(string){ RGBx, RGBA }"));

static inline uint16_t
rd16le (const uint8_t * p)
{
  return (uint16_t) p[0] | ((uint16_t) p[1] << 8);
}

static inline uint32_t
rd24le (const uint8_t * p)
{
  return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16);
}

static inline uint32_t
rd32le (const uint8_t * p)
{
  return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

/* The picture a texture is decoded into while it is being decompressed: its rows are then still in the cache. Reading an
 * 8 MB texture back from memory is a sixth of a Hap Q frame's time on a Raspberry Pi 4. */
typedef struct {
  HapTexFmt fmt;
  uint8_t *dst;
  int stride, w, h;
  const uint8_t *dxt;
  int by;                       /* rows of blocks done */
} HapPicture;

static void decode_dxt_frame (HapTexFmt fmt, uint8_t * dst, int stride, int w, int h, const uint8_t * dxt);

/* The texture is complete up to have: decodes the rows of blocks in it, two or more at a time. Returns where the next
 * two end. */
static size_t
picture_update (HapPicture * p, size_t have)
{
  const size_t row = (size_t) ((p->w + 3) >> 2) * (p->fmt == HAP_FMT_1 ? 8 : 16);
  const int bh = (p->h + 3) >> 2, ready = (int) MIN (have / row, (size_t) bh);
  if (ready >= p->by + 2 || (ready == bh && ready > p->by)) {
    decode_dxt_frame (p->fmt, p->dst + (size_t) p->by * 4 * p->stride, p->stride, p->w, MIN (p->h, ready * 4) - p->by * 4,
        p->dxt + p->by * row);
    p->by = ready;
  }
  return (size_t) MIN (p->by + 2, bh) * row;
}

/* ---- Snappy decompressor (bounds-checked pure C) --------------------------- */

static gboolean
snappy_uncompress (const uint8_t * src, size_t src_len, uint8_t * dst, size_t dst_cap, size_t * out_len, HapPicture * pic)
{
  const size_t at = (size_t) (dst - pic->dxt);  /* where this chunk starts in the texture */
  size_t s = 0, d = 0, next = picture_update (pic, at);
  uint64_t ulen = 0;
  int shift = 0;
  for (;;) {
    if (s >= src_len || shift > 28)
      return FALSE;
    uint8_t c = src[s++];
    ulen |= (uint64_t) (c & 0x7fu) << shift;
    if (!(c & 0x80u))
      break;
    shift += 7;
  }
  if (ulen > dst_cap)
    return FALSE;

  while (s < src_len) {
    if (G_UNLIKELY (at + d >= next))
      next = picture_update (pic, at + d);
    uint8_t tag = src[s++];
    uint32_t type = tag & 3u;
    if (type == 0u) {
      size_t len = (size_t) (tag >> 2) + 1u;
      if (G_UNLIKELY (tag >= (60u << 2))) {
        int extra = (tag >> 2) - 59;
        if (s + (size_t) extra > src_len)
          return FALSE;
        len = 0;
        for (int i = 0; i < extra; i++)
          len |= (size_t) src[s++] << (i * 8);
        if (++len == 0)         /* wraps where size_t is 32 bits */
          return FALSE;
      }
      if (len > src_len - s || len > ulen - d)
        return FALSE;
      if (G_LIKELY (len <= 16 && src_len - s >= 16 && dst_cap - d >= 16))
        memcpy (dst + d, src + s, 16);  /* a fixed size needs no call; what is past len is written again later */
      else
        memcpy (dst + d, src + s, len);
      s += len;
      d += len;
    } else {
      size_t len, off;
      if (type == 1u) {
        if (s >= src_len)
          return FALSE;
        len = 4u + ((tag >> 2) & 7u);
        off = ((size_t) (tag >> 5) << 8) | src[s++];
      } else if (type == 2u) {
        if (s + 2u > src_len)
          return FALSE;
        len = 1u + (tag >> 2);
        off = (size_t) src[s] | ((size_t) src[s + 1] << 8);
        s += 2u;
      } else {
        if (s + 4u > src_len)
          return FALSE;
        len = 1u + (tag >> 2);
        off = rd32le (src + s);
        s += 4u;
      }
      if (G_UNLIKELY (off == 0 || off > d || d + len > ulen))
        return FALSE;
      uint8_t *outp = dst + d;
      const uint8_t *inp = outp - off;
      if (G_LIKELY (off >= 16 && dst_cap - d >= 64)) {
        for (size_t i = 0; i < len; i += 16)  /* len is at most 64 */
          memcpy (outp + i, inp + i, 16);
      } else if (off >= 16) {
        size_t i = 0;
        for (; i + 16 <= len; i += 16)
          memcpy (outp + i, inp + i, 16);
        if (i + 8 <= len) {
          memcpy (outp + i, inp + i, 8);
          i += 8;
        }
        for (; i < len; i++)
          outp[i] = inp[i];
      } else if (off >= 8) {
        size_t i = 0;
        for (; i + 8 <= len; i += 8)
          memcpy (outp + i, inp + i, 8);
        for (; i < len; i++)
          outp[i] = inp[i];
      } else {
        for (size_t i = 0; i < len; i++)
          outp[i] = inp[i];
      }
      d += len;
    }
  }
  if (d != ulen)
    return FALSE;
  *out_len = d;
  return TRUE;
}

/* ---- HAP section & chunk parser -------------------------------------------- */

static gboolean
hap_read_sec_hdr (const uint8_t * p, size_t avail, size_t * hdr_len, size_t * body_len, uint8_t * typ)
{
  if (avail < 4)
    return FALSE;
  uint32_t sz = rd24le (p);
  *typ = p[3];
  if (sz != 0) {
    *hdr_len = 4;
    *body_len = sz;
  } else {
    if (avail < 8)
      return FALSE;
    *hdr_len = 8;
    *body_len = rd32le (p + 4);
  }
  return *body_len <= avail - *hdr_len;
}

static gboolean
hap_decode_section (Worker * wk, const uint8_t * pkt, size_t pkt_len, HapPicture * pic, size_t need_dxt)
{
  size_t hlen = 0, blen = 0;
  uint8_t typ = 0;
  if (!hap_read_sec_hdr (pkt, pkt_len, &hlen, &blen, &typ))
    return FALSE;
  if ((typ & 0x0Fu) != (uint8_t) pic->fmt)
    return FALSE;

  const uint8_t *body = pkt + hlen;
  uint8_t comp = typ & 0xF0u;
  if (comp == HAP_COMP_NONE) {
    pic->dxt = body;
    return blen >= need_dxt;
  }

  if (need_dxt > wk->dxt_cap) {
    wk->dxt = g_realloc (wk->dxt, need_dxt);
    wk->dxt_cap = need_dxt;
  }
  pic->dxt = wk->dxt;

  if (comp == HAP_COMP_SNAPPY) {
    size_t got = 0;
    return snappy_uncompress (body, blen, wk->dxt, need_dxt, &got, pic) && got == need_dxt;
  }

  if (comp != HAP_COMP_COMPLEX)
    return FALSE;

  /* Chunked frame: Decode Instructions Container followed by chunk payloads. */
  size_t ih = 0, ilen = 0;
  uint8_t ityp = 0;
  if (!hap_read_sec_hdr (body, blen, &ih, &ilen, &ityp) || ityp != HAP_ST_DECODE_INSTRUCTIONS)
    return FALSE;

  const uint8_t *inst = body + ih;
  const uint8_t *comp_tbl = NULL;
  const uint8_t *size_tbl = NULL;
  const uint8_t *off_tbl = NULL;
  size_t nchunks = 0, size_len = 0, off_len = 0;

  for (size_t pos = 0; pos < ilen;) {
    size_t sh = 0, sl = 0;
    uint8_t st = 0;
    if (!hap_read_sec_hdr (inst + pos, ilen - pos, &sh, &sl, &st))
      return FALSE;
    const uint8_t *sbody = inst + pos + sh;
    if (st == HAP_ST_COMPRESSOR_TABLE) {
      comp_tbl = sbody;
      nchunks = sl;
    } else if (st == HAP_ST_SIZE_TABLE) {
      size_tbl = sbody;
      size_len = sl;
    } else if (st == HAP_ST_OFFSET_TABLE) {
      off_tbl = sbody;
      off_len = sl;
    }
    pos += sh + sl;
  }

  if (!comp_tbl || !size_tbl || nchunks == 0 || size_len != nchunks * 4u)
    return FALSE;
  if (off_tbl && off_len != nchunks * 4u)
    return FALSE;

  size_t chunks_base_off = ih + ilen;
  const uint8_t *chunks_base = body + chunks_base_off;
  size_t chunks_avail = blen - chunks_base_off;
  size_t running_in = 0;
  size_t dst_off = 0;

  for (size_t c = 0; c < nchunks; c++) {
    uint32_t csz = rd32le (size_tbl + c * 4u);
    size_t coff = off_tbl ? rd32le (off_tbl + c * 4u) : running_in;
    if (coff > chunks_avail || (size_t) csz > chunks_avail - coff)
      return FALSE;
    if (!off_tbl)
      running_in += csz;

    uint8_t alg = comp_tbl[c];
    const uint8_t *cptr = chunks_base + coff;
    if (alg == 0x0Au || alg == HAP_COMP_NONE) {
      if ((size_t) csz > need_dxt - dst_off)
        return FALSE;
      memcpy (wk->dxt + dst_off, cptr, csz);
      dst_off += csz;
    } else if (alg == 0x0Bu || alg == HAP_COMP_SNAPPY) {
      size_t got = 0;
      if (!snappy_uncompress (cptr, csz, wk->dxt + dst_off, need_dxt - dst_off, &got, pic))
        return FALSE;
      dst_off += got;
    } else {
      return FALSE;
    }
  }
  return dst_off == need_dxt;
}

/* ---- DXT block kernels (exact FFmpeg texturedsp integer math) --------------- */

#define DIV3(v) (((uint32_t) (v) * 1366u) >> 12)
#define DIV5(v) (((uint32_t) (v) * 1639u) >> 13)
#define DIV7(v) (((uint32_t) (v) * 2341u) >> 14)

static inline void
dxt1_palette (const uint8_t * blk, uint32_t col[4])
{
  uint16_t c0 = rd16le (blk), c1 = rd16le (blk + 2);
  uint32_t r0 = LUT5[c0 >> 11], g0 = LUT6[(c0 >> 5) & 63], b0 = LUT5[c0 & 31];
  uint32_t r1 = LUT5[c1 >> 11], g1 = LUT6[(c1 >> 5) & 63], b1 = LUT5[c1 & 31];
  col[0] = r0 | (g0 << 8) | (b0 << 16) | 0xFF000000u;
  col[1] = r1 | (g1 << 8) | (b1 << 16) | 0xFF000000u;
  if (c0 > c1) {
    col[2] = DIV3 (2 * r0 + r1) | (DIV3 (2 * g0 + g1) << 8) | (DIV3 (2 * b0 + b1) << 16) | 0xFF000000u;
    col[3] = DIV3 (r0 + 2 * r1) | (DIV3 (g0 + 2 * g1) << 8) | (DIV3 (b0 + 2 * b1) << 16) | 0xFF000000u;
  } else {
    col[2] = ((r0 + r1) >> 1) | (((g0 + g1) >> 1) << 8) | (((b0 + b1) >> 1) << 16) | 0xFF000000u;
    col[3] = 0xFF000000u;
  }
}

static inline void
dxt5_alpha_palette (const uint8_t * blk, uint8_t a[8], uint64_t * amask_out)
{
  uint32_t a0 = blk[0], a1 = blk[1];
  a[0] = (uint8_t) a0;
  a[1] = (uint8_t) a1;
  if (a0 > a1) {
    for (int i = 1; i < 7; i++)
      a[i + 1] = (uint8_t) DIV7 ((7 - i) * a0 + i * a1);
  } else {
    for (int i = 1; i < 5; i++)
      a[i + 1] = (uint8_t) DIV5 ((5 - i) * a0 + i * a1);
    a[6] = 0;
    a[7] = 255;
  }
  *amask_out = (uint64_t) blk[2] | ((uint64_t) blk[3] << 8) | ((uint64_t) blk[4] << 16) |
      ((uint64_t) blk[5] << 24) | ((uint64_t) blk[6] << 32) | ((uint64_t) blk[7] << 40);
}

static inline void
dxt5_rgb_palette (const uint8_t * cblk, uint32_t col0[4])
{
  uint16_t c0 = rd16le (cblk), c1 = rd16le (cblk + 2);
  uint32_t r0 = LUT5[c0 >> 11], g0 = LUT6[(c0 >> 5) & 63], b0 = LUT5[c0 & 31];
  uint32_t r1 = LUT5[c1 >> 11], g1 = LUT6[(c1 >> 5) & 63], b1 = LUT5[c1 & 31];
  col0[0] = r0 | (g0 << 8) | (b0 << 16);
  col0[1] = r1 | (g1 << 8) | (b1 << 16);
  col0[2] = DIV3 (2 * r0 + r1) | (DIV3 (2 * g0 + g1) << 8) | (DIV3 (2 * b0 + b1) << 16);
  col0[3] = DIV3 (r0 + 2 * r1) | (DIV3 (g0 + 2 * g1) << 8) | (DIV3 (b0 + 2 * b1) << 16);
}

static inline void
ycocg_delta_palette (const uint8_t * cblk, int16_t d[4][4])
{
  uint16_t c0 = rd16le (cblk), c1 = rd16le (cblk + 2);
  uint32_t r0 = LUT5[c0 >> 11], g0 = LUT6[(c0 >> 5) & 63], b0 = LUT5[c0 & 31];
  uint32_t r1 = LUT5[c1 >> 11], g1 = LUT6[(c1 >> 5) & 63], b1 = LUT5[c1 & 31];
  uint32_t rgb[4][3] = {
    { r0, g0, b0 },
    { r1, g1, b1 },
    { DIV3 (2 * r0 + r1), DIV3 (2 * g0 + g1), DIV3 (2 * b0 + b1) },
    { DIV3 (r0 + 2 * r1), DIV3 (g0 + 2 * g1), DIV3 (b0 + 2 * b1) },
  };
  for (int k = 0; k < 4; k++) {
    int co = (int) rgb[k][0] - 128;
    int cg = (int) rgb[k][1] - 128;
    int scale = (int) (rgb[k][2] >> 3) + 1;
    int co_s = G_LIKELY (scale == 1) ? co : co / scale;
    int cg_s = G_LIKELY (scale == 1) ? cg : cg / scale;
    d[k][0] = (int16_t) (co_s - cg_s);
    d[k][1] = (int16_t) cg_s;
    d[k][2] = (int16_t) (-co_s - cg_s);
    d[k][3] = 255;
  }
}

#if defined(__x86_64__) || defined(__i386__)
static __attribute__((target("ssse3"))) void
decode_hap1_full_ssse3 (uint8_t * dst, int stride, const uint8_t * dxt, int bw_full, int bh_full)
{
  for (int by = 0; by < bh_full; by++) {
    uint8_t *row_base = dst + (size_t) (by * 4) * stride;
    for (int bx = 0; bx < bw_full; bx++, dxt += 8) {
      uint32_t col[4];
      dxt1_palette (dxt, col);
      uint32_t mask = rd32le (dxt + 4);
      __m128i pal = _mm_loadu_si128 ((const __m128i *) col);
      uint8_t *out = row_base + (size_t) bx * 16;
      for (int y = 0; y < 4; y++) {
        __m128i sh = _mm_load_si128 ((const __m128i *) dxt_c_shuf[(mask >> (y * 8)) & 0xFFu]);
        _mm_storeu_si128 ((__m128i *) (out + (size_t) y * stride), _mm_shuffle_epi8 (pal, sh));
      }
    }
  }
}

static __attribute__((target("ssse3"))) void
decode_hap5_full_ssse3 (uint8_t * dst, int stride, const uint8_t * dxt, int bw_full, int bh_full)
{
  for (int by = 0; by < bh_full; by++) {
    uint8_t *row_base = dst + (size_t) (by * 4) * stride;
    for (int bx = 0; bx < bw_full; bx++, dxt += 16) {
      uint8_t a[8] __attribute__((aligned(8)));
      uint64_t amask = 0;
      dxt5_alpha_palette (dxt, a, &amask);
      uint32_t col0[4];
      dxt5_rgb_palette (dxt + 8, col0);
      uint32_t mask = rd32le (dxt + 12);
      __m128i pal_rgb = _mm_loadu_si128 ((const __m128i *) col0);
      __m128i pal_a = _mm_loadl_epi64 ((const __m128i *) a);
      uint8_t *out = row_base + (size_t) bx * 16;
      for (int y = 0; y < 4; y++) {
        uint32_t cm = (mask >> (y * 8)) & 0xFFu;
        uint32_t am = (uint32_t) ((amask >> (y * 12)) & 0xFFFu);
        __m128i sc = _mm_load_si128 ((const __m128i *) dxt_c_shuf[cm]);
        __m128i sa = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((const __m128i *) dxt_a_shuf[am & 63u]),
            _mm_loadl_epi64 ((const __m128i *) dxt_a_shuf[am >> 6]));
        __m128i rgb = _mm_shuffle_epi8 (pal_rgb, sc);
        __m128i alp = _mm_shuffle_epi8 (pal_a, sa);
        _mm_storeu_si128 ((__m128i *) (out + (size_t) y * stride), _mm_or_si128 (rgb, alp));
      }
    }
  }
}

static __attribute__((target("ssse3"))) void
decode_hapy_full_ssse3 (uint8_t * dst, int stride, const uint8_t * dxt, int bw_full, int bh_full)
{
  for (int by = 0; by < bh_full; by++) {
    uint8_t *row_base = dst + (size_t) (by * 4) * stride;
    for (int bx = 0; bx < bw_full; bx++, dxt += 16) {
      uint8_t a[8] __attribute__((aligned(8)));
      uint64_t amask = 0;
      dxt5_alpha_palette (dxt, a, &amask);
      int16_t d[4][4] __attribute__((aligned(16)));
      ycocg_delta_palette (dxt + 8, d);
      uint32_t mask = rd32le (dxt + 12);
      __m128i pal_y = _mm_loadl_epi64 ((const __m128i *) a);
      uint8_t *out = row_base + (size_t) bx * 16;
      for (int y = 0; y < 4; y++) {
        uint32_t cm = (mask >> (y * 8)) & 0xFFu;
        uint32_t am = (uint32_t) ((amask >> (y * 12)) & 0xFFFu);
        __m128i y01 = _mm_shuffle_epi8 (pal_y, _mm_load_si128 ((const __m128i *) ycocg_y_shuf[am & 63u]));
        __m128i y23 = _mm_shuffle_epi8 (pal_y, _mm_load_si128 ((const __m128i *) ycocg_y_shuf[am >> 6]));
        __m128i d01 = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((const __m128i *) d[cm & 3u]),
            _mm_loadl_epi64 ((const __m128i *) d[(cm >> 2) & 3u]));
        __m128i d23 = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((const __m128i *) d[(cm >> 4) & 3u]),
            _mm_loadl_epi64 ((const __m128i *) d[(cm >> 6) & 3u]));
        __m128i p01 = _mm_add_epi16 (y01, d01);
        __m128i p23 = _mm_add_epi16 (y23, d23);
        _mm_storeu_si128 ((__m128i *) (out + (size_t) y * stride), _mm_packus_epi16 (p01, p23));
      }
    }
  }
}
#endif

static inline __attribute__((always_inline)) void
decode_block_scalar (HapTexFmt fmt, uint8_t * dst, int stride, const uint8_t * blk, int wclip, int hclip)
{
  uint32_t tmp[4][4];
  uint8_t *out = (wclip == 4 && hclip == 4) ? dst : (uint8_t *) tmp;
  int ostr = (wclip == 4 && hclip == 4) ? stride : 16;

  if (fmt == HAP_FMT_1) {
    uint32_t col[4];
    dxt1_palette (blk, col);
    uint32_t mask = rd32le (blk + 4);
#ifdef __aarch64__
    uint8x16_t pal = vreinterpretq_u8_u32 (vld1q_u32 (col));
    for (int y = 0; y < 4; y++) {
      uint8x16_t sh = vld1q_u8 (dxt_c_shuf[(mask >> (y * 8)) & 0xFFu]);
      vst1q_u8 (out + (size_t) y * ostr, vqtbl1q_u8 (pal, sh));
    }
#else
    for (int y = 0; y < 4; y++) {
      uint32_t *d = (uint32_t *) (out + (size_t) y * ostr);
      for (int x = 0; x < 4; x++) {
        d[x] = col[mask & 3u];
        mask >>= 2;
      }
    }
#endif
  } else {
    uint8_t a[8];
    uint64_t amask = 0;
    dxt5_alpha_palette (blk, a, &amask);
    uint32_t mask = rd32le (blk + 12);
    if (fmt == HAP_FMT_5) {
      uint32_t col0[4];
      dxt5_rgb_palette (blk + 8, col0);
#ifdef __aarch64__
      uint8x16_t pal_rgb = vreinterpretq_u8_u32 (vld1q_u32 (col0));
      uint8x16_t pal_a = vcombine_u8 (vld1_u8 (a), vdup_n_u8 (0));
      for (int y = 0; y < 4; y++) {
        uint32_t cm = (mask >> (y * 8)) & 0xFFu;
        uint32_t am = (uint32_t) ((amask >> (y * 12)) & 0xFFFu);
        uint8x16_t sa = vcombine_u8 (vld1_u8 (dxt_a_shuf[am & 63u]), vld1_u8 (dxt_a_shuf[am >> 6]));
        uint8x16_t rgb = vqtbl1q_u8 (pal_rgb, vld1q_u8 (dxt_c_shuf[cm]));
        uint8x16_t alp = vqtbl1q_u8 (pal_a, sa);
        vst1q_u8 (out + (size_t) y * ostr, vorrq_u8 (rgb, alp));
      }
#else
      for (int y = 0; y < 4; y++) {
        uint32_t *d = (uint32_t *) (out + (size_t) y * ostr);
        for (int x = 0; x < 4; x++) {
          d[x] = col0[mask & 3u] | ((uint32_t) a[amask & 7u] << 24);
          mask >>= 2;
          amask >>= 3;
        }
      }
#endif
    } else { /* HAP_FMT_Y */
      int16_t d[4][4];
      ycocg_delta_palette (blk + 8, d);
      for (int y = 0; y < 4; y++) {
        uint8_t *row = out + (size_t) y * ostr;
        for (int x = 0; x < 4; x++) {
          const int16_t *dk = d[mask & 3u];
          int Y = (int) a[amask & 7u];
          int R = Y + dk[0];
          int G = Y + dk[1];
          int B = Y + dk[2];
          row[x * 4 + 0] = (uint8_t) (R < 0 ? 0 : R > 255 ? 255 : R);
          row[x * 4 + 1] = (uint8_t) (G < 0 ? 0 : G > 255 ? 255 : G);
          row[x * 4 + 2] = (uint8_t) (B < 0 ? 0 : B > 255 ? 255 : B);
          row[x * 4 + 3] = 255;
          mask >>= 2;
          amask >>= 3;
        }
      }
    }
  }

  if (wclip < 4 || hclip < 4) {
    for (int y = 0; y < hclip; y++)
      memcpy (dst + (size_t) y * stride, tmp[y], (size_t) wclip * 4u);
  }
}

#ifdef __aarch64__
/* Whole Hap Q blocks into 4 rows: decode_block_scalar's integer math, with the palettes made in vectors. A colour
 * difference is -255..256; adding its positive part and then taking off its negative part in bytes clamps the same. */
static void
decode_hapy_row_neon (uint8_t * rows, size_t row, const uint8_t * blk, int bw)
{
  static const uint8_t wa[2][16] = { { 5, 0, 4, 3, 2, 1, 0, 0, 7, 0, 6, 5, 4, 3, 2, 1 },
    { 0, 5, 1, 2, 3, 4, 0, 0, 0, 7, 1, 2, 3, 4, 5, 6 } };
  static const int16_t wc[2][4] = { { 3, 0, 2, 1 }, { 0, 3, 1, 2 } };
  /* 32768 / scale rounded up: exact for |difference| <= 128 */
  static const int16_t inv[33] = { 0, 0, 16385, 10923, 8193, 6554, 5462, 4682, 4097, 3641, 3277, 2979, 2731, 2521, 2341,
    2185, 2049, 1928, 1821, 1725, 1639, 1561, 1490, 1425, 1366, 1311, 1261, 1214, 1171, 1130, 1093, 1058, 1025 };
  const int16x4_t w0 = vld1_s16 (wc[0]), w1 = vld1_s16 (wc[1]), mid = vdup_n_s16 (128);
  for (int bx = 0; bx < bw; bx++, blk += 16, rows += 16) {
    const int big = blk[0] > blk[1];
    uint8x8_t ya = vmovn_u16 (vreinterpretq_u16_s16 (vqdmulhq_n_s16 (vreinterpretq_s16_u16 (vmlal_u8 (vmull_u8 (
            vdup_n_u8 (blk[0]), vld1_u8 (wa[0] + 8 * big)), vdup_n_u8 (blk[1]), vld1_u8 (wa[1] + 8 * big))),
            big ? 4682 : 6556)));
    if (!big)
      ya = vset_lane_u8 (255, ya, 7);
    const uint8x16_t pal_y = vcombine_u8 (ya, vdup_n_u8 (0));

    const unsigned c0 = rd16le (blk + 8), c1 = rd16le (blk + 10);
#define MIX(a, b) vqdmulh_n_s16 (vmla_n_s16 (vmul_n_s16 (w0, (int16_t) (a)), w1, (int16_t) (b)), 10928)
    int16x4_t co = vsub_s16 (MIX (LUT5[c0 >> 11], LUT5[c1 >> 11]), mid);
    int16x4_t cg = vsub_s16 (MIX (LUT6[(c0 >> 5) & 63], LUT6[(c1 >> 5) & 63]), mid);
    const unsigned b0 = LUT5[c0 & 31], b1 = LUT5[c1 & 31];
#undef MIX
    if (b0 >= 8 || b1 >= 8) {
      const unsigned b[4] = { b0, b1, DIV3 (2 * b0 + b1), DIV3 (b0 + 2 * b1) };
      int16_t m[4];
      for (int k = 0; k < 4; k++)
        m[k] = inv[(b[k] >> 3) + 1];
      const int16x4_t mul = vld1_s16 (m);
      const uint16x4_t whole = vceq_s16 (mul, vdup_n_s16 (0));
      const int16x4_t so = vshr_n_s16 (co, 15), sg = vshr_n_s16 (cg, 15);
      co = vbsl_s16 (whole, co, vsub_s16 (veor_s16 (vqdmulh_s16 (vabs_s16 (co), mul), so), so));
      cg = vbsl_s16 (whole, cg, vsub_s16 (veor_s16 (vqdmulh_s16 (vabs_s16 (cg), mul), sg), sg));
    }
    const int16x4x2_t rb = vzip_s16 (vsub_s16 (co, cg), vneg_s16 (vadd_s16 (co, cg)));
    const int16x4x2_t ga = vzip_s16 (cg, vdup_n_s16 (255));
    const int16x8x2_t d = vzipq_s16 (vcombine_s16 (rb.val[0], rb.val[1]), vcombine_s16 (ga.val[0], ga.val[1]));
    const uint8x16_t add = vcombine_u8 (vqmovun_s16 (d.val[0]), vqmovun_s16 (d.val[1]));
    const uint8x16_t sub = vcombine_u8 (vqmovun_s16 (vnegq_s16 (d.val[0])), vqmovun_s16 (vnegq_s16 (d.val[1])));

    uint64_t am = (uint64_t) rd32le (blk + 2) | (uint64_t) rd16le (blk + 6) << 32;
    for (int y = 0; y < 4; y++, am >>= 12) {
      const uint8x16_t c = vld1q_u8 (dxt_c_shuf[blk[12 + y]]);
      const uint8x16_t l = vuzp1q_u8 (vld1q_u8 (ycocg_y_shuf[am & 63]), vld1q_u8 (ycocg_y_shuf[(am >> 6) & 63]));
      vst1q_u8 (rows + y * row, vqsubq_u8 (vqaddq_u8 (vqtbl1q_u8 (pal_y, l), vqtbl1q_u8 (add, c)), vqtbl1q_u8 (sub, c)));
    }
  }
}

/* The palettes of 8 DXT1 blocks (dxt1_palette, same integer math; the multiplications replace its tables). */
static inline void
dxt1_palette_x8 (uint16x8_t c0, uint16x8_t c1, uint32_t col[32])
{
  uint8x8x4_t p[4];
  uint16x8_t e0[3], e1[3], four = vcgtq_u16 (c0, c1);
  uint16x8_t m5 = vdupq_n_u16 (31), m6 = vdupq_n_u16 (63), r5 = vdupq_n_u16 (16), r6 = vdupq_n_u16 (32);
  e0[0] = vshrq_n_u16 (vmlaq_n_u16 (r5, vshrq_n_u16 (c0, 11), 263), 5);
  e1[0] = vshrq_n_u16 (vmlaq_n_u16 (r5, vshrq_n_u16 (c1, 11), 263), 5);
  e0[1] = vshrq_n_u16 (vmlaq_n_u16 (r6, vandq_u16 (vshrq_n_u16 (c0, 5), m6), 259), 6);
  e1[1] = vshrq_n_u16 (vmlaq_n_u16 (r6, vandq_u16 (vshrq_n_u16 (c1, 5), m6), 259), 6);
  e0[2] = vshrq_n_u16 (vmlaq_n_u16 (r5, vandq_u16 (c0, m5), 263), 5);
  e1[2] = vshrq_n_u16 (vmlaq_n_u16 (r5, vandq_u16 (c1, m5), 263), 5);
  for (int k = 0; k < 3; k++) {
    uint16x8_t sum = vaddq_u16 (e0[k], e1[k]);
    uint16x8_t a = vreinterpretq_u16_s16 (vqdmulhq_n_s16 (vreinterpretq_s16_u16 (vaddq_u16 (sum, e0[k])), 10923));
    uint16x8_t b = vreinterpretq_u16_s16 (vqdmulhq_n_s16 (vreinterpretq_s16_u16 (vaddq_u16 (sum, e1[k])), 10923));
    p[0].val[k] = vmovn_u16 (e0[k]);
    p[1].val[k] = vmovn_u16 (e1[k]);
    p[2].val[k] = vmovn_u16 (vbslq_u16 (four, a, vshrq_n_u16 (sum, 1)));
    p[3].val[k] = vmovn_u16 (vandq_u16 (four, b));
  }
  uint32_t c[4][8];
  for (int i = 0; i < 4; i++) {
    p[i].val[3] = vdup_n_u8 (255);
    vst4_u8 ((uint8_t *) c[i], p[i]);
  }
  for (int h = 0; h < 8; h += 4) {
    uint32x4x4_t q = { { vld1q_u32 (c[0] + h), vld1q_u32 (c[1] + h), vld1q_u32 (c[2] + h), vld1q_u32 (c[3] + h) } };
    vst4q_u32 (col + 4 * h, q);
  }
}

/* Whole groups of 8 DXT1 blocks into 4 rows; returns the blocks done. */
static int
decode_hap1_row_neon (uint8_t * rows, size_t row, const uint8_t * blk, int bw)
{
  int bx = 0;
  for (; bx + 8 <= bw; bx += 8, blk += 64, rows += 128) {
    uint16x8x4_t b = vld4q_u16 ((const uint16_t *) blk);
    uint32_t col[32];
    dxt1_palette_x8 (b.val[0], b.val[1], col);
    for (int i = 0; i < 8; i++) {
      uint8x16_t pal = vreinterpretq_u8_u32 (vld1q_u32 (col + 4 * i));
      for (int y = 0; y < 4; y++)
        vst1q_u8 (rows + y * row + i * 16, vqtbl1q_u8 (pal, vld1q_u8 (dxt_c_shuf[blk[i * 8 + 4 + y]])));
    }
  }
  return bx;
}
#endif

static void
decode_dxt_frame (HapTexFmt fmt, uint8_t * dst, int stride, int w, int h, const uint8_t * dxt)
{
  int bw = (w + 3) >> 2;
  int bh = (h + 3) >> 2;
  int bw_full = w >> 2;
  int bh_full = h >> 2;
  int bsz = fmt == HAP_FMT_1 ? 8 : 16;

#if defined(__x86_64__) || defined(__i386__)
  if (hap_cpu_ssse3 && bw == bw_full && bh == bh_full) {
    if (fmt == HAP_FMT_1) decode_hap1_full_ssse3 (dst, stride, dxt, bw_full, bh_full);
    else if (fmt == HAP_FMT_5) decode_hap5_full_ssse3 (dst, stride, dxt, bw_full, bh_full);
    else decode_hapy_full_ssse3 (dst, stride, dxt, bw_full, bh_full);
    return;
  }
  if (hap_cpu_ssse3 && bw_full > 0 && bh_full > 0) {
    for (int by = 0; by < bh_full; by++) {
      const uint8_t *row_dxt = dxt + (size_t) by * bw * bsz;
      uint8_t *row_dst = dst + (size_t) (by * 4) * stride;
      if (fmt == HAP_FMT_1) decode_hap1_full_ssse3 (row_dst, stride, row_dxt, bw_full, 1);
      else if (fmt == HAP_FMT_5) decode_hap5_full_ssse3 (row_dst, stride, row_dxt, bw_full, 1);
      else decode_hapy_full_ssse3 (row_dst, stride, row_dxt, bw_full, 1);
      if (bw_full < bw)
        decode_block_scalar (fmt, row_dst + (size_t) bw_full * 16, stride,
            row_dxt + (size_t) bw_full * bsz, w - bw_full * 4, 4);
    }
    if (bh_full < bh) {
      const uint8_t *row_dxt = dxt + (size_t) bh_full * bw * bsz;
      uint8_t *row_dst = dst + (size_t) (bh_full * 4) * stride;
      int hclip = h - bh_full * 4;
      for (int bx = 0; bx < bw; bx++) {
        int wclip = (bx < bw_full) ? 4 : (w - bx * 4);
        decode_block_scalar (fmt, row_dst + (size_t) bx * 16, stride, row_dxt + (size_t) bx * bsz, wclip, hclip);
      }
    }
    return;
  }
#endif

#ifdef __aarch64__
  /* Writing 4x4 blocks straight to the picture makes a Cortex-A72 read each cache line before it overwrites it, and
   * the memory bus is the limit at 2160p. Build 4 rows in the cache, then write them as whole rows. */
  size_t row = (size_t) bw * 16;
  uint8_t *rows = g_try_malloc (row * 4);
  for (int by = 0; rows && by < bh; by++) {
    const uint8_t *blk = dxt + (size_t) by * bw * bsz;
    if (fmt == HAP_FMT_Y)
      decode_hapy_row_neon (rows, row, blk, bw);
    else for (int bx = fmt == HAP_FMT_1 ? decode_hap1_row_neon (rows, row, blk, bw) : 0; bx < bw; bx++)
      decode_block_scalar (fmt, rows + (size_t) bx * 16, (int) row, blk + (size_t) bx * bsz, 4, 4);
    for (int y = by * 4; y < MIN (by * 4 + 4, h); y++)
      memcpy (dst + (size_t) y * stride, rows + (size_t) (y & 3) * row, (size_t) w * 4);
  }
  g_free (rows);
  if (rows)
    return;
#endif

  for (int by = 0; by < bh; by++) {
    int hclip = (by < bh_full) ? 4 : (h - by * 4);
    for (int bx = 0; bx < bw; bx++) {
      int wclip = (bx < bw_full) ? 4 : (w - bx * 4);
      decode_block_scalar (fmt, dst + (size_t) (by * 4) * stride + (size_t) bx * 16, stride,
          dxt + ((size_t) by * bw + bx) * bsz, wclip, hclip);
    }
  }
}

/* ---- Buffer pool & work-stealing workers ----------------------------------- */

static gint
resolve_n_workers (CutepiHapDec * self)
{
  if (self->n_workers > 0)
    return CLAMP (self->n_workers, 1, MAX_WORKERS);
  return CLAMP ((gint) g_get_num_processors (), 1, 8);
}

static void
drop_pool (CutepiHapDec * self)
{
  g_mutex_lock (&self->pool_lock);
  if (self->pool) {
    gst_buffer_pool_set_active (self->pool, FALSE);
    gst_clear_object (&self->pool);
  }
  self->pool_vfmt = GST_VIDEO_FORMAT_UNKNOWN;
  self->pool_w = self->pool_h = 0;
  g_mutex_unlock (&self->pool_lock);
}

static GstBuffer *
acquire_out_buffer (CutepiHapDec * self, GstVideoFormat vfmt, gint w, gint h, gint * out_stride)
{
  gint stride = 0;

  g_mutex_lock (&self->pool_lock);
  if (!self->pool || self->pool_vfmt != vfmt || self->pool_w != w || self->pool_h != h) {
    if (self->pool) {
      gst_buffer_pool_set_active (self->pool, FALSE);
      gst_clear_object (&self->pool);
    }
    stride = w * 4;
    gsize total = (gsize) stride * (gsize) h;
    GstBufferPool *p = gst_buffer_pool_new ();
    GstCaps *caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING,
        gst_video_format_to_string (vfmt), "width", G_TYPE_INT, w, "height", G_TYPE_INT, h, NULL);
    GstStructure *cfg = gst_buffer_pool_get_config (p);
    guint min_bufs = CLAMP ((guint) (self->n_active + 4), 4u, 12u);
    gst_buffer_pool_config_set_params (cfg, caps, (guint) total, min_bufs, 0);
    cutepi_align_config (cfg);
    gst_buffer_pool_set_config (p, cfg);
    gst_caps_unref (caps);
    if (gst_buffer_pool_set_active (p, TRUE)) {
      self->pool = p;
      self->pool_vfmt = vfmt;
      self->pool_w = w;
      self->pool_h = h;
      self->pool_stride = stride;
      self->pool_size = total;
    } else {
      gst_object_unref (p);
    }
  }
  /* with the lock: another worker's new size would shut the pool down before this one got its buffer. It never blocks,
   * the pool has no maximum */
  GstBuffer *buf = NULL;
  if (self->pool && gst_buffer_pool_acquire_buffer (self->pool, &buf, NULL) != GST_FLOW_OK)
    buf = NULL;
  *out_stride = self->pool_stride;
  g_mutex_unlock (&self->pool_lock);
  return buf;
}

static gboolean
decode_job (Worker * wk, Job * j)
{
  if (j->w <= 0 || j->h <= 0 || j->fmt == HAP_FMT_NONE)
    return FALSE;
  GstVideoFormat vfmt = j->fmt == HAP_FMT_5 ? GST_VIDEO_FORMAT_RGBA : GST_VIDEO_FORMAT_RGBx;
  size_t bw = (size_t) ((j->w + 3) >> 2);
  size_t bh = (size_t) ((j->h + 3) >> 2);
  size_t need_dxt = bw * bh * (j->fmt == HAP_FMT_1 ? 8u : 16u);

  gint stride = 0;
  GstBuffer *out = acquire_out_buffer (wk->self, vfmt, j->w, j->h, &stride);
  if (!out)
    return FALSE;
  GstMapInfo mi, mo;
  if (!gst_buffer_map (out, &mo, GST_MAP_WRITE)) {
    gst_buffer_unref (out);
    return FALSE;
  }
  gboolean ok = gst_buffer_map (j->in, &mi, GST_MAP_READ);
  if (ok) {
    HapPicture pic = { .fmt = j->fmt, .dst = mo.data, .stride = stride, .w = j->w, .h = j->h };
    ok = hap_decode_section (wk, mi.data, mi.size, &pic, need_dxt);
    if (ok)
      picture_update (&pic, need_dxt);
    gst_buffer_unmap (j->in, &mi);
  }
  gst_buffer_unmap (out, &mo);
  if (!ok) {
    gst_buffer_unref (out);
    return FALSE;
  }

  if (!gst_buffer_get_video_meta (out)) {
    gsize off[GST_VIDEO_MAX_PLANES] = { 0 };
    gint str[GST_VIDEO_MAX_PLANES] = { stride };
    GstVideoMeta *vm = gst_buffer_add_video_meta_full (out, GST_VIDEO_FRAME_FLAG_NONE, vfmt,
        (guint) j->w, (guint) j->h, 1, off, str);
    GST_META_FLAG_SET (vm, GST_META_FLAG_POOLED);
  }
  j->out_buf = out;
  return TRUE;
}

static gpointer
worker_main (gpointer data)
{
  Worker *w = data;
  CutepiHapDec *self = w->self;
  g_mutex_lock (&self->lock);
  for (;;) {
    while (!w->quit && g_queue_is_empty (&self->todo))
      g_cond_wait (&self->cond, &self->lock);
    if (w->quit)
      break;
    Job *j = g_queue_pop_head (&self->todo);
    g_mutex_unlock (&self->lock);

    decode_job (w, j);

    g_mutex_lock (&self->lock);
    j->done = TRUE;
    g_cond_broadcast (&self->cond);
  }
  g_mutex_unlock (&self->lock);
  return NULL;
}

static void
job_free (Job * j)
{
  if (j->in) gst_buffer_unref (j->in);
  if (j->out_buf) gst_buffer_unref (j->out_buf);
  g_free (j);
}

static void
wait_all (CutepiHapDec * self)
{
  g_mutex_lock (&self->lock);
  for (GList * l = self->pending.head; l; l = l->next)
    while (!((Job *) l->data)->done)
      g_cond_wait (&self->cond, &self->lock);
  g_mutex_unlock (&self->lock);
}

static gboolean
h_start (GstVideoDecoder * dec)
{
  CutepiHapDec *self = (CutepiHapDec *) dec;
  self->in_fmt = HAP_FMT_NONE;
  self->neg_fmt = HAP_FMT_NONE;
  self->in_w = self->in_h = self->neg_w = self->neg_h = 0;
  self->n_active = resolve_n_workers (self);
  for (int i = 0; i < self->n_active; i++) {
    Worker *w = &self->workers[i];
    memset (w, 0, sizeof *w);
    w->self = self;
    w->thread = g_thread_new ("hap-decode", worker_main, w);
  }
  return TRUE;
}

static gboolean
h_stop (GstVideoDecoder * dec)
{
  CutepiHapDec *self = (CutepiHapDec *) dec;
  wait_all (self);
  Job *j;
  while ((j = g_queue_pop_head (&self->pending))) {
    gst_video_decoder_release_frame (dec, j->frame);
    job_free (j);
  }
  g_mutex_lock (&self->lock);
  for (int i = 0; i < MAX_WORKERS; i++)
    self->workers[i].quit = TRUE;
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
  for (int i = 0; i < MAX_WORKERS; i++) {
    Worker *w = &self->workers[i];
    if (w->thread) {
      g_thread_join (w->thread);
      w->thread = NULL;
    }
    g_clear_pointer (&w->dxt, g_free);
    w->dxt_cap = 0;
  }
  self->n_active = 0;
  drop_pool (self);
  g_clear_pointer (&self->input_state, gst_video_codec_state_unref);
  return TRUE;
}

static gboolean
h_set_format (GstVideoDecoder * dec, GstVideoCodecState * state)
{
  CutepiHapDec *self = (CutepiHapDec *) dec;
  g_clear_pointer (&self->input_state, gst_video_codec_state_unref);
  self->input_state = gst_video_codec_state_ref (state);

  GstStructure *st = gst_caps_get_structure (state->caps, 0);
  const gchar *var = gst_structure_get_string (st, "variant");
  gint w = 0, h = 0;
  gst_structure_get_int (st, "width", &w);
  gst_structure_get_int (st, "height", &h);
  self->in_w = w;
  self->in_h = h;
  if (var && !strcmp (var, "Hap1")) self->in_fmt = HAP_FMT_1;
  else if (var && !strcmp (var, "Hap5")) self->in_fmt = HAP_FMT_5;
  else if (var && !strcmp (var, "HapY")) self->in_fmt = HAP_FMT_Y;
  else {
    GST_ELEMENT_ERROR (self, STREAM, CODEC_NOT_FOUND, ("unsupported HAP variant %s", var ? var : "(none)"), (NULL));
    return FALSE;
  }
  self->neg_fmt = HAP_FMT_NONE;
  /* The size comes from the file, and the pool holds a dozen pictures: refuse more than 32 megapixels. */
  GstVideoInfo vi;              /* GStreamer has limits of its own, e.g. on 1x16777216 */
  return w > 0 && h > 0 && (guint64) w * h <= (32u << 20) && gst_video_info_set_format (&vi, GST_VIDEO_FORMAT_RGBx, w, h);
}

static GstFlowReturn
finish_oldest (CutepiHapDec * self)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  g_mutex_lock (&self->lock);
  Job *j = g_queue_pop_head (&self->pending);
  if (!j) {
    g_mutex_unlock (&self->lock);
    return GST_FLOW_OK;
  }
  while (!j->done)
    g_cond_wait (&self->cond, &self->lock);
  g_mutex_unlock (&self->lock);

  GstVideoCodecFrame *f = j->frame;
  if (!j->out_buf) {
    job_free (j);
    GST_WARNING_OBJECT (self, "frame %u could not be decoded", f->system_frame_number);
    gst_video_decoder_release_frame (dec, f);
    return GST_FLOW_OK;
  }
  if (self->neg_fmt != j->fmt || self->neg_w != j->w || self->neg_h != j->h) {
    GstVideoFormat vfmt = j->fmt == HAP_FMT_5 ? GST_VIDEO_FORMAT_RGBA : GST_VIDEO_FORMAT_RGBx;
    GstVideoCodecState *st = gst_video_decoder_set_output_state (dec, vfmt,
        (guint) j->w, (guint) j->h, self->input_state);
    st->info.interlace_mode = GST_VIDEO_INTERLACE_MODE_PROGRESSIVE;
    if (st->info.fps_n > 0) {
      guint limit = self->max_in_flight > 0 ? (guint) self->max_in_flight : 2 * (guint) self->n_active;
      GstClockTime t = gst_util_uint64_scale ((guint64) limit * GST_SECOND, st->info.fps_d, st->info.fps_n);
      gst_video_decoder_set_latency (dec, t, t);
    }
    gst_video_codec_state_unref (st);
    if (!gst_video_decoder_negotiate (dec)) {
      job_free (j);
      gst_video_decoder_release_frame (dec, f);
      return GST_FLOW_NOT_NEGOTIATED;
    }
    self->neg_fmt = j->fmt;
    self->neg_w = j->w;
    self->neg_h = j->h;
  }
  f->output_buffer = j->out_buf;
  j->out_buf = NULL;
  job_free (j);
  return gst_video_decoder_finish_frame (dec, f);
}

static GstFlowReturn
finish_all (CutepiHapDec * self)
{
  GstFlowReturn ret = GST_FLOW_OK;
  while (self->pending.length) {
    GstFlowReturn r = finish_oldest (self);
    if (r != GST_FLOW_OK && ret == GST_FLOW_OK)
      ret = r;
  }
  return ret;
}

static GstFlowReturn
h_handle_frame (GstVideoDecoder * dec, GstVideoCodecFrame * frame)
{
  CutepiHapDec *self = (CutepiHapDec *) dec;
  guint limit = self->max_in_flight > 0 ? (guint) self->max_in_flight : 2 * (guint) self->n_active;
  for (;;) {
    g_mutex_lock (&self->lock);
    Job *head = g_queue_peek_head (&self->pending);
    gboolean drain = (head && head->done) || self->pending.length >= limit;
    g_mutex_unlock (&self->lock);
    if (!drain)
      break;
    GstFlowReturn ret = finish_oldest (self);
    if (ret != GST_FLOW_OK) {
      gst_video_decoder_release_frame (dec, frame);
      return ret;
    }
  }
  Job *j = g_new0 (Job, 1);
  j->frame = frame;
  j->in = gst_buffer_ref (frame->input_buffer);
  j->fmt = self->in_fmt;
  j->w = self->in_w;
  j->h = self->in_h;
  g_mutex_lock (&self->lock);
  g_queue_push_tail (&self->pending, j);
  g_queue_push_tail (&self->todo, j);
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
  return GST_FLOW_OK;
}

static GstFlowReturn
h_finish (GstVideoDecoder * dec)
{
  return finish_all ((CutepiHapDec *) dec);
}

static gboolean
h_flush (GstVideoDecoder * dec)
{
  CutepiHapDec *self = (CutepiHapDec *) dec;
  wait_all (self);
  Job *j;
  while ((j = g_queue_pop_head (&self->pending))) {
    gst_video_decoder_release_frame (dec, j->frame);
    job_free (j);
  }
  return TRUE;
}

static void
h_set_property (GObject * o, guint id, const GValue * v, GParamSpec * ps)
{
  CutepiHapDec *self = (CutepiHapDec *) o;
  if (id == PROP_N_WORKERS) self->n_workers = g_value_get_int (v);
  else if (id == PROP_MAX_IN_FLIGHT) self->max_in_flight = g_value_get_int (v);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
h_get_property (GObject * o, guint id, GValue * v, GParamSpec * ps)
{
  CutepiHapDec *self = (CutepiHapDec *) o;
  if (id == PROP_N_WORKERS) g_value_set_int (v, self->n_workers);
  else if (id == PROP_MAX_IN_FLIGHT) g_value_set_int (v, self->max_in_flight);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
h_finalize (GObject * o)
{
  CutepiHapDec *self = (CutepiHapDec *) o;
  drop_pool (self);
  g_mutex_clear (&self->pool_lock);
  g_mutex_clear (&self->lock);
  g_cond_clear (&self->cond);
  G_OBJECT_CLASS (cutepi_hap_dec_parent_class)->finalize (o);
}

static void
cutepi_hap_dec_class_init (CutepiHapDecClass * k)
{
  GObjectClass *ok = G_OBJECT_CLASS (k);
  GstElementClass *ek = GST_ELEMENT_CLASS (k);
  GstVideoDecoderClass *dk = GST_VIDEO_DECODER_CLASS (k);
  ok->set_property = h_set_property;
  ok->get_property = h_get_property;
  ok->finalize = h_finalize;
  g_object_class_install_property (ok, PROP_N_WORKERS, g_param_spec_int ("n-workers", "Workers",
          "parallel decode workers (0: auto, one per CPU)", 0, MAX_WORKERS, 0,
          G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (ok, PROP_MAX_IN_FLIGHT, g_param_spec_int ("max-in-flight", "Max in flight",
          "maximum queued frames (0: 2 * workers)", 0, 128, 0,
          G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
  gst_element_class_add_static_pad_template (ek, &sink_tmpl);
  gst_element_class_add_static_pad_template (ek, &src_tmpl);
  gst_element_class_set_static_metadata (ek, "CuTePi HAP decoder", "Codec/Decoder/Video",
      "Frame-parallel SIMD HAP (Hap1), HAP Alpha (Hap5) and HAP Q (HapY) decoder", "CuTePi");
  dk->start = h_start;
  dk->stop = h_stop;
  dk->set_format = h_set_format;
  dk->handle_frame = h_handle_frame;
  dk->finish = h_finish;
  dk->drain = h_finish;
  dk->flush = h_flush;
}

static void
cutepi_hap_dec_init (CutepiHapDec * self)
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
cutepi_hapdec_register (GstPlugin * plugin, int rank)
{
  GST_DEBUG_CATEGORY_INIT (hapdec_debug, "cutepihapdec", 0, "CuTePi HAP decoder");
  hap_init_tables ();
  return gst_element_register (plugin, "cutepihapdec", rank, cutepi_hap_dec_get_type ());
}

#ifdef STANDALONE_PLUGIN
#ifndef PACKAGE
#define PACKAGE "cutepihapdec"
#endif
static gboolean
plugin_init (GstPlugin * p)
{
  return cutepi_hapdec_register (p, GST_RANK_PRIMARY + 1);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepihapdec,
    "Frame-parallel SIMD HAP / HAP Alpha / HAP Q decoder", plugin_init, "1.0", "LGPL",
    "raspberry-pi-video-codec-performance", "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif

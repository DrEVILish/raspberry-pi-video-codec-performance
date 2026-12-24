/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* CineForm 4:2:2 (progressive, 10-bit, intra: what cameras and editors write) straight to YUY2, row by row.
 *
 * The SDK and FFmpeg decode every wavelet band to memory, then read it all back for each filter step: ~100 MB of
 * traffic per 4K frame, more than a Pi 4 can move at speed. Here every band of every plane has its own bit reader and
 * is decoded one row at a time, just before the inverse wavelet needs that row, so all work rows stay in the cache and
 * only the finished picture goes to memory. The transform and the code tables follow FFmpeg's libavcodec/cfhd.c
 * (Copyright (c) 2015-2016 Kieran Kunhya, LGPL-2.1-or-later); the 10-bit rows are bit-identical to its output.
 *
 * Anything else (RGB, RGBA, Bayer, interlaced, two-frame groups, colour metadata) returns FALSE: the SDK does it. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

typedef struct { uint16_t run; uint8_t level, len; } cf_code;
static const cf_code cf_book0[] = {
  {1,0,1}, {1,1,2}, {1,2,4}, {1,3,5}, {1,6,7}, {1,15,11}, {1,26,14}, {1,27,14}, {1,23,13}, {1,36,16}, {1,40,17},
  {1,41,17}, {1,32,15}, {1,48,19}, {1,49,19}, {1,51,20}, {1,52,20}, {1,50,19}, {1,42,17}, {1,37,16}, {1,33,15},
  {1,24,13}, {1,13,10}, {1,10,9}, {1,8,8}, {1,5,6}, {80,0,8}, {1,16,11}, {1,19,12}, {1,20,12}, {1,14,10}, {120,0,9},
  {320,0,8}, {1,11,9}, {1,28,14}, {1,29,14}, {1,25,13}, {1,21,12}, {1,17,11}, {1,34,15}, {1,45,18}, {1,46,18},
  {1,47,18}, {1,57,23}, {1,58,23}, {1,59,23}, {1,62,24}, {1,63,24}, {1,56,22}, {1,60,23}, {1,61,24}, {1,64,25},
  {0,64,26}, {1,64,26}, {1,53,20}, {1,54,20}, {1,55,20}, {1,38,16}, {1,30,14}, {1,31,14}, {1,43,17}, {1,44,17},
  {1,39,16}, {1,35,15}, {1,22,12}, {1,18,11}, {32,0,6}, {12,0,5}, {1,4,5}, {160,0,6}, {1,7,7}, {1,9,8}, {100,0,9},
  {1,12,9},
};
static const cf_code cf_book1[] = {
  {1,0,1}, {1,1,2}, {1,4,6}, {1,14,10}, {1,23,12}, {1,41,15}, {1,54,17}, {1,69,19}, {1,77,20}, {1,85,21}, {1,108,24},
  {1,237,25}, {1,238,25}, {1,101,23}, {1,172,25}, {1,173,25}, {1,170,25}, {1,171,25}, {1,227,25}, {1,162,25},
  {1,156,25}, {1,157,25}, {1,243,25}, {1,134,25}, {1,135,25}, {1,136,25}, {1,128,25}, {1,129,25}, {1,247,25},
  {1,127,25}, {1,178,25}, {1,179,25}, {1,214,25}, {1,118,25}, {1,204,25}, {1,205,25}, {1,198,25}, {1,199,25},
  {1,245,25}, {1,246,25}, {1,242,25}, {1,244,25}, {1,230,25}, {1,119,25}, {1,193,25}, {1,194,25}, {1,186,25},
  {1,187,25}, {1,211,25}, {1,190,25}, {1,163,25}, {1,164,25}, {1,220,25}, {1,221,25}, {1,216,25}, {1,217,25},
  {1,212,25}, {1,213,25}, {1,206,25}, {1,208,25}, {1,209,25}, {1,210,25}, {1,122,25}, {1,248,25}, {1,235,25},
  {1,148,25}, {1,253,25}, {1,254,25}, {1,123,25}, {1,124,25}, {1,215,25}, {1,117,25}, {1,234,25}, {1,236,25},
  {1,142,25}, {1,143,25}, {1,153,25}, {1,154,25}, {1,176,25}, {1,177,25}, {1,174,25}, {1,175,25}, {1,184,25},
  {1,185,25}, {1,240,25}, {1,241,25}, {1,239,25}, {1,141,25}, {1,139,25}, {1,140,25}, {1,125,25}, {1,126,25},
  {1,130,25}, {1,131,25}, {1,228,25}, {1,229,25}, {1,232,25}, {1,233,25}, {1,132,25}, {1,133,25}, {1,137,25},
  {1,138,25}, {1,255,25}, {1,116,26}, {0,255,26}, {1,249,25}, {1,250,25}, {1,251,25}, {1,252,25}, {1,120,25},
  {1,121,25}, {1,222,25}, {1,224,25}, {1,218,25}, {1,219,25}, {1,200,25}, {1,201,25}, {1,191,25}, {1,192,25},
  {1,149,25}, {1,150,25}, {1,151,25}, {1,152,25}, {1,146,25}, {1,147,25}, {1,144,25}, {1,145,25}, {1,165,25},
  {1,166,25}, {1,167,25}, {1,168,25}, {1,158,25}, {1,159,25}, {1,223,25}, {1,169,25}, {1,207,25}, {1,197,25},
  {1,202,25}, {1,203,25}, {1,188,25}, {1,189,25}, {1,225,25}, {1,226,25}, {1,195,25}, {1,196,25}, {1,182,25},
  {1,183,25}, {1,231,25}, {1,155,25}, {1,160,25}, {1,161,25}, {1,48,16}, {1,36,14}, {1,30,13}, {1,19,11}, {1,11,9},
  {32,0,9}, {1,15,10}, {1,24,12}, {1,42,15}, {1,62,18}, {1,70,19}, {1,94,22}, {1,180,25}, {1,181,25}, {1,109,24},
  {1,102,23}, {1,86,21}, {1,78,20}, {1,55,17}, {1,49,16}, {1,37,14}, {1,31,13}, {1,25,12}, {1,43,15}, {1,63,18},
  {1,71,19}, {1,79,20}, {1,87,21}, {1,88,21}, {1,56,17}, {1,50,16}, {1,38,14}, {180,0,13}, {1,6,7}, {1,3,5},
  {1,12,9}, {1,20,11}, {100,0,11}, {60,0,10}, {20,0,8}, {12,0,7}, {1,9,8}, {1,16,10}, {1,32,13}, {1,44,15},
  {1,64,18}, {1,72,19}, {1,80,20}, {1,95,22}, {1,96,22}, {1,110,24}, {1,111,24}, {1,103,23}, {1,104,23}, {1,105,23},
  {1,57,17}, {1,65,18}, {1,73,19}, {1,81,20}, {1,89,21}, {1,97,22}, {1,98,22}, {1,58,17}, {1,39,14}, {1,26,12},
  {1,21,11}, {1,13,9}, {1,7,7}, {1,5,6}, {1,10,8}, {1,33,13}, {1,51,16}, {1,66,18}, {1,74,19}, {1,82,20}, {1,90,21},
  {1,91,21}, {1,59,17}, {1,45,15}, {1,52,16}, {1,67,18}, {1,75,19}, {1,83,20}, {1,112,24}, {1,113,24}, {1,106,23},
  {1,99,22}, {1,92,21}, {1,68,18}, {1,76,19}, {1,84,20}, {1,107,23}, {1,114,24}, {1,115,24}, {1,100,22}, {1,93,21},
  {1,46,15}, {1,27,12}, {1,34,13}, {320,0,13}, {1,28,12}, {1,17,10}, {1,22,11}, {1,40,14}, {1,53,16}, {1,60,17},
  {1,61,17}, {1,47,15}, {1,35,13}, {1,29,12}, {1,18,10}, {1,8,7}, {1,2,3},
};

#define CF_BITS 10
#define CF_SLACK 16             /* a lookup writes at most CF_BITS values past a row's end */
#define CF_MAXW 8192

/* What the next CF_BITS bits hold, packed so that one load gets it all (the A72 has one load port, and 4 KB leaves
 * room in its first-level cache): bits used (4 bits), positions of up to two values (4 + 4), how far the position moves
 * on (8), the two values (6 + 6, signed: codes this short hold |v| <= 18). 0: the code is longer than CF_BITS. */
typedef struct {
  uint32_t fast[1 << CF_BITS];
  uint32_t start[600];          /* every code's first bits, left-aligned, ascending */
  int16_t level[600];
  uint16_t run[600];
  uint8_t len[600];
  int n;
} cf_table;
static cf_table cf_tables[2];

static int
cf_find (const cf_table * t, uint32_t bits)
{
  int lo = 0, hi = t->n - 1;
  while (lo < hi) {
    int m = (lo + hi + 1) / 2;
    if (t->start[m] <= bits) lo = m; else hi = m - 1;
  }
  return lo;
}

static void
cf_init_table (cf_table * t, const cf_code * c, int n, int book)
{
  uint64_t at = 0;
  for (int i = 0; i < n; i++) {
    int l = c[i].level;
    if (book) l += (int) (768LL * l * l * l / (256 * 256 * 256));
    else if (l >= 54) l = (((l - 54) * 4 + 54) - 40) * 4 + 40;
    else if (l >= 40) l = (l - 40) * 4 + 40;
    int sign = c[i].level && c[i].run;          /* a sign bit follows the code */
    for (int s = 0; s <= sign; s++) {
      t->start[t->n] = (uint32_t) at;
      t->level[t->n] = (int16_t) (s ? -l : l);
      t->run[t->n] = c[i].run;
      t->len[t->n] = (uint8_t) (c[i].len + sign);
      at += 1ull << (32 - t->len[t->n]);
      t->n++;
    }
  }
  for (uint32_t i = 0; i < 1u << CF_BITS; i++) {
    int nv = 0, bits = 0, adv = 0, p[2] = { 0 }, v[2] = { 0 };
    while (adv <= CF_BITS) {                    /* a long run ends the entry: positions stay small */
      int k = cf_find (t, (i << (32 - CF_BITS)) << bits);
      if (bits + t->len[k] > CF_BITS || !t->run[k] || adv + t->run[k] > 255 || (t->level[k] && nv == 2)) break;
      if (t->level[k]) { v[nv] = t->level[k]; p[nv++] = adv; }
      adv += t->run[k];
      bits += t->len[k];
    }
    if (nv == 1) { v[1] = v[0]; p[1] = p[0]; }
    t->fast[i] = (uint32_t) (bits | p[0] << 4 | p[1] << 8 | adv << 12 | (v[0] & 63) << 20) | (uint32_t) (v[1] & 63) << 26;
  }
}

static void cf_init_noise (void);

static void
cf_init (void)
{
  cf_init_table (&cf_tables[0], cf_book0, sizeof cf_book0 / sizeof *cf_book0, 0);
  cf_init_table (&cf_tables[1], cf_book1, sizeof cf_book1 / sizeof *cf_book1, 1);
  cf_init_noise ();
}

/* ---- one band, decoded a row at a time ---- */

typedef struct {
  const uint8_t *p, *end, *last;        /* its data; the last place in the sample to read 8 bytes from */
  uint64_t buf;
  int nbits;
  const cf_table *t;
  int w, h, stride, q, diff, over, ended;
  int peak_level;
  const uint8_t *peak, *peak_end;
  int16_t carry[CF_SLACK];      /* values the last lookup wrote past the previous row's end */
} cf_band;

/* The next row into out (stride + CF_SLACK values). With scale the caller multiplies the row by *scale. 0: damaged. */
static int
cf_band_row (cf_band * b, int16_t * restrict out, int16_t * scale)
{
  const int stride = b->stride;
  const cf_table *t = b->t;
  uint64_t buf = b->buf;
  int nbits = b->nbits, pos = b->over;
  const uint8_t *p = b->p;
  memset (out, 0, sizeof (int16_t) * (size_t) (stride + CF_SLACK));
  memcpy (out, b->carry, sizeof b->carry);
  while (pos < stride && !b->ended) {
    uint64_t next = 0;
    if (__builtin_expect (p > b->last, 0)) {    /* the sample's last bytes: read no further */
      if (p > b->end + 8) return 0;
      if (p < b->last + 8) memcpy (&next, p, (size_t) (b->last + 8 - p));
    } else
      memcpy (&next, p, 8);
    buf |= __builtin_bswap64 (next) >> nbits;
    p += (63 - nbits) >> 3;
    nbits |= 56;
    /* 56 bits hold four lookups, or a lookup and one long code */
    for (int n = 0; n < 4 && pos < stride; n++) {
      const uint32_t e = t->fast[buf >> (64 - CF_BITS)];
      if (__builtin_expect (!e, 0)) {
        if (n > 1) break;
        int k = cf_find (t, (uint32_t) (buf >> 32));
        if (!t->run[k]) { b->ended = 1; break; }
        out[pos] = t->level[k];
        pos += t->run[k];
        buf <<= t->len[k];
        nbits -= t->len[k];
        break;
      }
      out[pos + (e >> 4 & 15)] = (int16_t) ((int32_t) (e << 6) >> 26);
      out[pos + (e >> 8 & 15)] = (int16_t) ((int32_t) e >> 26);
      pos += e >> 12 & 255;
      buf <<= e & 15;
      nbits -= e & 15;
    }
  }
  b->buf = buf;
  b->nbits = nbits;
  b->p = p;
  /* values past the row's end belong to the next one */
  b->over = pos > stride ? pos - stride : 0;
  memcpy (b->carry, out + stride, sizeof b->carry);
  const int16_t q = (int16_t) b->q;
  if (scale) *scale = b->peak || b->diff ? 1 : q;
  if (q != 1 && (!scale || b->peak || b->diff))
    for (int i = 0; i < stride; i++) out[i] = (int16_t) (out[i] * q);
  if (b->peak)                  /* values above the peak level are stored in full in a table */
    for (int i = 0; i < stride; i++)
      if (abs (out[i]) > b->peak_level) {
        if (b->peak + 2 > b->peak_end) return 0;
        out[i] = (int16_t) (b->peak[0] | b->peak[1] << 8);
        b->peak += 2;
      }
  if (b->diff)
    for (int i = 1; i < b->w; i++) out[i] = (int16_t) (out[i] + out[i - 1]);
  return p <= b->end + 8;
}

/* ---- inverse wavelet (2/6 filter), one pair of rows at a time ---- */

/* Rows 2i and 2i+1 from low rows a, b, c around i (edge: -1 first, 0 inside, 1 last) and high row h * q. */
static void
cf_vert (int16_t * restrict o0, int16_t * restrict o1, const int16_t * restrict a, const int16_t * restrict b,
    const int16_t * restrict c, const int16_t * restrict h, int16_t q, int w, int edge)
{
  if (!edge) {
    int i = 0;
#ifdef __aarch64__
    /* the row buffers are padded: whole vectors only */
    for (; i < w; i += 8) {
      int16x8_t d = vsubq_s16 (vld1q_s16 (a + i), vld1q_s16 (c + i)), l = vld1q_s16 (b + i);
      int16x8_t k = vmulq_n_s16 (vld1q_s16 (h + i), q);
      vst1q_s16 (o0 + i, vhaddq_s16 (vrsraq_n_s16 (l, d, 3), k));
      vst1q_s16 (o1 + i, vhsubq_s16 (vrsraq_n_s16 (l, vnegq_s16 (d), 3), k));
    }
#endif
    for (; i < w; i++) {
      int16_t d = (int16_t) (a[i] - c[i]), e = (int16_t) (c[i] - a[i]);
      int16_t x = (int16_t) ((int16_t) ((int16_t) (d + 4) >> 3) + b[i]);
      int16_t y = (int16_t) ((int16_t) ((int16_t) (e + 4) >> 3) + b[i]);
      int16_t k = (int16_t) (h[i] * q);
      o0[i] = (int16_t) ((x + k) >> 1);
      o1[i] = (int16_t) ((y - k) >> 1);
    }
  } else if (edge < 0)            /* a, b, c are rows 0, 1, 2 */
    for (int i = 0; i < w; i++) {
      o0[i] = (int16_t) (((int16_t) ((11 * a[i] - 4 * b[i] + c[i] + 4) >> 3) + (int16_t) (h[i] * q)) >> 1);
      o1[i] = (int16_t) (((int16_t) ((5 * a[i] + 4 * b[i] - c[i] + 4) >> 3) - (int16_t) (h[i] * q)) >> 1);
    }
  else                          /* a, b, c are the last three rows */
    for (int i = 0; i < w; i++) {
      o0[i] = (int16_t) (((int16_t) ((5 * c[i] + 4 * b[i] - a[i] + 4) >> 3) + (int16_t) (h[i] * q)) >> 1);
      o1[i] = (int16_t) (((int16_t) ((11 * c[i] - 4 * b[i] + a[i] + 4) >> 3) - (int16_t) (h[i] * q)) >> 1);
    }
}

/* 2w values from w low and w high ones, but for low positions [8, done), if done. */
static void
cf_horiz (int16_t * restrict o, const int16_t * restrict l, const int16_t * restrict h, int w, int shift, int done)
{
  int i = 1;
  for (; i < w - 1; i++) {
    if (i == 8 && done) i = done;
    int16_t d = (int16_t) (l[i - 1] - l[i + 1]), e = (int16_t) (l[i + 1] - l[i - 1]);
    int16_t x = (int16_t) ((int16_t) ((int16_t) (d + 4) >> 3) + l[i]);
    int16_t y = (int16_t) ((int16_t) ((int16_t) (e + 4) >> 3) + l[i]);
    o[2 * i] = (int16_t) (((x + h[i]) >> 1) * (1 << shift));
    o[2 * i + 1] = (int16_t) (((y - h[i]) >> 1) * (1 << shift));
  }
  int n = w - 1;
  o[0] = (int16_t) ((((int16_t) ((11 * l[0] - 4 * l[1] + l[2] + 4) >> 3) + h[0]) >> 1) * (1 << shift));
  o[1] = (int16_t) ((((int16_t) ((5 * l[0] + 4 * l[1] - l[2] + 4) >> 3) - h[0]) >> 1) * (1 << shift));
  o[2 * n] = (int16_t) ((((int16_t) ((5 * l[n] + 4 * l[n - 1] - l[n - 2] + 4) >> 3) + h[n]) >> 1) * (1 << shift));
  o[2 * n + 1] = (int16_t) ((((int16_t) ((11 * l[n] - 4 * l[n - 1] + l[n - 2] + 4) >> 3) - h[n]) >> 1) * (1 << shift));
}

/* Where a pair of rows comes from: three low rows, three horizontal-high ones, the two vertical-high ones (times q). */
typedef struct {
  const int16_t *l[3], *hl[3], *lh, *hh;
  int16_t q, qq;
  int edge;
} cf_src;

typedef struct {
  cf_src src;
  cf_band band[3];              /* horizontal high, vertical high, both high */
  int w, h, row, got_low, got_hl;
  int16_t *low[4], *hl[4], *high[2], *tl[2], *th[2];       /* rings of the last four rows; work rows */
} cf_level;

typedef struct {
  const uint8_t *ll;            /* the lowest band, plain big-endian values */
  cf_level lv[3];
} cf_plane;

typedef struct {
  cf_plane pl[3];
  int width, height, cw, ch;    /* the picture; the coded size */
  uint8_t *line;                /* two YUY2 rows */
  int16_t *mem;
  size_t mem_size;
} cf_dec;

#ifdef __aarch64__
/* A plane's wavelet, both directions at once, 8 columns at a time and two rows at a time: the halves in between stay in
 * registers. */
typedef struct { int16x8_t prev[2], cur[2], high[2]; } cf_col;

static inline __attribute__ ((always_inline)) void
cf_col_next (cf_col * k, const cf_src * s, int i)
{
  int16x8_t c = vld1q_s16 (s->l[2] + i), d = vsubq_s16 (vld1q_s16 (s->l[0] + i), c), m = vld1q_s16 (s->l[1] + i);
  int16x8_t h = vmulq_n_s16 (vld1q_s16 (s->lh + i), s->q);
  k->prev[0] = k->cur[0];
  k->prev[1] = k->cur[1];
  k->cur[0] = vhaddq_s16 (vrsraq_n_s16 (m, d, 3), h);
  k->cur[1] = vhsubq_s16 (vrsraq_n_s16 (m, vnegq_s16 (d), 3), h);
}

static inline __attribute__ ((always_inline)) void
cf_col_high (cf_col * k, const cf_src * s, int i)
{
  int16x8_t c = vld1q_s16 (s->hl[2] + i), d = vsubq_s16 (vld1q_s16 (s->hl[0] + i), c), m = vld1q_s16 (s->hl[1] + i);
  int16x8_t h = vmulq_n_s16 (vld1q_s16 (s->hh + i), s->qq);
  k->high[0] = vhaddq_s16 (vrsraq_n_s16 (m, d, 3), h);
  k->high[1] = vhsubq_s16 (vrsraq_n_s16 (m, vnegq_s16 (d), 3), h);
}

/* Columns i.. i+7 of both rows: r[row].val[0] the even values, val[1] the odd ones. left holds the halves before. */
static inline __attribute__ ((always_inline)) void
cf_col_out (cf_col * k, const cf_src * s, int i, int16x8x2_t r[2], int16x8_t left[2])
{
  cf_col_high (k, s, i);
  cf_col_next (k, s, i + 8);
  for (int j = 0; j < 2; j++) {
    int16x8_t d = vsubq_s16 (vextq_s16 (left[j], k->prev[j], 7), vextq_s16 (k->prev[j], k->cur[j], 1));
    r[j].val[0] = vhaddq_s16 (vrsraq_n_s16 (k->prev[j], d, 3), k->high[j]);
    r[j].val[1] = vhsubq_s16 (vrsraq_n_s16 (k->prev[j], vnegq_s16 (d), 3), k->high[j]);
    left[j] = k->prev[j];
  }
}
#endif

static int cf_rows (cf_plane * p, int k);

static void
cf_vert2 (cf_level * l, int from, int to)
{
  const cf_src *s = &l->src;
  cf_vert (l->tl[0] + from, l->tl[1] + from, s->l[0] + from, s->l[1] + from, s->l[2] + from, s->lh + from, s->q, to - from,
      s->edge);
  cf_vert (l->th[0] + from, l->th[1] + from, s->hl[0] + from, s->hl[1] + from, s->hl[2] + from, s->hh + from, s->qq,
      to - from, s->edge);
}

/* Two more rows of level k into o0 and o1. */
static int
cf_step (cf_plane * p, int k, int16_t * o0, int16_t * o1)
{
  cf_level *l = &p->lv[k];
  const int shift = k == 1 ? 2 : 0;
  int to = 0;
  if (!cf_rows (p, k)) return 0;
#ifdef __aarch64__
  if (!l->src.edge && l->w >= 32) {
    const int16x8_t up = vdupq_n_s16 ((int16_t) shift);
    cf_col c;
    int16x8_t left[2];
    cf_col_next (&c, &l->src, 0);
    left[0] = c.cur[0];
    left[1] = c.cur[1];
    cf_col_next (&c, &l->src, 8);
    for (to = 8; to + 16 <= l->w; to += 8) {
      int16x8x2_t r[2];
      cf_col_out (&c, &l->src, to, r, left);
      for (int j = 0; j < 2; j++) {
        r[j].val[0] = vshlq_s16 (r[j].val[0], up);
        r[j].val[1] = vshlq_s16 (r[j].val[1], up);
        vst2q_s16 ((j ? o1 : o0) + 2 * to, r[j]);
      }
    }
  }
#endif
  cf_vert2 (l, 0, to ? 16 : l->w);
  if (to) cf_vert2 (l, to - 8, l->w);
  cf_horiz (o0, l->tl[0], l->th[0], l->w, shift, to);
  cf_horiz (o1, l->tl[1], l->th[1], l->w, shift, to);
  return 1;
}

/* Decodes the rows the next pair needs and points l->src at them. */
static int
cf_rows (cf_plane * p, int k)
{
  cf_level *l = &p->lv[k];
  const int i = l->row++, n = l->h, need = i + 2 > n ? n : i + 2 < 3 ? 3 : i + 2;
  while (l->got_low < need) {
    if (!k) {
      int16_t *o = l->low[l->got_low++ & 3];
      for (int x = 0; x < l->w; x++) o[x] = (int16_t) (p->ll[2 * x] << 8 | p->ll[2 * x + 1]);
      p->ll += 2 * l->w;
    } else {
      if (!cf_step (p, k - 1, l->low[l->got_low & 3], l->low[(l->got_low + 1) & 3])) return 0;
      l->got_low += 2;
    }
  }
  while (l->got_hl < need)
    if (!cf_band_row (&l->band[0], l->hl[l->got_hl++ & 3], NULL)) return 0;
  const int edge = i == 0 ? -1 : i == n - 1 ? 1 : 0, m = edge < 0 ? 1 : edge ? n - 2 : i;
  cf_src *s = &l->src;
  if (!cf_band_row (&l->band[1], l->high[0], &s->q) || !cf_band_row (&l->band[2], l->high[1], &s->qq)) return 0;
  for (int j = 0; j < 3; j++) {
    s->l[j] = l->low[(m - 1 + j) & 3];
    s->hl[j] = l->hl[(m - 1 + j) & 3];
  }
  s->lh = l->high[0];
  s->hh = l->high[1];
  s->edge = edge;
  return 1;
}

/* ---- the sample's headers ---- */

/* The end of the band data at p: the size the SDK wrote, else the next band trailer that a segment marker follows. */
static const uint8_t *
cf_band_end (const uint8_t * p, const uint8_t * end)
{
  for (; p + 8 <= end; p += 4)
    if (!p[0] && p[1] == 56 && !p[4] && p[5] == 4 && ((p[6] == 0x0e && p[7] == 0x0e) || (p[6] == 0x0c && p[7] == 0x0c)))
      return p;
  return NULL;
}

/* Reads the headers of a sample and points every band at its data. 0: not a sample this decoder does. */
static int
cf_parse (cf_dec * d, const uint8_t * s, size_t size)
{
  const uint8_t *p = s, *end = s + size, *size_end = NULL, *peak_base = NULL;
  int ch = 0, sub = 0, q = 1, flags = 0, format = 1, seen = 0, dh = 0, lw = 0, lh = 0, bw = 0, bh = 0, precision = 10;
  int progressive = 0, prescale = -1, method = 3, peak_level = 0;
  uint32_t peak_off = 0;
  const uint8_t *ll_ok[3] = { 0 };
  d->cw = d->ch = 0;
  while (p + 4 <= end) {
    const int tag = (int16_t) (p[0] << 8 | p[1]), v = p[2] << 8 | p[3], a = abs (tag);
    p += 4;
    if (a >= 0x4000 && a <= 0x40ff) {
      /* colour metadata the SDK would apply (its "process path" tag): not ours */
      if ((size_t) (end - p) < (size_t) v * 4) return 0;
      if (a == 0x4001) peak_level = 0;
      else for (int i = 0; i + 4 <= v * 4; i += 4) if (!memcmp (p + i, "PRCS", 4)) return 0;
      p += v * 4;
      continue;
    }
    if (a >= 0x2000 && a < 0x2100) {
      size_t n = ((size_t) (a & 0xff) << 16 | (size_t) v) * 4;
      size_end = n >= 8 && n <= (size_t) (end - p) ? p + n : NULL;
      continue;
    }
    switch (tag) {
      case 1: if (v != 9 && v != 3) return 0; break;            /* one intra picture, or the next plane */
      case 2: if ((size_t) (end - p) < (size_t) v * 4) return 0; p += v * 4; break;
      case 10: if (v) return 0; break;                          /* spatial transform only */
      case 12: if (v != 3) return 0; break;
      case 14: if (v != 10) return 0; break;
      case 20: d->cw = v; break;
      case 21: d->ch = v; break;
      case -85: case 85: dh = v; break;
      case 27: lw = v; break;
      case 28: lh = v; break;
      case 48: bw = bh = 0; break;
      case 49: bw = v; break;
      case 50: bh = v; break;
      case 41: bw = v; break;
      case 42: bh = v; break;
      case 51: sub = v; break;
      case 52: method = v; break;
      case 53: q = v; break;
      case 62: case -62: ch = v; sub = 0; break;
      case 68: progressive = v & 1; break;
      case 70: precision = v; break;
      case 72: flags = v; break;
      case 83: case -83: prescale = v; break;
      case 84: case -84: format = v; break;
      case -76: peak_off = (peak_off & 0xffff) | (uint32_t) v << 16; peak_base = p; peak_level = 0; break;
      case -75: peak_off = (peak_off & 0xffff0000u) | (uint32_t) v; peak_base = p; peak_level = 0; break;
      case -74: peak_level = v; break;
      case 4:
        if (v != 0x0f0f) break;
        if (ch > 2 || lw < 3 || lh < 3 || lw > CF_MAXW / 8 || (size_t) (end - p) < (size_t) lw * lh * 2) return 0;
        ll_ok[ch] = p;
        d->pl[ch].lv[0].w = lw;
        d->pl[ch].lv[0].h = lh;
        p += ((size_t) lw * lh * 2 + 3) & ~(size_t) 3;
        break;
      case 55: {
        if (ch > 2 || sub < 1 || sub > 9 || bw < 3 || bh < 3 || bw > CF_MAXW / 2 || method != 3) return 0;
        const int k = (sub - 1) / 3, j = (sub - 1) % 3;
        const uint8_t *e = size_end && size_end > p && size_end[-4] == 0 && size_end[-3] == 56 ? size_end - 4
            : cf_band_end (p, end);
        if (!e) return 0;
        cf_level *l = &d->pl[ch].lv[k];
        if (k || j) { if (j && (l->w != bw || l->h != bh)) return 0; }
        else if (l->w != bw || l->h != bh) return 0;
        l->w = bw;
        l->h = bh;
        cf_band *b = &l->band[j];
        memset (b, 0, sizeof *b);
        b->p = p;
        b->end = e;
        b->last = end - 8;
        b->t = &cf_tables[(flags & 15) != 0];
        if ((flags & 15) > 1) return 0;
        b->diff = flags >> 4 & 1;
        b->w = bw;
        b->h = bh;
        b->stride = (bw + 7) & ~7;
        b->q = q;
        if (peak_level && peak_off) {
          if (peak_off < 4 || peak_off - 4 > (size_t) (end - peak_base)) return 0;
          b->peak_level = peak_level;
          b->peak = peak_base + peak_off - 4;
          b->peak_end = end;
        }
        seen |= 1 << (ch * 9 + sub - 1);
        p = e;
        flags = 0;
        peak_level = 0;
        break;
      }
      case 82: return 0;
      default: break;
    }
  }
  /* a damaged sample can send a band twice, in two sizes: the rows are allocated for the last one */
  for (int i = 0; i < 27; i++) {
    const cf_level *l = &d->pl[i / 9].lv[i / 3 % 3];
    if (l->band[i % 3].w != l->w || l->band[i % 3].h != l->h) return 0;
  }
  if (seen != 0x7ffffff || !ll_ok[0] || !ll_ok[1] || !ll_ok[2] || format != 1 || !progressive || precision != 10 ||
      (prescale != 0x2000 && prescale != -1))
    return 0;
  for (int c = 0; c < 3; c++) {
    cf_level *l = d->pl[c].lv;
    d->pl[c].ll = ll_ok[c];
    for (int k = 1; k < 3; k++)
      if (l[k].w > 2 * l[k - 1].w || l[k].h > 2 * l[k - 1].h || l[k].h < 2 * l[k - 1].h - 1) return 0;
  }
  if (!d->cw) d->cw = d->pl[0].lv[2].w * 2;
  if (!d->ch) d->ch = d->pl[0].lv[2].h * 2;
  d->width = d->cw;
  d->height = dh && dh <= d->ch ? dh : d->ch;
  if (d->pl[0].lv[2].w * 2 < d->width || d->pl[0].lv[2].h * 2 < d->height) return 0;
  for (int c = 1; c < 3; c++)
    if (d->pl[c].lv[2].w * 4 < d->width || d->pl[c].lv[2].h * 2 < d->height) return 0;
  return 1;
}

/* Gives every level its work rows. */
static int
cf_alloc (cf_dec * d)
{
  size_t n = 0;
  int16_t *m = NULL;
  for (int pass = 0; pass < 2; pass++) {
    for (int c = 0; c < 3; c++)
      for (int k = 0; k < 3; k++) {
        cf_level *l = &d->pl[c].lv[k];
        /* a level's low rows come from the level below, which may be a little wider */
        int w = l->w + CF_SLACK;
        if (k && 2 * d->pl[c].lv[k - 1].w > w) w = 2 * d->pl[c].lv[k - 1].w;
        w = (w + 31) & ~15;
        int16_t **r[] = { &l->low[0], &l->low[1], &l->low[2], &l->low[3], &l->hl[0], &l->hl[1], &l->hl[2], &l->hl[3],
          &l->high[0], &l->high[1], &l->tl[0], &l->tl[1], &l->th[0], &l->th[1] };
        for (size_t i = 0; i < sizeof r / sizeof *r; i++) { if (pass) *r[i] = m; m = pass ? m + w : m; n += pass ? 0 : (size_t) w; }
        l->row = l->got_low = l->got_hl = 0;
      }
    if (!pass) {
      n = (n * 2 + CF_MAXW * 4 + 63) & ~(size_t) 63;
      if (d->mem_size < n) {
        free (d->mem);
        d->mem = aligned_alloc (64, n);
        d->mem_size = d->mem ? n : 0;
        if (!d->mem) return 0;
      }
      d->line = (uint8_t *) d->mem;
      m = d->mem + CF_MAXW * 2;
    }
  }
  return 1;
}

/* ---- the picture ---- */

/* 10 to 8 bits with the SDK's kind of dither (uniform 0..3 before the shift), from a fixed noise row read at another
 * offset for every row: the same on every run. */
static uint8_t cf_noise[CF_MAXW + 256];

static void
cf_init_noise (void)
{
  uint32_t r = 0x2545f491;
  for (size_t i = 0; i < sizeof cf_noise; i++) {
    r ^= r << 13; r ^= r >> 17; r ^= r << 5;
    cf_noise[i] = r >> 24 & 3;
  }
}

static inline uint8_t
cf_to8 (int v, int noise)
{
  v = v < 0 ? 0 : v > 1023 ? 1023 : v;
  v = (v + noise) >> 2;
  return (uint8_t) (v > 255 ? 255 : v);
}

#ifdef __aarch64__
/* The same, dithered to 8 bits. */
static inline __attribute__ ((always_inline)) void
cf_col_out8 (cf_col * k, const cf_src * s, int i, uint8x8x2_t r[2], uint8x16_t n0, uint8x16_t n1, int16x8_t left[2])
{
  int16x8x2_t v[2];
  cf_col_out (k, s, i, v, left);
  for (int j = 0; j < 2; j++) {
    uint8x16_t n = j ? n1 : n0;
    r[j].val[0] = vqshrun_n_s16 (vreinterpretq_s16_u16 (vaddw_u8 (vreinterpretq_u16_s16 (v[j].val[0]), vget_low_u8 (n))), 2);
    r[j].val[1] = vqshrun_n_s16 (vreinterpretq_s16_u16 (vaddw_high_u8 (vreinterpretq_u16_s16 (v[j].val[1]), n)), 2);
  }
}

/* Pixel pairs [16, end) of two YUY2 rows; returns end (a multiple of 16; 16: none). */
static int
cf_rows_neon (uint8_t * o0, uint8_t * o1, const cf_src * y, const cf_src * u, const cf_src * v, int cw, const uint8_t * n0,
    const uint8_t * n1)
{
  cf_col ky, ku, kv;
  int16x8_t ly[2], lu[2], lv[2];
  int i = 16;
  if (cw < 64) return i;
  cf_col_next (&ky, y, 8); ly[0] = ky.cur[0]; ly[1] = ky.cur[1]; cf_col_next (&ky, y, 16);
  cf_col_next (&ku, u, 0); lu[0] = ku.cur[0]; lu[1] = ku.cur[1]; cf_col_next (&ku, u, 8);
  cf_col_next (&kv, v, 0); lv[0] = kv.cur[0]; lv[1] = kv.cur[1]; cf_col_next (&kv, v, 8);
  for (; i + 32 <= cw; i += 16) {
    uint8x8x2_t a[2], b[2], c[2], d[2];
    const uint8x16_t p0 = vld1q_u8 (n0 + i), p1 = vld1q_u8 (n1 + i);
    /* one noise vector serves the four planes' parts in four rotations */
    cf_col_out8 (&ky, y, i, a, p0, p1, ly);
    cf_col_out8 (&ky, y, i + 8, b, vextq_u8 (p0, p0, 5), vextq_u8 (p1, p1, 5), ly);
    cf_col_out8 (&ku, u, i / 2, c, vextq_u8 (p0, p0, 9), vextq_u8 (p1, p1, 9), lu);
    cf_col_out8 (&kv, v, i / 2, d, vextq_u8 (p0, p0, 13), vextq_u8 (p1, p1, 13), lv);
    for (int j = 0; j < 2; j++) {
      uint8x16x4_t q;
      q.val[0] = vcombine_u8 (a[j].val[0], b[j].val[0]);
      q.val[1] = vcombine_u8 (vzip1_u8 (c[j].val[0], c[j].val[1]), vzip2_u8 (c[j].val[0], c[j].val[1]));
      q.val[2] = vcombine_u8 (a[j].val[1], b[j].val[1]);
      q.val[3] = vcombine_u8 (vzip1_u8 (d[j].val[0], d[j].val[1]), vzip2_u8 (d[j].val[0], d[j].val[1]));
      vst4q_u8 ((j ? o1 : o0) + 4 * i, q);
    }
  }
  return i;
}
#endif

/* One YUY2 row (w pixels) from the low and high halves of the three planes' rows, but for pixel pairs [from, to). */
static void
cf_row (uint8_t * restrict out, cf_level * const pl[3], int r, int w, const uint8_t * n, int from, int to)
{
  const int cw = (w + 1) / 2;   /* pixel pairs = luma halves' length */
  for (int k = 0; k < 3; k++) {
    const int16_t *l = pl[k]->tl[r], *h = pl[k]->th[r];
    const int m = k ? (cw + 1) / 2 : cw, f = k ? from / 2 : from, t = k ? to / 2 : to;
    for (int i = 0; i < m; i++) {
      if (i == f && t > f) i = t;
      const int last = pl[k]->w - 1;
      int e = i == 0 ? (11 * l[0] - 4 * l[1] + l[2] + 4) >> 3 : i == last ? (5 * l[i] + 4 * l[i - 1] - l[i - 2] + 4) >> 3
          : ((l[i - 1] - l[i + 1] + 4) >> 3) + l[i];
      int o = i == 0 ? (5 * l[0] + 4 * l[1] - l[2] + 4) >> 3 : i == last ? (11 * l[i] - 4 * l[i - 1] + l[i - 2] + 4) >> 3
          : ((l[i + 1] - l[i - 1] + 4) >> 3) + l[i];
      e = ((int16_t) e + h[i]) >> 1;
      o = ((int16_t) o - h[i]) >> 1;
      if (!k) {
        out[4 * i] = cf_to8 (e, n[i]);
        out[4 * i + 2] = cf_to8 (o, n[i + 8]);
      } else {
        out[8 * i + 2 * k - 1] = cf_to8 (e, n[2 * i + 32]);
        if (2 * i + 1 < cw) out[8 * i + 2 * k + 3] = cf_to8 (o, n[2 * i + 33]);
      }
    }
  }
}

/* One sample to a width x height YUY2 picture. 0: not a sample for this decoder, or a damaged one. */
static int
cf_decode (cf_dec * d, const uint8_t * s, size_t size, int width, int height, uint8_t * out, ptrdiff_t stride)
{
  if (!cf_parse (d, s, size) || d->width != width || d->height != height || !cf_alloc (d)) return 0;
  cf_level *const pl[3] = { &d->pl[0].lv[2], &d->pl[2].lv[2], &d->pl[1].lv[2] };        /* Y, U, V */
  const int cw = (width + 1) / 2;
  for (int r = 0; r < height; r += 2) {
    for (int c = 0; c < 3; c++)
      if (!cf_rows (&d->pl[c], 2)) return 0;
    /* built in the cache, then copied whole: writing two rows at once straight to memory is a quarter slower */
    uint8_t *o = d->line;
    const ptrdiff_t os = CF_MAXW * 2;
    const uint8_t *n[2] = { cf_noise + ((unsigned) r * 2654435761u >> 24), cf_noise + ((unsigned) (r + 1) * 2654435761u >> 24) };
    int from = 0, to = 0;
#ifdef __aarch64__
    if (r + 1 < height && !pl[0]->src.edge) {
      to = cf_rows_neon (o, o + os, &pl[0]->src, &pl[1]->src, &pl[2]->src, cw, n[0], n[1]);
      from = to > 16 ? 16 : (to = 0);
    }
#endif
    for (int k = 0; k < 3; k++) {
      /* the columns left, and one more on each side for the horizontal filter */
      const int t = k ? to / 2 : to;
      if (to) cf_vert2 (pl[k], 0, 24);
      cf_vert2 (pl[k], t ? t - 8 : 0, pl[k]->w);
    }
    for (int i = 0; i < 2 && r + i < height; i++) {
#ifdef CF_TEST_ROW
      CF_TEST_ROW (d, i, width, r + i);
#endif
      cf_row (o + os * i, pl, i, width, n[i], from, to);
      memcpy (out + stride * (r + i), o + os * i, (size_t) cw * 4);
    }
  }
  return 1;
}

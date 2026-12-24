/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* stream_inflate.h: a zlib-stream decompressor (RFC 1950/1951) that hands out its data in small pieces.
 *
 * libdeflate is fast but needs the whole output in memory (25 MB for a 2160p picture), which a CPU without L3 cache
 * pays for on the memory bus; zlib works in pieces but is slow. This one works in a buffer that fits the L2 cache.
 * It refuses anything damaged or unusual (returns 0), so callers must have another decoder to fall back to. */
#pragma once

#include <stdint.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#define SI_WINDOW 32768u
#define SI_CHUNK 65536u         /* output between two calls of the consumer */
#define SI_SLOP 320u            /* longest match + a 16-byte overrun */
#define SI_INPUT 16384u         /* compressed bytes held at a time */
#define SI_MARGIN 64            /* refill when fewer are left: more than any step below reads */
#define SI_LIT_BITS 11
#define SI_DIST_BITS 8
#define SI_LIT_SIZE (2048 + 144 * 16)   /* first level, and at most 288 / 2 second-level tables */
#define SI_DIST_SIZE (256 + 16 * 128)

/* Table entry: bits 0-7 code length to consume, 8-15 extra bits (or second-level index bits), 16-30 value. */
#define SI_LITERAL 0x80000000u
#define SI_KIND(e) ((e) >> 8 & 0xE0)
#define SI_SUB 0x20
#define SI_END 0x40
#define SI_BAD 0x80

/* The consumer gets data[0..n) that was not seen before, and returns how much of it it used (it sees the rest again,
 * with more behind it), or (size_t) -1 to stop. */
typedef size_t (*si_consumer) (void *user, const uint8_t * data, size_t n);

typedef struct {
  size_t off, len;
} SiSlice;

typedef struct {
  uint32_t lit[SI_LIT_SIZE], dist[SI_DIST_SIZE];
  uint8_t in[8 + SI_MARGIN + SI_INPUT + 32];
  uint8_t *out;                 /* SI_WINDOW + hold + SI_CHUNK + SI_SLOP */
  size_t cap;
} StreamInflate;

static inline uint32_t
si_reverse (uint32_t c, int n)
{
  uint32_t r = 0;
  while (n--) {
    r = r << 1 | (c & 1);
    c >>= 1;
  }
  return r;
}

/* Decoding table for n symbols with these code lengths; value[] are the entries without the length. */
static int
si_build (uint32_t * t, uint32_t size, int bits, const uint8_t * len, int n, const uint32_t * value, int one_code_ok)
{
  uint32_t count[16] = { 0 }, code[16], c = 0, next = 1u << bits;
  int left = 1, max = 0;
  for (int i = 0; i < n; i++)
    count[len[i]]++;
  count[0] = 0;
  for (int l = 1; l < 16; l++) {
    code[l] = c = (c + count[l - 1]) << 1;
    left = left * 2 - (int) count[l];
    if (left < 0)
      return 0;
    if (count[l])
      max = l;
  }
  if (left && !(one_code_ok && max <= 1))  /* as zlib: a lone code is one bit long */
    return 0;
  if (left)
    for (uint32_t i = 0; i < next; i++)
      t[i] = (uint32_t) SI_BAD << 8;
  int sub = max > bits ? max - bits : 0;
  if (sub)
    for (uint32_t i = 0; i < next; i++)
      t[i] = 0;
  for (int i = 0; i < n; i++) {
    int l = len[i];
    if (!l)
      continue;
    uint32_t r = si_reverse (code[l]++, l);
    if (l <= bits) {
      for (uint32_t k = r; k < 1u << bits; k += 1u << l)
        t[k] = value[i] | (uint32_t) l;
      continue;
    }
    uint32_t *first = &t[r & ((1u << bits) - 1)];
    if (!*first) {
      if (next + (1u << sub) > size)
        return 0;
      *first = next << 16 | (uint32_t) (SI_SUB | sub) << 8 | (uint32_t) bits;
      next += 1u << sub;
    }
    for (uint32_t k = r >> bits; k < 1u << sub; k += 1u << (l - bits))
      t[(*first >> 16) + k] = value[i] | (uint32_t) (l - bits);
  }
  return 1;
}

static uint32_t
si_adler32 (uint32_t adler, const uint8_t * p, size_t n)
{
  uint32_t a = adler & 0xffff, b = adler >> 16;
  while (n) {
    size_t k = n < 5552 ? n : 5552;
    n -= k;
#ifdef __aarch64__
    /* Sums per column of 64 bytes (at most 86 blocks, so 16 bits hold them), weighted once at the end. */
    static const uint16_t w[32] = { 64, 63, 62, 61, 60, 59, 58, 57, 56, 55, 54, 53, 52, 51, 50, 49, 48, 47, 46, 45, 44, 43,
      42, 41, 40, 39, 38, 37, 36, 35, 34, 33 };
    uint32x4_t va = vdupq_n_u32 (0), vb = va, vs = va;
    uint16x8_t col[8] = { { 0 } };
    size_t blocks = k / 64;
    b += a * (uint32_t) (blocks * 64);
    for (size_t i = 0; i < blocks; i++, p += 64) {
      uint8x16_t x0 = vld1q_u8 (p), x1 = vld1q_u8 (p + 16), x2 = vld1q_u8 (p + 32), x3 = vld1q_u8 (p + 48);
      vs = vaddq_u32 (vs, va);  /* sums before this block count 64 times */
      va = vpadalq_u16 (va, vpadalq_u8 (vpadalq_u8 (vpadalq_u8 (vpaddlq_u8 (x0), x1), x2), x3));
      col[0] = vaddw_u8 (col[0], vget_low_u8 (x0));
      col[1] = vaddw_high_u8 (col[1], x0);
      col[2] = vaddw_u8 (col[2], vget_low_u8 (x1));
      col[3] = vaddw_high_u8 (col[3], x1);
      col[4] = vaddw_u8 (col[4], vget_low_u8 (x2));
      col[5] = vaddw_high_u8 (col[5], x2);
      col[6] = vaddw_u8 (col[6], vget_low_u8 (x3));
      col[7] = vaddw_high_u8 (col[7], x3);
    }
    for (int i = 0; i < 8; i++) {
      uint16x8_t wi = i < 4 ? vld1q_u16 (w + 8 * i) : vsubq_u16 (vld1q_u16 (w + 8 * (i - 4)), vdupq_n_u16 (32));
      vb = vmlal_high_u16 (vmlal_u16 (vb, vget_low_u16 (col[i]), vget_low_u16 (wi)), col[i], wi);
    }
    a += vaddvq_u32 (va);
    b = (uint32_t) ((b + vaddlvq_u32 (vs) * 64 + vaddlvq_u32 (vb)) % 65521);
    k %= 64;
#endif
    while (k--) {
      a += *p++;
      b += a;
    }
    a %= 65521;
    b %= 65521;
  }
  return b << 16 | a;
}

/* Tops up s->in: keeps 8 bytes before *p (the bit reader may step back), appends from the slices, zeros behind the end. */
static void
si_more (StreamInflate * s, const uint8_t * base, const SiSlice ** slice, size_t * n_slices, size_t * used,
    const uint8_t ** p, const uint8_t ** end)
{
  const uint8_t *from = *p - s->in > 8 ? *p - 8 : s->in;
  uint8_t *to = s->in + (*end - from);
  memmove (s->in, from, (size_t) (*end - from));
  *p -= from - s->in;
  for (size_t room = SI_INPUT; *n_slices && room;) {
    size_t k = (*slice)->len - *used;
    k = k < room ? k : room;
    memcpy (to, base + (*slice)->off + *used, k);
    to += k;
    room -= k;
    *used += k;
    if (*used == (*slice)->len) {
      ++*slice;
      --*n_slices;
      *used = 0;
    }
  }
  memset (to, 0, 32);
  *end = to;
}

/* Decompress the stream made of these pieces of base. hold: the most data the consumer ever leaves unused.
 * Returns 1 when the whole stream was good and all of it was consumed. */
static int
stream_inflate (StreamInflate * s, const uint8_t * base, const SiSlice * slice, size_t n_slices, size_t hold,
    si_consumer consume, void *user)
{
  static const uint16_t len_base[31] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99,
    115, 131, 163, 195, 227, 258 };
  static const uint8_t len_extra[31] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
  static const uint16_t dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025,
    1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
  static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
  const uint8_t *p = s->in, *end = p;
  size_t used = 0;
#define SI_MORE() do { if (end - p < SI_MARGIN && n_slices) si_more (s, base, &slice, &n_slices, &used, &p, &end); } while (0)
  SI_MORE ();
  if (end - p < 6 || (p[0] & 15) != 8 || p[0] >> 4 > 7 || (p[0] << 8 | p[1]) % 31 || p[1] & 32)
    return 0;
  p += 2;
  size_t cap = SI_WINDOW + hold + SI_CHUNK + SI_SLOP;
  if (cap > s->cap) {
    free (s->out);
    s->out = malloc (cap);
    s->cap = s->out ? cap : 0;
    if (!s->out)
      return 0;
  }
  uint32_t value[288 + 32];
  for (int i = 0; i < 256; i++)
    value[i] = SI_LITERAL | (uint32_t) i << 16;
  value[256] = (uint32_t) SI_END << 8;
  for (int i = 257; i < 288; i++)
    value[i] = i < 286 ? (uint32_t) len_base[i - 257] << 16 | (uint32_t) len_extra[i - 257] << 8 : (uint32_t) SI_BAD << 8;
  uint32_t *dvalue = value + 288;
  for (int i = 0; i < 32; i++)
    dvalue[i] = i < 30 ? (uint32_t) dist_base[i] << 16 | (uint32_t) (i < 4 ? 0 : i / 2 - 1) << 8 : (uint32_t) SI_BAD << 8;

  uint64_t acc = 0;
  unsigned have = 0;            /* bits in acc */
  uint8_t *const start = s->out, *o = start, *seen = start, *summed = start;
  uint8_t *const limit = start + cap - SI_SLOP;
  uint32_t adler = 1;
  int last;

#define SI_REFILL() do { uint64_t v_; memcpy (&v_, p, 8); acc |= v_ << have; p += (63 - have) >> 3; have |= 56; } while (0)
#define SI_TAKE(k) (acc >>= (k), have -= (k))
#define SI_BITS(k) ((uint32_t) acc & ((1u << (k)) - 1))
  /* Bits are read a little past the end (si_more puts zeros there); more than that is a cut-off stream. */
#define SI_PAST_END() (p > end + 8)
#define SI_FLUSH() do { \
    adler = si_adler32 (adler, summed, (size_t) (o - summed)); \
    size_t used_ = consume (user, seen, (size_t) (o - seen)); \
    if (used_ > (size_t) (o - seen)) return 0; \
    seen += used_; \
    uint8_t *keep_ = o - start > (ptrdiff_t) SI_WINDOW ? o - SI_WINDOW : start; \
    if (seen < keep_) keep_ = seen; \
    size_t move_ = (size_t) (o - keep_), by_ = (size_t) (keep_ - start); \
    memmove (start, keep_, move_); \
    o -= by_; seen -= by_; summed = o; \
    if (o >= limit) return 0; \
  } while (0)

  do {
    SI_MORE ();
    if (SI_PAST_END ())
      return 0;
    SI_REFILL ();
    last = SI_BITS (1);
    int type = SI_BITS (3) >> 1;
    SI_TAKE (3);
    if (type == 0) {
      SI_TAKE (have & 7);
      p -= have >> 3;
      acc = have = 0;
      if (p > end || end - p < 4)
        return 0;
      size_t len = (size_t) (p[0] | p[1] << 8);
      if (len != (size_t) ((p[2] | p[3] << 8) ^ 0xffff))
        return 0;
      p += 4;
      while (len) {
        SI_MORE ();
        size_t k = (size_t) (limit - o), left = (size_t) (end - p);
        if (!left)
          return 0;
        k = len < k ? len : k;
        k = left < k ? left : k;
        memcpy (o, p, k);
        o += k;
        p += k;
        len -= k;
        if (o >= limit)
          SI_FLUSH ();
      }
      continue;
    }
    if (type == 3)
      return 0;
    uint8_t lens[320];
    int nl = 288, nd = 32;
    if (type == 1) {
      memset (lens, 8, 144);
      memset (lens + 144, 9, 112);
      memset (lens + 256, 7, 24);
      memset (lens + 280, 8, 8);
      memset (lens + 288, 5, 32);
    } else {
      nl = (int) SI_BITS (5) + 257;
      SI_TAKE (5);
      nd = (int) SI_BITS (5) + 1;
      SI_TAKE (5);
      int nc = (int) SI_BITS (4) + 4;
      SI_TAKE (4);
      if (nl > 286 || nd > 30)
        return 0;
      uint8_t cl[19] = { 0 };
      static const uint32_t cv[19] = { 0 << 16, 1 << 16, 2 << 16, 3 << 16, 4 << 16, 5 << 16, 6 << 16, 7 << 16, 8 << 16, 9 << 16,
        10 << 16, 11 << 16, 12 << 16, 13 << 16, 14 << 16, 15 << 16, 16 << 16, 17 << 16, 18 << 16 };
      for (int i = 0; i < nc; i++) {
        SI_REFILL ();
        cl[order[i]] = (uint8_t) SI_BITS (3);
        SI_TAKE (3);
      }
      if (!si_build (s->dist, SI_DIST_SIZE, 7, cl, 19, cv, 0))
        return 0;
      for (int i = 0; i < nl + nd;) {
        SI_MORE ();
        SI_REFILL ();
        if (SI_PAST_END ())
          return 0;
        uint32_t e = s->dist[SI_BITS (7)];
        SI_TAKE (e & 255);
        uint32_t sym = e >> 16;
        if (sym < 16) {
          lens[i++] = (uint8_t) sym;
          continue;
        }
        static const uint8_t xb[3] = { 2, 3, 7 }, xo[3] = { 3, 3, 11 };
        int k = (int) SI_BITS (xb[sym - 16]) + xo[sym - 16];
        SI_TAKE (xb[sym - 16]);
        if (k > nl + nd - i || (sym == 16 && !i))
          return 0;
        memset (lens + i, sym == 16 ? lens[i - 1] : 0, (size_t) k);
        i += k;
      }
      if (!lens[256])
        return 0;
    }
    if (!si_build (s->lit, SI_LIT_SIZE, SI_LIT_BITS, lens, nl, value, 0) ||
        !si_build (s->dist, SI_DIST_SIZE, SI_DIST_BITS, lens + nl, nd, dvalue, 1))
      return 0;

    for (;;) {
      if (o >= limit)
        SI_FLUSH ();
      SI_MORE ();
      SI_REFILL ();
      if (SI_PAST_END ())
        return 0;
      uint32_t e = s->lit[SI_BITS (SI_LIT_BITS)];
      if (e & SI_LITERAL) {     /* up to 3 short literals from one refill */
        SI_TAKE (e & 255);
        *o++ = (uint8_t) (e >> 16);
        e = s->lit[SI_BITS (SI_LIT_BITS)];
        if (e & SI_LITERAL) {
          SI_TAKE (e & 255);
          *o++ = (uint8_t) (e >> 16);
          e = s->lit[SI_BITS (SI_LIT_BITS)];
          if (e & SI_LITERAL) {
            SI_TAKE (e & 255);
            *o++ = (uint8_t) (e >> 16);
            continue;
          }
        }
        SI_REFILL ();
      }
      if (SI_KIND (e) & SI_SUB) {
        SI_TAKE (SI_LIT_BITS);
        e = s->lit[(e >> 16) + SI_BITS (e >> 8 & 31)];
        if (e & SI_LITERAL) {
          SI_TAKE (e & 255);
          *o++ = (uint8_t) (e >> 16);
          continue;
        }
      }
      SI_TAKE (e & 255);
      if (SI_KIND (e)) {
        if (SI_KIND (e) & SI_END)
          break;
        return 0;
      }
      size_t len = (e >> 16) + SI_BITS (e >> 8 & 31);
      SI_TAKE (e >> 8 & 31);
      e = s->dist[SI_BITS (SI_DIST_BITS)];
      if (SI_KIND (e) & SI_SUB) {
        SI_TAKE (SI_DIST_BITS);
        e = s->dist[(e >> 16) + SI_BITS (e >> 8 & 31)];
      }
      if (SI_KIND (e))
        return 0;
      SI_TAKE (e & 255);
      size_t dist = (e >> 16) + SI_BITS (e >> 8 & 31);
      SI_TAKE (e >> 8 & 31);
      if (dist > (size_t) (o - start))
        return 0;
      uint8_t *const stop = o + len;
      const uint8_t *from = o - dist;
      if (dist < 16) {          /* lay down 16 bytes one by one, then copy from a multiple of dist that is >= 16 back */
        for (int i = 0; i < 16; i++)
          o[i] = from[i];
        static const uint8_t back[16] = { 0, 16, 16, 18, 16, 20, 18, 21, 16, 18, 20, 22, 24, 26, 28, 30 };
        o += 16;
        from = o - back[dist];
      }
      for (; o < stop; o += 16, from += 16)
        memcpy (o, from, 16);
      o = stop;
    }
  } while (!last);
  SI_FLUSH ();
  if (seen != o)
    return 0;
  p -= have >> 3;
  SI_MORE ();                   /* the checksum may be in the next piece of input */
  return p <= end && end - p >= 4 && ((uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3]) == adler;
#undef SI_MORE
#undef SI_REFILL
#undef SI_TAKE
#undef SI_BITS
#undef SI_PAST_END
#undef SI_FLUSH
}

/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* ProRes inverse DCT for 64-bit ARM: the exact integer math of libavcodec/proresdsp.c, 8 columns at a time. */
#include <arm_neon.h>

#include "libavutil/attributes.h"
#include "libavutil/common.h"
#include "libavcodec/proresdsp.h"

/* The cosine factors; each fits a signed 16-bit lane only after subtracting big[] * 65536 (12-bit version). */
typedef struct { int16_t w[8]; } Factors;
static const Factors f10 = { { 0, 22725, 21407, 19265, 16384, 12873, 8867, 4520 } };
static const Factors f12 = { { 0, 45451 - 65536, 42813 - 65536, 38531 - 65536, 32767, 25746, 17734, 9041 } };

typedef struct { int32x4_t l, h; } W32;

/* acc += x * w[k] (sign 1) or acc -= x * w[k] (sign -1), modulo 2^32 like the C code */
static av_always_inline W32 mac(W32 acc, int16x8_t x, const int16x8_t w, const int k, const int sign, const int big, const int hi)
{
#define ONE(half, get, k_) \
    acc.half = sign > 0 ? vmlal_laneq_s16(acc.half, get(x), w, k_) : vmlsl_laneq_s16(acc.half, get(x), w, k_); \
    if (big && k_ <= 3) \
        acc.half = sign > 0 ? vaddq_s32(acc.half, vshll_n_s16(get(x), 16)) : vsubq_s32(acc.half, vshll_n_s16(get(x), 16));
#define LANE(k_) case k_: ONE(l, vget_low_s16, k_) if (hi) { ONE(h, vget_high_s16, k_) } break;
    switch (k) { LANE(1) LANE(2) LANE(3) LANE(4) LANE(5) LANE(6) LANE(7) }
#undef LANE
#undef ONE
    return acc;
}

/* One pass over 8 (or, hi = 0, the lower 4) lanes. odd: inputs 4..7 are not all zero. */
static av_always_inline void pass(int16x8_t x[8], const int16x8_t w, const int round, const int shift, const int big,
                                  const int hi, const int upper)
{
    const W32 zero = { vdupq_n_s32(0), vdupq_n_s32(0) };
    const W32 r = { vdupq_n_s32(round), vdupq_n_s32(round) };
#define MAC(acc, i, k, sign) mac(acc, x[i], w, k, sign, big, hi)
    W32 e = MAC(r, 0, 4, 1), a0, a1, a2, a3, b0, b1, b2, b3;
    a0 = MAC(e, 2, 2, 1);
    a1 = MAC(e, 2, 6, 1);
    a2 = MAC(e, 2, 6, -1);
    a3 = MAC(e, 2, 2, -1);
    b0 = MAC(MAC(zero, 1, 1, 1), 3, 3, 1);
    b1 = MAC(MAC(zero, 1, 3, 1), 3, 7, -1);
    b2 = MAC(MAC(zero, 1, 5, 1), 3, 1, -1);
    b3 = MAC(MAC(zero, 1, 7, 1), 3, 5, -1);
    if (upper) {
        a0 = MAC(MAC(a0, 4, 4, 1), 6, 6, 1);
        a1 = MAC(MAC(a1, 4, 4, -1), 6, 2, -1);
        a2 = MAC(MAC(a2, 4, 4, -1), 6, 2, 1);
        a3 = MAC(MAC(a3, 4, 4, 1), 6, 6, -1);
        b0 = MAC(MAC(b0, 5, 5, 1), 7, 7, 1);
        b1 = MAC(MAC(b1, 5, 1, -1), 7, 5, -1);
        b2 = MAC(MAC(b2, 5, 7, 1), 7, 3, 1);
        b3 = MAC(MAC(b3, 5, 3, 1), 7, 1, -1);
    }
#undef MAC
    /* >> shift, then keep the low 16 bits */
#define HALF(op, a, b, half) vmovn_s32(vshrq_n_s32(op(a.half, b.half), shift))
#define OUT(op, a, b) vcombine_s16(HALF(op, a, b, l), hi ? HALF(op, a, b, h) : vdup_n_s16(0))
    x[0] = OUT(vaddq_s32, a0, b0);
    x[7] = OUT(vsubq_s32, a0, b0);
    x[1] = OUT(vaddq_s32, a1, b1);
    x[6] = OUT(vsubq_s32, a1, b1);
    x[2] = OUT(vaddq_s32, a2, b2);
    x[5] = OUT(vsubq_s32, a2, b2);
    x[3] = OUT(vaddq_s32, a3, b3);
    x[4] = OUT(vsubq_s32, a3, b3);
#undef OUT
#undef HALF
}

static av_always_inline void transpose(int16x8_t x[8])
{
    int16x8x2_t a = vtrnq_s16(x[0], x[1]), b = vtrnq_s16(x[2], x[3]), c = vtrnq_s16(x[4], x[5]), d = vtrnq_s16(x[6], x[7]);
#define T32(p, q) vtrnq_s32(vreinterpretq_s32_s16(p), vreinterpretq_s32_s16(q))
    int32x4x2_t e = T32(a.val[0], b.val[0]), f = T32(a.val[1], b.val[1]), g = T32(c.val[0], d.val[0]), h = T32(c.val[1], d.val[1]);
#undef T32
#define LO(p, q) vreinterpretq_s16_s64(vtrn1q_s64(vreinterpretq_s64_s32(p), vreinterpretq_s64_s32(q)))
#define HI(p, q) vreinterpretq_s16_s64(vtrn2q_s64(vreinterpretq_s64_s32(p), vreinterpretq_s64_s32(q)))
    x[0] = LO(e.val[0], g.val[0]); x[4] = HI(e.val[0], g.val[0]);
    x[1] = LO(f.val[0], h.val[0]); x[5] = HI(f.val[0], h.val[0]);
    x[2] = LO(e.val[1], g.val[1]); x[6] = HI(e.val[1], g.val[1]);
    x[3] = LO(f.val[1], h.val[1]); x[7] = HI(f.val[1], h.val[1]);
#undef LO
#undef HI
}

static av_always_inline int any(int16x8_t a, int16x8_t b, int16x8_t c, int16x8_t d)
{
    return vmaxvq_u32(vreinterpretq_u32_s16(vorrq_s16(vorrq_s16(a, b), vorrq_s16(c, d)))) != 0;
}

static av_always_inline void idct_put(uint16_t *out, ptrdiff_t linesize, const int16_t *block, const int16_t *qmat, const int bits)
{
    const int big = bits == 12;
    const int16x8_t w = vld1q_s16(big ? f12.w : f10.w);
    int16x8_t x[8];
    for (int i = 0; i < 8; i++)
        x[i] = vmulq_s16(vld1q_s16(block + 8 * i), vld1q_s16(qmat + 8 * i));
    const int low_rows = any(x[4], x[5], x[6], x[7]);
    if (!low_rows && !any(vsetq_lane_s16(0, x[0], 0), x[1], x[2], x[3])) { /* a flat block: both passes on one value */
        const int d = vgetq_lane_s16(x[0], 0);
        const int a = (int16_t) (big ? (d + 1) >> 1 : (d * 16384 + 16384) >> 15);
        const int v = big ? ((int16_t) (a + 8192) * 32767 + 2 * 32767) >> 17 : ((int16_t) (a + 8192) * 16384 + 8 * 16384) >> 18;
        const uint16x8_t c = vdupq_n_u16(av_clip((int16_t) v, 4, (1 << bits) - 5));
        for (int i = 0; i < 8; i++)
            vst1q_u16((uint16_t *) ((uint8_t *) out + i * linesize), c);
        return;
    }
    transpose(x);
    /* 12 bit: a row with only its first value set is rounded differently */
    const int16x8_t dc = vrshrq_n_s16(x[0], 1);
    const uint16x8_t dc_only = vceqq_s16(vorrq_s16(vorrq_s16(vorrq_s16(x[1], x[2]), vorrq_s16(x[3], x[4])),
                                                   vorrq_s16(vorrq_s16(x[5], x[6]), x[7])), vdupq_n_s16(0));
    const int right_cols = any(x[4], x[5], x[6], x[7]);
    const int shift = big ? 16 : 15;
#define ROWS(hi, upper) pass(x, w, 1 << (shift - 1), shift, big, hi, upper)
    if (low_rows) {
        if (right_cols) ROWS(1, 1); else ROWS(1, 0);
    } else {
        if (right_cols) ROWS(0, 1); else ROWS(0, 0);
    }
#undef ROWS
    if (big)
        for (int i = 0; i < 8; i++)
            x[i] = vbslq_s16(dc_only, dc, x[i]);
    transpose(x);
    x[0] = vaddq_s16(x[0], vdupq_n_s16(8192));
    const int cshift = big ? 17 : 18, cround = big ? 2 * 32767 : 8 * 16384;
    if (low_rows)
        pass(x, w, cround, cshift, big, 1, 1);
    else
        pass(x, w, cround, cshift, big, 1, 0);
    const int16x8_t lo = vdupq_n_s16(4), up = vdupq_n_s16((1 << bits) - 5);
    for (int i = 0; i < 8; i++)
        vst1q_u16((uint16_t *) ((uint8_t *) out + i * linesize), vreinterpretq_u16_s16(vminq_s16(vmaxq_s16(x[i], lo), up)));
}

static void idct_put_10_neon(uint16_t *out, ptrdiff_t linesize, int16_t *block, const int16_t *qmat)
{
    idct_put(out, linesize, block, qmat, 10);
}

static void idct_put_12_neon(uint16_t *out, ptrdiff_t linesize, int16_t *block, const int16_t *qmat)
{
    idct_put(out, linesize, block, qmat, 12);
}

av_cold void ff_proresdsp_init_aarch64(ProresDSPContext *dsp, int bits_per_raw_sample)
{
    dsp->idct_put = bits_per_raw_sample == 10 ? idct_put_10_neon : idct_put_12_neon;
}

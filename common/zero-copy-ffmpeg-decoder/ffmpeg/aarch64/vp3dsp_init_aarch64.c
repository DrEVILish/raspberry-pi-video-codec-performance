/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Theora/VP3 inverse DCT and loop filter for 64-bit ARM: the exact integer math of libavcodec/vp3dsp.c, 8 pixels at a time. */
#include <arm_neon.h>
#include <string.h>

#include "libavutil/attributes.h"
#include "libavcodec/vp3dsp.h"

typedef struct { int32x4_t l, h; } W32;

static av_always_inline W32 wide(int16x8_t x) { return (W32) { vmovl_s16(vget_low_s16(x)), vmovl_high_s16(x) }; }
static av_always_inline W32 add(W32 a, W32 b) { return (W32) { vaddq_s32(a.l, b.l), vaddq_s32(a.h, b.h) }; }
static av_always_inline W32 sub(W32 a, W32 b) { return (W32) { vsubq_s32(a.l, b.l), vsubq_s32(a.h, b.h) }; }
/* (c * a) >> 16, modulo 2^32 like the C code */
static av_always_inline W32 mul(int c, W32 a)
{
    return (W32) { vshrq_n_s32(vmulq_n_s32(a.l, c), 16), vshrq_n_s32(vmulq_n_s32(a.h, c), 16) };
}

static av_always_inline void pass(const int16x8_t x[8], W32 o[8], int round)
{
    W32 i0 = wide(x[0]), i1 = wide(x[1]), i2 = wide(x[2]), i3 = wide(x[3]);
    W32 i4 = wide(x[4]), i5 = wide(x[5]), i6 = wide(x[6]), i7 = wide(x[7]);
    const W32 r = { vdupq_n_s32(round), vdupq_n_s32(round) };
    W32 A = add(mul(64277, i1), mul(12785, i7)), B = sub(mul(12785, i1), mul(64277, i7));
    W32 C = add(mul(54491, i3), mul(36410, i5)), D = sub(mul(54491, i5), mul(36410, i3));
    W32 Ad = mul(46341, sub(A, C)), Bd = mul(46341, sub(B, D)), Cd = add(A, C), Dd = add(B, D);
    W32 E = add(mul(46341, add(i0, i4)), r), F = add(mul(46341, sub(i0, i4)), r);
    W32 G = add(mul(60547, i2), mul(25080, i6)), H = sub(mul(25080, i2), mul(60547, i6));
    W32 Ed = sub(E, G), Gd = add(E, G), Add = add(F, Ad), Bdd = sub(Bd, H), Fd = sub(F, Ad), Hd = add(Bd, H);
    o[0] = add(Gd, Cd);
    o[7] = sub(Gd, Cd);
    o[1] = add(Add, Hd);
    o[2] = sub(Add, Hd);
    o[3] = add(Ed, Dd);
    o[4] = sub(Ed, Dd);
    o[5] = add(Fd, Bdd);
    o[6] = sub(Fd, Bdd);
}

static av_always_inline void idct(uint8_t *dst, ptrdiff_t stride, int16_t *block, int put)
{
    int16x8_t x[8];
    W32 o[8];
    for (int i = 0; i < 8; i++)
        x[i] = vld1q_s16(block + 8 * i);
    memset(block, 0, 64 * sizeof(*block));
    pass(x, o, 0);
    for (int i = 0; i < 8; i++)
        x[i] = vcombine_s16(vmovn_s32(o[i].l), vmovn_s32(o[i].h));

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
    pass(x, o, put ? 8 + 16 * 128 : 8);
    for (int i = 0; i < 8; i++, dst += stride) {
        int16x8_t v = vcombine_s16(vqmovn_s32(vshrq_n_s32(o[i].l, 4)), vqmovn_s32(vshrq_n_s32(o[i].h, 4)));
        if (!put)
            v = vqaddq_s16(v, vreinterpretq_s16_u16(vmovl_u8(vld1_u8(dst))));
        vst1_u8(dst, vqmovun_s16(v));
    }
}

static void idct_put_neon(uint8_t *dst, ptrdiff_t stride, int16_t *block)
{
    idct(dst, stride, block, 1);
}

static void idct_add_neon(uint8_t *dst, ptrdiff_t stride, int16_t *block)
{
    idct(dst, stride, block, 0);
}

static void idct_dc_add_neon(uint8_t *dst, ptrdiff_t stride, int16_t *block)
{
    int16x8_t dc = vdupq_n_s16((block[0] + 15) >> 5);
    for (int i = 0; i < 8; i++, dst += stride)
        vst1_u8(dst, vqmovun_s16(vaddq_s16(dc, vreinterpretq_s16_u16(vmovl_u8(vld1_u8(dst))))));
    block[0] = 0;
}

/* p[-2], p[-1], p[0], p[1] across the edge; changes the middle two. The C code looks the correction up in a table made
 * by ff_vp3dsp_set_bounding_values: v up to the limit, then back down to 0 at twice the limit. */
static av_always_inline void filter(uint8x8_t p0, uint8x8_t *p1, uint8x8_t *p2, uint8x8_t p3, const int *bounding_values)
{
    int16x8_t twice = vdupq_n_s16(bounding_values[129] & 255);   /* 2 x the limit in every byte */
    int16x8_t mid = vreinterpretq_s16_u16(vsubl_u8(*p2, *p1));
    int16x8_t v = vaddq_s16(vreinterpretq_s16_u16(vsubl_u8(p0, p3)), vmulq_n_s16(mid, 3));
    v = vrshrq_n_s16(v, 3);
    int16x8_t mag = vabsq_s16(v), neg = vshrq_n_s16(v, 15);
    mag = vmaxq_s16(vminq_s16(mag, vsubq_s16(twice, mag)), vdupq_n_s16(0));
    v = vsubq_s16(veorq_s16(mag, neg), neg);
    *p1 = vqmovun_s16(vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(*p1)), v));
    *p2 = vqmovun_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(*p2)), v));
}

static void v_loop_filter_neon(uint8_t *p, ptrdiff_t stride, int *bounding_values)
{
    uint8x8_t p1 = vld1_u8(p - stride), p2 = vld1_u8(p);
    filter(vld1_u8(p - 2 * stride), &p1, &p2, vld1_u8(p + stride), bounding_values);
    vst1_u8(p - stride, p1);
    vst1_u8(p, p2);
}

static void h_loop_filter_neon(uint8_t *p, ptrdiff_t stride, int *bounding_values)
{
    uint32_t in[8];
    uint8x8x4_t c;
    uint8x8x2_t mid;
    uint16_t out[8];
    for (int i = 0; i < 8; i++)
        memcpy(&in[i], p + i * stride - 2, 4);
    c = vld4_u8((const uint8_t *) in);
    filter(c.val[0], &c.val[1], &c.val[2], c.val[3], bounding_values);
    mid.val[0] = c.val[1];
    mid.val[1] = c.val[2];
    vst2_u8((uint8_t *) out, mid);
    for (int i = 0; i < 8; i++)
        memcpy(p + i * stride - 1, &out[i], 2);
}

av_cold void ff_vp3dsp_init_aarch64(VP3DSPContext *c)
{
    c->idct_put = idct_put_neon;
    c->idct_add = idct_add_neon;
    c->idct_dc_add = idct_dc_add_neon;
    c->v_loop_filter = c->v_loop_filter_unaligned = v_loop_filter_neon;
    c->h_loop_filter = c->h_loop_filter_unaligned = h_loop_filter_neon;
}

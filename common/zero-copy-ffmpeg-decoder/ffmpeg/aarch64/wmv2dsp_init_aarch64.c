/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* WMV2 inverse DCT for 64-bit ARM: the exact integer math of libavcodec/wmv2dsp.c, 8 pixels at a time. */
#include <arm_neon.h>

#include "libavutil/attributes.h"
#include "libavcodec/idctdsp.h"
#include "libavcodec/wmv2dsp.h"

/* 4 lanes of one pass; cols: the second pass (more precision). upper: inputs 4..7 are not all zero. */
static av_always_inline void pass4(const int16x4_t x[8], int16x4_t o[8], const int cols, const int upper)
{
    int32x4_t a0 = vshll_n_s16(x[0], 11), a4 = a0;
    int32x4_t a1 = vmull_n_s16(x[1], 2841), a7 = vmull_n_s16(x[1], 565);
    int32x4_t a5 = vmull_n_s16(x[3], 2408), a3 = vmull_n_s16(x[3], -1609);
    int32x4_t a2 = vmull_n_s16(x[2], 2676), a6 = vmull_n_s16(x[2], 1108);
    if (upper) {
        a0 = vaddq_s32(a0, vshll_n_s16(x[4], 11));
        a4 = vsubq_s32(a4, vshll_n_s16(x[4], 11));
        a1 = vmlal_n_s16(a1, x[7], 565);
        a7 = vmlsl_n_s16(a7, x[7], 2841);
        a5 = vmlal_n_s16(a5, x[5], 1609);
        a3 = vmlal_n_s16(a3, x[5], 2408);
        a2 = vmlal_n_s16(a2, x[6], 1108);
        a6 = vmlsl_n_s16(a6, x[6], 2676);
    }
    if (cols) {
        const int32x4_t r = vdupq_n_s32(4);
        a0 = vshrq_n_s32(a0, 3);
        a4 = vshrq_n_s32(a4, 3);
        a1 = vshrq_n_s32(vaddq_s32(a1, r), 3);
        a7 = vshrq_n_s32(vaddq_s32(a7, r), 3);
        a5 = vshrq_n_s32(vaddq_s32(a5, r), 3);
        a3 = vshrq_n_s32(vaddq_s32(a3, r), 3);
        a2 = vshrq_n_s32(vaddq_s32(a2, r), 3);
        a6 = vshrq_n_s32(vaddq_s32(a6, r), 3);
    }
    int32x4_t d = vsubq_s32(a1, a5), e = vsubq_s32(a7, a3), r8 = vdupq_n_s32(128);
    int32x4_t s1 = vshrq_n_s32(vmlaq_n_s32(r8, vaddq_s32(d, e), 181), 8);
    int32x4_t s2 = vshrq_n_s32(vmlaq_n_s32(r8, vsubq_s32(d, e), 181), 8);
    int32x4_t half = vdupq_n_s32(cols ? 1 << 13 : 1 << 7);
    int32x4_t p = vaddq_s32(vaddq_s32(a0, a2), half), q = vaddq_s32(vsubq_s32(a0, a2), half);
    int32x4_t t = vaddq_s32(vaddq_s32(a4, a6), half), u = vaddq_s32(vsubq_s32(a4, a6), half);
    int32x4_t m = vaddq_s32(a1, a5), n = vaddq_s32(a7, a3);
#define OUT(v) (cols ? vshrn_n_s32(v, 14) : vshrn_n_s32(v, 8))
    o[0] = OUT(vaddq_s32(p, m));
    o[7] = OUT(vsubq_s32(p, m));
    o[1] = OUT(vaddq_s32(t, s1));
    o[6] = OUT(vsubq_s32(t, s1));
    o[2] = OUT(vaddq_s32(u, s2));
    o[5] = OUT(vsubq_s32(u, s2));
    o[3] = OUT(vaddq_s32(q, n));
    o[4] = OUT(vsubq_s32(q, n));
#undef OUT
}

static av_always_inline void pass(int16x8_t x[8], const int cols, const int upper)
{
    int16x4_t l[8], h[8];
    for (int i = 0; i < 8; i++) {
        l[i] = vget_low_s16(x[i]);
        h[i] = vget_high_s16(x[i]);
    }
    pass4(l, l, cols, upper);
    pass4(h, h, cols, upper);
    for (int i = 0; i < 8; i++)
        x[i] = vcombine_s16(l[i], h[i]);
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

static av_always_inline int any(const int16x8_t *x)
{
    return vmaxvq_u32(vreinterpretq_u32_s16(vorrq_s16(vorrq_s16(x[0], x[1]), vorrq_s16(x[2], x[3])))) != 0;
}

static av_always_inline void idct(uint8_t *dst, ptrdiff_t stride, const int16_t *block, const int add)
{
    int16x8_t x[8];
    for (int i = 0; i < 8; i++)
        x[i] = vld1q_s16(block + 8 * i);
    const int lower = any(x + 4);
    transpose(x);
    if (any(x + 4))
        pass(x, 0, 1);
    else
        pass(x, 0, 0);
    transpose(x);
    if (lower)
        pass(x, 1, 1);
    else
        pass(x, 1, 0);
    for (int i = 0; i < 8; i++, dst += stride) {
        if (add)
            x[i] = vqaddq_s16(x[i], vreinterpretq_s16_u16(vmovl_u8(vld1_u8(dst))));
        vst1_u8(dst, vqmovun_s16(x[i]));
    }
}

static void idct_put_neon(uint8_t *dst, ptrdiff_t stride, int16_t *block)
{
    idct(dst, stride, block, 0);
}

static void idct_add_neon(uint8_t *dst, ptrdiff_t stride, int16_t *block)
{
    idct(dst, stride, block, 1);
}

av_cold void ff_wmv2dsp_init_aarch64(IDCTDSPContext *c)
{
    c->idct_put = idct_put_neon;
    c->idct_add = idct_add_neon;
}

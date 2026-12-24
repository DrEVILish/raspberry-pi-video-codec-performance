/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Compares the NEON code of common/zero-copy-ffmpeg-decoder/ffmpeg/aarch64 with FFmpeg's C code on random blocks.
 * On the Pi, after "make tuned" there:
 *   B=common/zero-copy-ffmpeg-decoder/ffmpeg/build
 *   cc -O2 -I$B tools/ffmpeg-neon-test.c $B/libavcodec/libavcodec.a $B/libavutil/libavutil.a -lm -lpthread -o /tmp/neon-test && /tmp/neon-test */
#include <stdio.h>
#include <string.h>

/* FFmpeg's C code, without its calls to the NEON code */
#include "config.h"
#undef ARCH_AARCH64
#define ARCH_AARCH64 0
#include "libavutil/internal.h"
#include "libavcodec/proresdsp.c"
#include "libavcodec/vp3dsp.c"
#include "libavcodec/wmv2dsp.c"

static uint32_t rnd (void)
{
  static uint64_t s = 88172645463325252ull;
  s ^= s << 13; s ^= s >> 7; s ^= s << 17;
  return s >> 16;
}

/* 0 to 64 coefficients, sometimes only in the low rows, of ordinary or extreme size */
static void gen (int16_t * b)
{
  static const int limit[] = { 1, 8, 16, 32, 64, 64 };
  int n = rnd () % 64, kind = rnd () % 5, lim = limit[rnd () % 6];
  memset (b, 0, 128);
  while (n--)
    b[rnd () % lim] = kind == 0 ? (int16_t) rnd () : kind == 1 ? (rnd () & 1 ? 32767 : -32768) :
        kind == 2 ? (int) (rnd () % 4095) - 2047 : kind == 3 ? (int) (rnd () % 65) - 32 : (int) (rnd () % 512) - 256;
}

int main (void)
{
  static const char *name[] = { "prores 10 bit", "prores 12 bit", "theora put", "theora add", "theora dc", "wmv2 put", "wmv2 add", "theora loop filter" };
  _Alignas (64) int16_t b[64], q[64], xc[64], xn[64];
  _Alignas (64) uint8_t d[1024], dc[1024], dn[1024];
  long bad[8] = { 0 }, total = 0;
  ProresDSPContext p10, p12, n10, n12;
  ff_proresdsp_init (&p10, 10); ff_proresdsp_init (&p12, 12);
  n10 = p10; n12 = p12;
  ff_proresdsp_init_aarch64 (&n10, 10); ff_proresdsp_init_aarch64 (&n12, 12);
  VP3DSPContext v, vn;
  ff_vp3dsp_init (&v); vn = v; ff_vp3dsp_init_aarch64 (&vn);
  IDCTDSPContext w, wn;
  memset (&w, 0, sizeof w); ff_wmv2dsp_init (&w); wn = w; ff_wmv2dsp_init_aarch64 (&wn);
  if (n10.idct_put == p10.idct_put || vn.idct_put == v.idct_put || wn.idct_put == w.idct_put) {
    puts ("FAIL: the C functions are already the NEON ones"); /* the comparison would prove nothing */
    return 1;
  }
  for (long it = 0; it < 1000000; it++) {
    gen (b);
    for (int i = 0; i < 64; i++) q[i] = it & 1 ? 1 : rnd () % 3 ? rnd () % 256 : rnd () % 32768;
    for (int i = 0; i < 1024; i += 4) { uint32_t r = rnd (); memcpy (d + i, &r, 4); }
    for (int k = 0; k < 7; k++) {
      memcpy (xc, b, 128); memcpy (xn, b, 128);
      memcpy (dc, d, 1024); memcpy (dn, d, 1024);
      switch (k) {
        case 0: p10.idct_put ((void *) dc, 64, xc, q); n10.idct_put ((void *) dn, 64, xn, q); break;
        case 1: p12.idct_put ((void *) dc, 64, xc, q); n12.idct_put ((void *) dn, 64, xn, q); break;
        case 2: v.idct_put (dc, 16, xc); vn.idct_put (dn, 16, xn); break;
        case 3: v.idct_add (dc, 16, xc); vn.idct_add (dn, 16, xn); break;
        case 4: v.idct_dc_add (dc, 16, xc); vn.idct_dc_add (dn, 16, xn); break;
        case 5: w.idct_put (dc, 16, xc); wn.idct_put (dn, 16, xn); break;
        case 6: w.idct_add (dc, 16, xc); wn.idct_add (dn, 16, xn); break;
      }
      /* Theora's functions must also clear the block */
      bad[k] += memcmp (dc, dn, 1024) || (k >= 2 && k <= 4 && memcmp (xc, xn, 128));
    }
  }
  for (int l = 0; l < 128; l++) {
    _Alignas (16) int bv[256 + 4];
    ff_vp3dsp_set_bounding_values (bv, l);
    for (int it = 0; it < 5000; it++) {
      for (int i = 0; i < 512; i++) d[i] = rnd () & 3 ? rnd () : rnd () & 1 ? 255 : 0;
      memcpy (dc, d, 512); memcpy (dn, d, 512);
      v.v_loop_filter (dc + 64, 16, bv + 127); vn.v_loop_filter (dn + 64, 16, bv + 127);
      v.h_loop_filter (dc + 260, 16, bv + 127); vn.h_loop_filter (dn + 260, 16, bv + 127);
      bad[7] += !!memcmp (dc, dn, 512);
    }
  }
  for (int k = 0; k < 8; k++) { printf ("%s %s: %ld different\n", bad[k] ? "FAIL" : "ok  ", name[k], bad[k]); total += bad[k]; }
  return total != 0;
}

/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Checks common/stream_inflate.h against zlib: good streams of every kind must come out equal, damaged ones must never
 * be accepted with other data. Usage: stream-inflate-test [rounds] */
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>
#include "../common/stream_inflate.h"

typedef struct { uint8_t *b; size_t n, cap, step; } Out;

/* Takes whole rows of step bytes, like the PNG reader. */
static size_t
take (void *user, const uint8_t * d, size_t n)
{
  Out *o = user;
  size_t k = n / o->step * o->step;
  if (o->n + k > o->cap)
    return (size_t) -1;
  memcpy (o->b + o->n, d, k);
  o->n += k;
  return k;
}

int
main (int argc, char **argv)
{
  static StreamInflate si;
  int rounds = argc > 1 ? atoi (argv[1]) : 3000, bad = 0, good = 0, refused = 0;
  for (int it = 0; it < rounds; it++) {
    srand ((unsigned) it);
    size_t step = 1 + rand () % 5000, n = step * (size_t) (1 + rand () % (it % 50 ? 30 : 300));
    uint8_t *raw = malloc (n);
    int kind = rand () % 5, mod = 1 + rand () % 255;
    for (size_t i = 0; i < n; i++)
      raw[i] = (uint8_t) (kind == 0 ? rand () : kind == 1 ? rand () % mod : kind == 2 ? i % (1 + mod % 17) * 13
          : kind == 3 ? (rand () % 20 && i ? raw[i - 1] : rand ()) : (rand () % 300 ? 0 : rand ()));
    z_stream z = { 0 };
    deflateInit2 (&z, rand () % 10, Z_DEFLATED, 9 + rand () % 7, 1 + rand () % 9, rand () % 5);
    uLong cap = deflateBound (&z, n) + 4096;
    uint8_t *c = malloc (cap);
    z.next_in = raw; z.avail_in = (uInt) n; z.next_out = c; z.avail_out = (uInt) cap;
    if (deflate (&z, Z_FINISH) != Z_STREAM_END)
      abort ();
    size_t cn = z.total_out;
    deflateEnd (&z);
    int damaged = it % 3 == 2;
    if (damaged) {
      for (int k = 1 + rand () % 4; k--;)
        c[(size_t) rand () % cn] ^= (uint8_t) (1 << rand () % 8);
      if (rand () % 4 == 0)
        cn = (size_t) rand () % cn;
    }
    SiSlice s[64];
    size_t ns = 0, at = 0;
    while (at < cn) {           /* odd rounds: in one piece */
      size_t k = ns == 63 || it % 2 ? cn - at : (size_t) rand () % (cn / 8 + 2);
      s[ns].off = at;
      s[ns].len = k < cn - at ? k : cn - at;
      at += s[ns++].len;
    }
    Out o = { malloc (n), 0, n, step };
    int ok = stream_inflate (&si, c, s, ns, step, take, &o) && o.n == n;
    int same = ok && !memcmp (o.b, raw, n);
    if (damaged && !ok)
      refused++;
    else if (same)
      good++;
    else if (bad++ < 5)
      printf ("round %d is wrong\n", it);
    free (raw); free (c); free (o.b);
  }
  free (si.out);
  printf ("%d equal, %d damaged ones refused, %d wrong\n", good, refused, bad);
  return bad != 0;
}

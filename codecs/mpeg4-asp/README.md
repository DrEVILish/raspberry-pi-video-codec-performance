# MPEG-4 Part 2 (ASP: DivX, Xvid) on the Raspberry Pi 4

**2160p on a Pi 4 (`cutepimpeg4dec`, `make tuned`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| MPEG-4 ASP | `cutepimpeg4dec` | - | 65-68 | - | 53-54 |

Reaches 2160p60 on the easy clip only (misses on Ritual). See [`common/zero-copy-ffmpeg-decoder/`](../../common/zero-copy-ffmpeg-decoder/) and [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

Measured at 1080p with the stock decoder (earlier measurement):
- FFmpeg's `avdec_mpeg4` (frame-threaded) plays 1080p60 MPEG-4 ASP (41 Mbit/s) and Xvid in AVI with B-frames, at
  about 75% of one core across its threads.

Not tested:
- **DivX "packed bitstream" AVIs** (old DivX 5 with B-frames packed into one AVI chunk). If one stutters, unpack it
  losslessly: `ffmpeg -i in.avi -c copy -bsf:v mpeg4_unpack_bframes out.avi`.

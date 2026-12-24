# Theora on the Raspberry Pi 4: frame-threaded `cutepitheoradec`

**2160p on a Pi 4 (`cutepitheoradec`, `make tuned`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| Theora | `cutepitheoradec` | - | 76-78 | - | 44 |

Reaches 2160p60 on the easy clip only (misses on Ritual). Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**Earlier 1080p measurements (synthetic clip, q 7, flat out):**

| 1080p Theora (q 7), flat out | Pi 4 fps | x86-64 PC fps (i9-12900H, 16 threads) |
|---|---|---|
| GStreamer `theoradec` (`libtheora`, one thread) | 68.9 | 570 |
| FFmpeg's Theora decoder, `ffmpeg` command line (frame threads) | **166** (2.4×) | not measured |
| `cutepitheoradec` (same decoder, as a GStreamer element) | not measured | **1612** (2.8×) |

- **Why:** gst-libav deliberately doesn't expose FFmpeg's Theora decoder, so stock GStreamer only has single-threaded `theoradec`. `cutepitheoradec` ([`common/zero-copy-ffmpeg-decoder/`](../../common/zero-copy-ffmpeg-decoder/)) wraps `libavcodec`'s frame-threaded `theora` decoder at `primary + 1` (257), so `playbin` / `decodebin` pick it automatically with **byte-identical** decoded output (`I420`, `Y42B`, `Y444`).
- **Fix:** cropped Theora pictures are no longer described as larger than their buffer.

## Install and use

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libavcodec-dev libavutil-dev
cd common/zero-copy-ffmpeg-decoder
make tuned && make check && make install      # or: sudo make install-system
gst-launch-1.0 playbin uri=file:///path/to/video.ogv
```

| Property | Default | Meaning |
|---|---|---|
| `n-threads` | 0 | FFmpeg frame threads (`0`: auto, up to 16) |

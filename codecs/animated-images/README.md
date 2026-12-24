# Animated GIF, APNG, animated WebP, AVIF sequences and JPEG XL animations in GStreamer, with alpha: cutepianimdec

One GStreamer decoder for the five animated image formats.

**2160p on a Pi 4 (`cutepianimdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Format | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| GIF | `cutepianimdec` | - | 63-64 | - | 20 |
| AVIF (synthetic clip) | `cutepianimdec` | - | 30 | - | - |
| APNG | `cutepianimdec` | (did not open when named `.png`) | 17 | - | 18 |
| WebP animated | `cutepianimdec` | 13.7 | 16.4 | 10.6 | 10.6 |
| JPEG XL | `cutepianimdec` | 3.4 | 3.5 | - | 3.4 |

Only GIF on the easy clip reaches 2160p60; the others do not. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**Earlier 1080p measurements (first version, synthetic clips, Raspberry Pi 4):** GStreamer 1.26 (Debian trixie, Raspberry Pi OS) plays
them slowly or not at all:

| Format | Stock GStreamer | `cutepianimdec`, 1080p on a Raspberry Pi 4 (first version) |
|---|---|---|
| Animated GIF | `avdec_gif`, one thread, ~33-35 fps | **87-92 fps** (106 with alpha): frames LZW-decoded in parallel, composited in order |
| Animated WebP | `webpdec` stills only; libwebp's `WebPAnimDecoder` 12 fps | **45.7 fps** (42.0 with alpha): libwebp demux API, frames in parallel |
| APNG | `pngdec` shows the first frame only (no APNG demuxer) | **58.9 fps** (50.5 with alpha), dispose/blend ops |
| AVIF (still and sequence `avis`) | `qtdemux` claims it and finds "no playable streams"; libavif alone decodes a sequence at 35.4 fps | **60.2 fps** (39.5 with alpha): own ISOBMFF parser, two frame-threaded dav1d instances, libavif YUV→RGB |
| JPEG XL (still and animated) | "Could not determine type of stream" | **plays**, with alpha (libjxl, its own threads) |

**How it works:**
- **Progressive streaming input:** decodes and pushes frames as chunks arrive (over `filesrc` or HTTP) before EOS for
  GIF, APNG, WebP, faststart AVIF, and JPEG XL, with each frame's own timestamp and duration.
- **Output:** straight-alpha `RGBA` (or zero-copy `I420` for opaque 8-bit AVIF sequences when downstream accepts it),
  one buffer per frame, from a pool.
- **Parallel formats (GIF, WebP, APNG):** every frame's compressed data is a complete image of its region (only
  compositing depends on earlier frames), so worker threads (default: one per CPU core, up to 16; override with
  `CUTEPI_ANIM_WORKERS`) decode frames ahead into a ring and one task composites them in order.
- **Size limits:** a canvas or frame above 32 megapixels (and a file above 512 MB) is refused with an error: the work buffers are sized from numbers in the file.
- **Few passes over the picture:** beside four decode workers the memory bus is the limit (one copy of a 1080p RGBA
  frame costs 5-14 ms), so on kept buffers only the changed part of a picture is redone (GIF, WebP, APNG), and soft
  transparency rounds exactly like libwebp / FFmpeg. APNG uses [`common/fast_png.h`](../../common/fast_png.h) (two
  rows unfiltered at once, faster streaming inflate), falling back to `libpng16`. GIF codes are read 8 bytes at a
  time and each LZW string is copied from where it already is in the output. Same pictures, byte for byte; in an
  earlier 1080p `testsrc2` round on a Pi 4, clips went from 60 to 99 fps (GIF), 75 to 125 (APNG) and 58 to 94 (WebP).
- **Sequential formats (AVIF, JPEG XL):** frames depend on earlier ones, so their libraries decode in order with
  their own threads. Both handle premultiplied alpha (unpremultiplied to straight-alpha RGBA) and react immediately
  to stop and seek. AVIF defaults to BT.601 when the file names no matrix (as libavif), and damaged or changing sizes
  no longer read past the picture.
- **Seeking:** TIME seeks (loops) restart the decode and skip to the frame shown at the target time.

**Correctness**, checked against the reference decoders:
- GIF and APNG against FFmpeg, including interlaced GIFs and APNG dispose/blend.
- WebP against libwebp's `WebPAnimDecoder`.
- AVIF sequences against libavif.
- JPEG XL against the libjxl conformance samples.

**Type finders:**
- Registers an APNG type finder at `primary + 20` (above GStreamer's PNG finder, so APNG files named `.png` are
  recognised as `video/x-apng`) and AVIF / JPEG XL type finders at `primary + 1`.
- The element registers at `primary + 1`, so `playbin` picks it.

**Runtime libraries, no `-dev` packages:**
- It `dlopen`s `libwebpdemux.so.2`/`libwebp.so.7`, `libavif.so.16` (+ `libdav1d.so.7`), `libjxl.so.0.11`
  (+ `libjxl_threads`) and `libpng16.so.16`.
- It builds against the headers vendored in `include/` (same versions as Debian trixie). Their licences are next to
  them.
- A format whose library is missing is not offered.

## Install

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
# runtime libraries the element loads (any missing one disables just that format):
sudo apt install libwebpdemux2 libwebp7 libavif16 libdav1d7 libjxl0.11 libpng16-16t64 gstreamer1.0-plugins-good
git clone https://github.com/DrEVILish/raspberry-pi-video-codec-performance.git
cd raspberry-pi-video-codec-performance/codecs/animated-images/frame-parallel-animated-decoder
make && make check && make install      # or: sudo make install-system
```

Remove: `make uninstall`. Turn off without removing: `export GST_PLUGIN_FEATURE_RANK=cutepianimdec:0`.

## Use and verify

```sh
gst-launch-1.0 playbin uri=file:///path/to/animation.webp       # .gif .png/.apng .webp .avif .jxl
# Make test files:
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=25 -t 4 -f gif test.gif
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=25 -t 4 -c:v libwebp -loop 0 test.webp
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=25 -t 4 -plays 0 -f apng test.apng
time gst-launch-1.0 filesrc location=test.webp ! cutepianimdec ! fakesink
```

**Alpha** stays straight (not premultiplied). Composite with a blend that expects straight alpha, as `kmssink`
planes and `compositor` do.

## Per-format notes

- [`../gif/`](../gif/)
- [`../apng/`](../apng/)
- [`../webp/`](../webp/)
- [`../avif/`](../avif/)
- [`../jpeg-xl/`](../jpeg-xl/)

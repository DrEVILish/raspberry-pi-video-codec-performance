# cutepiyuvpack: NEON/SIMD 10/12-bit & 4:2:2/4:4:4 packer and alpha-YUV/RGB to RGBA converter for GStreamer

Converts video formats in one multi-band (up to 4 threads) NEON / AVX2 / SSSE3 / SSE2 pass:
- **To `I420`:** `I420_10LE`, `I422_10LE`, `Y42B`, `Y444_10LE`, `Y444_12LE` (rounding, saturating shift-and-narrow on
  luma; chroma box-averaged, keeping the two fields separate on interlaced frames).
- **To `RGBA`:** `ARGB`, `BGRA`, `ABGR` (byte swizzle), `A420`, and `A444_10LE` / `A444_12LE` (ProRes 4444 with alpha).

Any other format passes through untouched, so it can sit in a pipeline unconditionally.

| Test on Raspberry Pi 4 | `videoconvert` | `cutepiyuvpack` |
|---|---|---|
| 2160p ProRes 4444 with alpha (`A444_10LE`/`A444_12LE` to `RGBA`, decode + convert, overclocked) | 5.0 fps | **13.7 fps** |
| 1080p 10-bit 4:2:2 frame to `I420` (one core, earlier measurement) | 20 ms | **2.35 ms** |

**Why:**
- **ProRes, DNxHR, H.264 High 10 and HEVC Main 10** decode in software to 10/12-bit and/or 4:2:2/4:4:4.
- **Display planes and `kmssink` on the Pi 4 take `I420`, but can't allocate 4:2:2 buffers.** `kmssink`'s pool fails to
  activate, so `videoconvert` falls back to RGB and runs at 0.8-14 fps.
- **With `cutepiyuvpack` first**, ProRes 422/HQ/LT/Proxy went from 0.3-1.4 fps to 37-54 fps, and DNxHR from 20-27 to
  60, on KMS planes (1080p tests).

**Behaviour and fixes:**
- Interlaced 4:2:2, 4:4:4 and `A420` frames keep the colours of the two fields separate instead of mixing them.
- Uses the display pool's real row length (enables `GST_BUFFER_POOL_OPTION_VIDEO_META`).
- Stop-and-play-again crash fixed (verified with [`tools/restart-test.c`](../../tools/restart-test.c)).

**Trade-off:** 4:2:2/4:4:4 → 4:2:0 reduces chroma resolution, and 10/12 → 8 bits drops the low bits (rounded, no
dither). That is the same as any 8-bit 4:2:0 display path.

## Install and use

```sh
cd common/yuv-pack-neon && make && make check && make install
gst-launch-1.0 filesrc location=prores.mov ! qtdemux ! cutepiproresdec ! cutepiyuvpack ! videoconvert ! kmssink
```

`videoconvert` after it passes `I420` or `RGBA` through untouched when the sink takes it.

## Verify

```sh
gst-launch-1.0 videotestsrc num-buffers=10 ! video/x-raw,format=I420_10LE ! cutepiyuvpack ! video/x-raw,format=I420 ! fakesink
gst-launch-1.0 videotestsrc num-buffers=10 ! video/x-raw,format=A444_12LE ! cutepiyuvpack ! video/x-raw,format=RGBA ! fakesink
```

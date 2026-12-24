# Animated WebP in GStreamer

**2160p on a Pi 4 (`cutepianimdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| WebP animated | `cutepianimdec` | 13.7 | 16.4 | 10.6 | 10.6 |

2160p60 is not reached. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

GStreamer's `webpdec` decodes WebP stills only, and FFmpeg 7.1 can't decode animated WebP (support arrived in 8.0). `cutepianimdec` uses libwebp's demux API to decode each frame's data independently on several threads (`WebPDecodeRGBAInto`), then composites in order. On kept buffers only the changed part of a picture is redone, and soft transparency rounds exactly like libwebp, matching `WebPAnimDecoder`'s output.

In earlier 1080p tests on a Pi 4 (first version), libwebp's `WebPAnimDecoder` decoded one frame at a time at 12 fps while `cutepianimdec` reached **45.7 fps** (42.0 with alpha; 55.7 / 69.7 fps on later synthetic clips).

**Plugin:** `cutepianimdec`, in [`../animated-images/`](../animated-images/) (install steps there). It handles GIF, APNG,
WebP, AVIF and JPEG XL with one element.

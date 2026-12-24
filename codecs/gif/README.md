# Animated GIF decoding in GStreamer on Raspberry Pi 4 / ARM

**2160p on a Pi 4 (`cutepianimdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| GIF | `cutepianimdec` | - | 63-64 | - | 20 |

Reaches 2160p60 on the easy clip only (misses on Ritual). Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

GStreamer decodes animated GIF with `avdec_gif` on one thread (earlier 1080p measurement on a Pi 4: about 33-35 fps, 24.5 ms a frame). GIF frames' LZW data are independent of each other (only compositing depends on earlier frames), so `cutepianimdec` decodes them on several threads with its own LZW decoder and composites them in order, redoing only the changed part of a picture on kept buffers. In earlier 1080p tests on the first version, it reached **87-92 fps** (106 for a GIF with transparency; 168 fps on a later synthetic clip). Disposal methods, transparency and interlaced GIFs are handled, and output matches FFmpeg's decoder.

**Plugin:** `cutepianimdec`, in [`../animated-images/`](../animated-images/) (install steps there). It handles GIF, APNG,
WebP, AVIF and JPEG XL with one element.

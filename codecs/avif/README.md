# AVIF images and AVIF sequences (avis) in GStreamer

**2160p on a Pi 4 (`cutepianimdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| AVIF (synthetic clip) | `cutepianimdec` | - | 30 | - | - |

2160p60 is not reached. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

GStreamer on Debian trixie has no AVIF decoder, and `qtdemux` claims AVIF files and then reports no playable streams. `cutepianimdec` registers an AVIF type finder and parses the ISOBMFF container itself (`ftyp avif/avis`, `moov` or `meta`). It decodes AV1 frames with **dav1d with frame threading** and outputs zero-copy `I420` for opaque 8-bit sequences when downstream accepts it, or converts YUV to straight-alpha `RGBA` with libavif. Premultiplied alpha is handled, files without a colour matrix default to BT.601 (as libavif), damaged or changing sizes no longer read past the picture, and stop and seek react at once. Output matches libavif's.

In an earlier 1080p measurement on a Pi 4, libavif alone ran dav1d one frame at a time (`max_frame_delay = 1`, about one core) at 35.4 fps, while `cutepianimdec` reached **60.2 fps** (39.5 with alpha, where colour and alpha each need a decode; about 2.4 cores).

**Plugin:** `cutepianimdec`, in [`../animated-images/`](../animated-images/) (install steps there). It handles GIF, APNG,
WebP, AVIF and JPEG XL with one element.

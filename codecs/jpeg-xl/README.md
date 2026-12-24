# JPEG XL (JXL) stills and animations in GStreamer, with alpha

**2160p on a Pi 4 (`cutepianimdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| JPEG XL | `cutepianimdec` | 3.4 | 3.5 | - | 3.4 |

Neither 2160p60 nor the 20× target is reached, and no route was found: all the time is inside `libjxl` (one 4K picture takes about 0.3 s on four cores). Running one decoder per picture gave 5-15% on some files and was 2.4× slower on others. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

GStreamer on Debian trixie has no JPEG XL element or type finder ("Could not determine type of stream"). `cutepianimdec` registers a JXL type finder (bare codestream and container) and decodes with libjxl (`libjxl.so.0.11`, loaded at run time) using libjxl's own thread runner, into straight-alpha RGBA at each frame's duration. Premultiplied alpha is handled (unpremultiplied to straight alpha), stop and seek react at once, and output was checked against the libjxl conformance samples.

**Plugin:** `cutepianimdec`, in [`../animated-images/`](../animated-images/) (install steps there). It handles GIF, APNG,
WebP, AVIF and JPEG XL with one element.

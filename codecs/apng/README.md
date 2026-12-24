# APNG (animated PNG) in GStreamer: all frames with alpha

**2160p on a Pi 4 (`cutepianimdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| APNG | `cutepianimdec` | (did not open when named `.png`) | 17 | - | 18 |

2160p60 is not reached. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md). (In an earlier 1080p synthetic-clip test on the first version, it decoded at 58.9 fps, or 50.5 with alpha.)

GStreamer has no APNG demuxer: `pngdec` shows the first frame and gst-libav exposes no `avdemux_apng`. `cutepianimdec` parses the `acTL`/`fcTL`/`fdAT` chunks, rebuilds each frame as a single PNG, decodes them in parallel ([`common/fast_png.h`](../../common/fast_png.h) unfilters two rows at once with a faster streaming inflate; `libpng16` handles the rest) and composites them in order with the APNG dispose and blend ops. On kept buffers only the changed part of a picture is redone, and soft transparency rounds exactly like FFmpeg. Output matches FFmpeg's. Its APNG type finder registers above GStreamer's PNG finder so APNG files named `.png` (as well as `.apng`) are recognised as `video/x-apng`.

**Plugin:** `cutepianimdec`, in [`../animated-images/`](../animated-images/) (install steps there). It handles GIF, APNG,
WebP, AVIF and JPEG XL with one element.

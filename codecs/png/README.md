# PNG video decoding on several cores: cutepipngvdec for GStreamer (PNG in MOV/MKV, with alpha)

**2160p on a Pi 4 (`cutepipngvdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| PNG video | `cutepipngvdec` | 20 | 26 | - | 22 |

2160p60 is not reached. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

"PNG video" is a MOV or MKV file whose frames are PNG images: a common lossless format with alpha for motion
graphics, screen recordings and overlays. GStreamer's `pngdec` decodes one frame at a time, 21-22 ms a 1080p RGBA
frame on a Pi 4. That's 45 fps flat out, and a 1080p60 PNG video can't play.

`cutepipngvdec` decodes frames on several workers and finishes them in order. In [`common/fast_png.h`](../../common/fast_png.h),
it uses a faster streaming inflate and unfilters two rows at once in the CPU cache; PNGs that path doesn't cover go
to `libpng16`:
- **Output:** straight-alpha RGBA. Every PNG colour type, palette transparency and 16-bit input give 8-bit RGBA.
- **Byte-identical** to `pngdec`.
- **Safety limit:** refuses pictures over 32 megapixels.

**Earlier 1080p RGBA measurement (synthetic clip, first version, Raspberry Pi 4, flat out):**

| 1080p RGBA PNG video, Raspberry Pi 4 (flat out) | fps |
|---|---|
| `pngdec` | 45.8 |
| `cutepipngvdec` | **145** |

- **Moving pictures only** (non-zero framerate): PNG stills keep `pngdec`.
- **No libpng headers needed:** `libpng16.so.16` is loaded at run time, and the element declares the few
  simplified-API types it uses itself, so `libpng-dev` isn't required (only the runtime `libpng16-16`).

| Property | Default | |
|---|---|---|
| `n-workers` | 0 | frames decoded in parallel (`0`: one per CPU core, up to 32) |

## Install

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
git clone https://github.com/DrEVILish/raspberry-pi-video-codec-performance.git
cd raspberry-pi-video-codec-performance/codecs/png/parallel-png-video-decoder
make            # builds libgstcutepipngvdec.so here
make check      # gst-inspect-1.0 cutepipngvdec: shows rank, pads, properties
make install    # for your user: ~/.local/share/gstreamer-1.0/plugins
# or, for every user and service on the machine:
sudo make install-system
```

Try it without installing: `GST_PLUGIN_PATH=$PWD gst-launch-1.0 ...` from this folder.
Remove: `make uninstall` (or `sudo make uninstall-system`). Turn it off without removing it:
`export GST_PLUGIN_FEATURE_RANK=cutepipngvdec:0`.

## Use and verify

```sh
ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 10 -c:v png -pix_fmt rgba test_png.mov
time gst-launch-1.0 filesrc location=test_png.mov ! qtdemux ! pngdec ! fakesink
time gst-launch-1.0 filesrc location=test_png.mov ! qtdemux ! cutepipngvdec ! fakesink
gst-launch-1.0 playbin uri=file://$PWD/test_png.mov     # autoplugged
```

**Displaying it:** PNG video is RGBA, 8 MB a 1080p frame (33 MB at 2160p). On a Pi 4, show it on a display plane with
per-pixel alpha (`kmssink`, ARGB8888 planes) rather than a GL compositor (see [`hardware/`](../../hardware/README.md#5-the-v3d-gpu-budget-video-belongs-on-display-planes)).

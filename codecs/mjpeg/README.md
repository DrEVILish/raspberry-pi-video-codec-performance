# Motion JPEG (MJPEG) decoding on several cores: cutepimjpegdec for GStreamer

Every Motion JPEG frame is a complete JPEG, but GStreamer's `jpegdec` (libjpeg-turbo) decodes one frame at a time.
`cutepimjpegdec` hands frames through a work-stealing queue to `n-workers` threads (default: one per CPU core, up to
32) and finishes them in order. Standard 4:2:0 (`I420`), 4:2:2 (`Y42B`), 4:4:4 (`Y444`), and grayscale (`GRAY8`)
frames decode directly with `libturbojpeg.so.0` (`dlopen` at run time) into pooled buffers with `GstVideoMeta`.
Unusual JPEGs, two-field interlaced frames (Avid/AVI1, decoded whole), or setups without `libturbojpeg.so.0` fall back
to a per-worker `jpegdec` called directly, so a damaged frame costs nothing extra. Output is **byte-identical** to
`jpegdec`.

**2160p on a Pi 4 (`cutepimjpegdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| Motion JPEG | `cutepimjpegdec` | - | 98-101 | - | 96-98 |

Reaches 2160p60 on both clips (decode only). Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**Earlier 1080p measurements (Pi 4, flat out, before the direct `libturbojpeg` path):**

| 1080p, Raspberry Pi 4 (flat out) | `jpegdec` | `cutepimjpegdec` |
|---|---|---|
| 4:2:0 | 115 fps (8.1 ms a frame) | **294 fps** |
| 4:2:2, high quality | 92 fps (10.3 ms) | **241 fps** |

- **Cameras and capture cards:** USB webcams and HDMI capture sticks deliver MJPEG. At 1080p60 a single `jpegdec`
  sits close to its limit, so a second stream can't play. `cutepimjpegdec` also reports latency for live sources.
- **Moving pictures only:** the sink caps need a non-zero framerate, so JPEG stills keep `jpegdec`.
- **Safety limit:** refuses pictures over 32 megapixels.
- **Rank** `primary + 1`: `decodebin`/`playbin` pick it automatically.

| Property | Default | |
|---|---|---|
| `n-workers` | 0 | parallel decode workers (`0`: auto, one per CPU, up to 32) |
| `max-in-flight` | 0 | maximum queued frames (`0`: `2 * workers`, up to 128; set `1` for lowest latency) |
| `accurate-idct` | false | use accurate ISLOW IDCT instead of IFAST matching `jpegdec` |

**Hardware note:** the Pi 4's hardware JPEG decoder (`v4l2jpegdec`, `/dev/video10` via the firmware) is unreliable
here: buffer-pool activation fails or stalls silently, so streams intermittently never preroll. Rank it out with
`GST_PLUGIN_FEATURE_RANK=v4l2jpegdec:0`, so that software (this element or `jpegdec`) is used.

## Install

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
git clone https://github.com/DrEVILish/raspberry-pi-video-codec-performance.git
cd raspberry-pi-video-codec-performance/codecs/mjpeg/parallel-mjpeg-decoder
make            # builds libgstcutepimjpegdec.so here
make check      # gst-inspect-1.0 cutepimjpegdec: shows rank, pads, properties
make install    # for your user: ~/.local/share/gstreamer-1.0/plugins
# or, for every user and service on the machine:
sudo make install-system
```

Try it without installing: `GST_PLUGIN_PATH=$PWD gst-launch-1.0 ...` from this folder.
Remove: `make uninstall` (or `sudo make uninstall-system`). Turn it off without removing it:
`export GST_PLUGIN_FEATURE_RANK=cutepimjpegdec:0`.

## Use

```sh
# A file: autoplugged
gst-launch-1.0 playbin uri=file:///path/to/mjpeg.mov
# A USB camera, 1080p MJPEG:
gst-launch-1.0 v4l2src device=/dev/video0 ! image/jpeg,width=1920,height=1080,framerate=30/1 ! jpegparse ! \
    cutepimjpegdec ! videoconvert ! autovideosink
```

## Verify

```sh
ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 10 -c:v mjpeg -q:v 3 -pix_fmt yuvj420p test.mov
time gst-launch-1.0 filesrc location=test.mov ! qtdemux ! jpegdec ! fakesink          # one core
time gst-launch-1.0 filesrc location=test.mov ! qtdemux ! cutepimjpegdec ! fakesink   # several
```

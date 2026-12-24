# AV1 on the Raspberry Pi 4: a GStreamer element for dav1d

The Pi 4 has no AV1 hardware, so AV1 is decoded in software. GStreamer on Debian trixie / Raspberry Pi OS offers
`av1dec` (libaom), which is slow on ARM. FFmpeg links dav1d, but gst-libav doesn't expose it (`avdec_libdav1d` is
absent) and the GStreamer dav1d plugin isn't packaged. `cutepidav1ddec` is a small GStreamer video decoder around
the system's **libdav1d** (`libdav1d.so.7`, loaded at run time against vendored 1.5.1 headers).

**2160p on a Pi 4 (`cutepidav1ddec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now | Third-party clip, now |
|---|---|---|---|---|---|---|
| AV1 8-bit | `cutepidav1ddec` | 42 | 44 | 24 | 25 | elecard CityHall 18.2 -> 19.2 |
| AV1 10-bit | `cutepidav1ddec` | - | 26 | 15.7 | 16.5 | jellyfish 40 Mbit/s 9.0 -> 15.6 |

The 45 fps target at 2160p is only about reached on the easy 8-bit clip (44 fps), and 2160p60 is not reached; time is
in dav1d's own decoding. At high bit rates, 10-bit is up to 1.8× faster than before (pooled aligned output buffers,
frame delay, no drain between frames). Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**Earlier 1080p60 measurement (synthetic clip, SVT-AV1 preset 12, CRF 35, Pi 4 at 650 MHz/2.0 GHz, flat out):**

| Decoder | fps |
|---|---|
| `av1dec` (libaom) | 32.1 |
| `cutepidav1ddec` (dav1d, 4 threads) | **76.4** |

**How it works:**
- **Threads and latency:** dav1d runs one thread per core with frame threading, does not drain between frames, and
  reports its latency to GStreamer.
- **Zero-copy:** input buffers are wrapped without copying (`dav1d_data_wrap`), and when downstream takes
  `GstVideoMeta`, dav1d decodes into pooled aligned `GstMemory` buffers handed straight downstream. dav1d keeps
  reading a picture while it is a reference, and downstream only reads too.
- **Outputs:** the stream's own layout: `I420`, `Y42B`, `Y444`, `GRAY8`, `GBR`, and their 10-bit and 12-bit forms
  (`I420_10LE`, `I422_10LE`, `Y444_10LE`, `I420_12LE`, `I422_12LE`, `Y444_12LE`, `GRAY10_LE16`, `GBR_10LE`,
  `GBR_12LE`). Film grain is applied.
- **Safety limit:** refuses pictures over 32 megapixels.
- **Rank** `primary + 1`: `playbin` picks it over `av1dec`.

| Property | Default | |
|---|---|---|
| `n-threads` | 0 | dav1d worker threads, 0 = one per core |
| `max-frame-delay` | 4–16 by CPU count (4 on a Pi 4) | frames decoded in parallel. `0` = dav1d's choice (2 on four cores, 16% slower at 1080p on a Pi 4), `1` = lowest latency, slowest |
| `zero-copy` | true | hand dav1d's buffers downstream when it takes video meta (false: copy every picture) |

## Install

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libdav1d7
git clone https://github.com/DrEVILish/raspberry-pi-video-codec-performance.git
cd raspberry-pi-video-codec-performance/codecs/av1/dav1d-decoder
make && make check && make install          # or: sudo make install-system
```

`libdav1d.so.7` must be installed (`libdav1d7`); no `libdav1d-dev` is needed. Remove: `make uninstall`.

## Use and verify

```sh
gst-launch-1.0 playbin uri=file:///path/to/av1.mkv               # .mkv .webm .mp4 (AV1)
ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 8 -c:v libsvtav1 -preset 12 -crf 35 av1.mkv
time gst-launch-1.0 filesrc location=av1.mkv ! matroskademux ! av1parse ! av1dec ! fakesink
time gst-launch-1.0 filesrc location=av1.mkv ! matroskademux ! av1parse ! cutepidav1ddec ! fakesink
```

**Two AV1 streams at once (earlier 1080p60 test):** 50.7 + 50.6 fps at 1080p60. One AV1 stream next to a hardware HEVC stream: 59.1 + 60.0.
The memory bus is the shared limit ([`hardware/`](../../hardware/README.md#9-the-memory-bus-is-the-shared-limit)).

The same dav1d (with frame threading) also decodes AVIF image sequences in [`../animated-images/`](../animated-images/).

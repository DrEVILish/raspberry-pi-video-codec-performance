# VP9 on the Raspberry Pi 4: decoder choice, two streams, alpha

**2160p on a Pi 4 (`cutepivp9dec`, `make tuned`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now | Third-party clip, now |
|---|---|---|---|---|---|---|
| VP9 | `cutepivp9dec` | - | 38 | - | 27 | elecard Ushaika 30 |

2160p60 is not reached. See [`common/zero-copy-ffmpeg-decoder/`](../../common/zero-copy-ffmpeg-decoder/) and [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**Earlier 1080p measurements (8 Mbit/s, libvpx realtime, Pi 4, flat out):**

| 1080p60 VP9 (8 Mbit/s, libvpx realtime), Pi 4, flat out | fps |
|---|---|
| `vp9dec` (libvpx), GStreamer's default | 97 |
| `avdec_vp9` (FFmpeg) | 92 |

- **Stock decoder choice at 1080p:** without `cutepivp9dec`, keep the default (`vp9dec`). Unlike VP8, it was slightly faster than `avdec_vp9` in that test.
- **Two VP9 1080p60 streams at once:** 53.7 + 53.7 fps (the memory bus is the limit). VP9 plus a hardware HEVC
  stream: 59.87 + 60.00.
- **VP9 with alpha (WebM)** decodes through `vp9alphadecodebin`: two VP9 decoders, colour and alpha, combined to
  A420.
  - **Speed:** 61 fps flat out as A420 at 1080p, but 50 fps once `videoconvert` turns it into RGBA on the CPU.
  - **Better:** a sink or compositor that takes A420 directly (`glcolorconvert` does, so the GPU converts), or convert
    with [`common/yuv-pack-neon/`](../../common/yuv-pack-neon/), or use
    [`common/system-dmabuf-upload/`](../../common/system-dmabuf-upload/)-style dma-heap buffers.

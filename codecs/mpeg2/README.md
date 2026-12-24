# MPEG-2 on the Raspberry Pi 4: software decode, 1080i deinterlacing, decoder choice

**2160p on a Pi 4 (`cutepimpeg2dec`, `make tuned`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| MPEG-2 | `cutepimpeg2dec` | - | 66-67 | - | 56-57 |

Reaches 2160p60 on the easy clip only (misses on Ritual). See [`common/zero-copy-ffmpeg-decoder/`](../../common/zero-copy-ffmpeg-decoder/) and [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md). Pictures still held inside `cutepimpeg2dec` are drained when the stream's format or aspect ratio changes (previously 3 frames were lost).

**1080p / 1080i notes (earlier measurements):**
- **Decoding is fine:** FFmpeg's `avdec_mpeg2video` decodes 1080p MPEG-2 (25 Mbit/s) comfortably. Two 1080p60
  MPEG-2 streams play at once at 60 + 60 fps on screen.
- **1080i (broadcast, DVD, HDV):** deinterlace with the NEON bob,
  [`common/bob-deinterlacer-neon/`](../../common/bob-deinterlacer-neon/). It's 2.1× GStreamer's `deinterlace`, and
  each field becomes a picture (1080i50 → 50p):
  `... ! cutepimpeg2dec ! cutepibob ! queue ! ...` (leave `tff` unset to follow the field order from caps or pictures, or set `tff=<true|false>` to override).
- **4:2:2 MPEG-2** (e.g. 50 Mbit/s broadcast) decodes to Y42B: pack it to I420 with
  [`common/yuv-pack-neon/`](../../common/yuv-pack-neon/) for display planes (keeps interlaced field colours separate).
- **Keep `cutepimpeg2dec` / `avdec_mpeg2video`:** if you install `gstreamer1.0-plugins-ugly` (for ASF/WMV, see [`../wmv/`](../wmv/)), it
  brings `mpeg2dec` (libmpeg2). It ranks below `avdec_mpeg2video` today. To be sure, pin
  `GST_PLUGIN_FEATURE_RANK=mpeg2dec:0`.

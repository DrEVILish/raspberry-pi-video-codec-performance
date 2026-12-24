# FFV1 on the Raspberry Pi 4: what limits it

**2160p on a Pi 4 (`cutepiffv1dec`, `make tuned`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| FFV1 | `cutepiffv1dec` | - | 15 | - | 8.4 |

2160p60 is not reached. See [`common/zero-copy-ffmpeg-decoder/`](../../common/zero-copy-ffmpeg-decoder/) and [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md). `cutepiffv1dec` also supports two additional 16-bit alpha formats (`A420_16LE`, `A422_16LE`).

**Tried and dropped:** keeping the bit reader in registers (+2%), a `clz` loop (-10%), and a branch-free state update (-9%).

**1080p notes (earlier measurements):**
- **1080p60 FFV1 4:2:0** plays: `avdec_ffv1` (4 frame threads at ~30% of a core each).
- **FFV1 with alpha (`yuva420p`, A420)** is decoder-bound:
  - **Decode:** 73.5 fps flat out standalone, 29 ms of CPU a frame over 4 threads.
  - **With `videoconvert` A420 → RGBA:** 57.6 fps, already under 60.
  - **Beside other work:** the decoder needs about 1.8 cores of pure decode for 60 fps, so it doesn't reach 60 fps
    while anything else runs.
- **What helps a bit:** take A420 without converting it on the CPU (a GPU path via `glcolorconvert`, which accepts
  A420) or convert with [`common/yuv-pack-neon/`](../../common/yuv-pack-neon/), and turn QoS off (FFV1 is intra-only, [`docs/intra-only-qos.md`](../../docs/intra-only-qos.md)).

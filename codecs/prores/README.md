# Apple ProRes on the Raspberry Pi 4: stop the QoS frame-drop spiral, pack 10/12-bit for display

**2160p on a Pi 4 (`cutepiproresdec`, `make tuned`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| ProRes 422 | `cutepiproresdec` | 31 | 38-39 | 27 | 36 |
| ProRes 422 HQ | `cutepiproresdec` | 25 | 33 | 20 | 31 |
| ProRes 4444 | `cutepiproresdec` | 15 | 21 | 12 | 18 |

Needs the tuned build of [`common/zero-copy-ffmpeg-decoder/`](../../common/zero-copy-ffmpeg-decoder/). 2160p60 is not reached. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**What changed in the tuned build (`ffmpeg/cutepi.patch`):** run, level and sign come from one table lookup instead of three bit-stream reads; each slice is assembled in a 4 KB in-cache buffer and copied out as rows; a NEON shortcut handles flat blocks; FFmpeg's buffers start on a 64-byte cache line (+22 to +52% on ProRes, pixels identical to the previous build on 14 clips on the Pi). Tried and dropped: `dc zva` cache-line clearing (27 vs 29 fps), target prefetching (slower), and 10-/11-bit tables (no better than 9-bit: they push coefficients out of L1 cache).

**1080p notes (earlier measurements):** FFmpeg's `avdec_prores` decodes ProRes (422 Proxy/LT/422/HQ, 4444/XQ) in software. On the Pi 4, ProRes LT and Proxy played at 1080p60 on KMS display planes in our tests.

**1. Turn QoS off on the ProRes decoder.**
- **The problem:** ProRes is intra-only, so every frame is decoded, and a late one can only be dropped *after*
  decoding. When the display sink reports lateness (QoS), `GstVideoDecoder` drops ahead, and the decoder, running at
  about real time, never catches up. A brief stall at the start of a clip turned into 3 shown frames a second for
  seconds.
- **The fix:** `g_object_set(decoder, "qos", FALSE, NULL)` when the decoder is created. Code and the list of
  affected decoders: [`docs/intra-only-qos.md`](../../docs/intra-only-qos.md).

**2. Pack 10-bit 4:2:2 to I420 (or 10/12-bit 4:4:4 alpha to RGBA) with NEON before a display plane.**
- **The problem:** `cutepiproresdec` / `avdec_prores` gives 10-bit 4:2:2 (`I422_10LE`) for ProRes 422, and
  `A444_10LE` / `A444_12LE` for ProRes 4444 with alpha. Pi 4 display planes (`kmssink`) can't allocate 4:2:2 buffers,
  so `videoconvert` falls back to RGB, at 0.3-1.4 fps at 1080p.
- **The fix:** [`common/yuv-pack-neon/`](../../common/yuv-pack-neon/) (`cutepiyuvpack`) packs 10-bit 4:2:2 to `I420`
  in 2.35 ms a 1080p frame (ProRes 422/HQ/LT/Proxy reached 37-54 fps on KMS planes at 1080p). For ProRes 4444 with
  alpha (`A444_10LE`/`A444_12LE` to `RGBA`), decode + convert runs at **13.7 fps** against **5.0 fps** with
  `videoconvert` at 2160p.

```sh
gst-launch-1.0 filesrc location=prores.mov ! qtdemux ! cutepiproresdec qos=false ! cutepiyuvpack ! videoconvert ! kmssink
```

ProRes 4444 (with alpha, 12-bit) is heavier and doesn't reach 60 fps at 1080p on a Pi 4.

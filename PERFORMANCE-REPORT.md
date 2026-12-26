# Performance Report

## 2160p60 on a Raspberry Pi 4 (24 December 2026)

### Method

- **Machine:** Raspberry Pi 4 (4 GB), ARM at 2.0 GHz (overclocked), CuTePi player service running idle.
- **Pipeline:** GStreamer decoder element into `fakevideosink sync=false`, 3840x2160, file in RAM, steady fps, two runs each (range shown).
- **Clips:**
  - **BBB:** Big Buck Bunny 2160p60 (animation, easy), encoded by us to each format from the real footage.
  - **Ritual:** Netflix RitualDance 2160p60 (live action, noisy, hard), encoded by us to each format from the real footage.
  - **Third-party:** clips as published.
- **Before:** this repo's plugins before this round of work (where a "before" was measured with the same clip). `-` = not measured.
- FFmpeg-based elements were tested with `make tuned` in [`common/zero-copy-ffmpeg-decoder/`](common/zero-copy-ffmpeg-decoder/).

### Measured results (2160p, Raspberry Pi 4)

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now | Third-party clip, now |
|---|---|---|---|---|---|---|
| HEVC (hardware) | `v4l2slh265dec` | - | - | - | - | jellyfish 40 Mbit/s 105, elecard TSU 97 |
| Motion JPEG | `cutepimjpegdec` | - | 98-101 | - | 96-98 | |
| Theora | `cutepitheoradec` | - | 76-78 | - | 44 | |
| WMV 8 | `cutepiwmv2dec` | - | 71 | - | 62-63 | |
| MPEG-4 ASP | `cutepimpeg4dec` | - | 65-68 | - | 53-54 | |
| MPEG-2 | `cutepimpeg2dec` | - | 66-67 | - | 56-57 | |
| Hap | `cutepihapdec` | 62 | 64-66 | - | 62-63 | |
| CineForm 4:2:2 | `cutepicfhddec` | 21 | 64 | 18 | 54 | |
| GIF | `cutepianimdec` | - | 63-64 | - | 20 | |
| VP8 | `cutepivp8dec` | - | 60 | - | 62-63 | |
| DNxHR HQ | `cutepidnxhddec` | 48-50 | 49-50 | 32 | 37-38 | |
| Hap Q | `cutepihapdec` | 41 | 45-47 | - | 43-45 | |
| AV1 8-bit | `cutepidav1ddec` | 42 | 44 | 24 | 25 | elecard CityHall 18.2 -> 19.2 |
| QuickTime Animation | `cutepiqtrledec` | 34 | 40-41 | - | 13 (22 MB a frame: 60 fps would need 1.3 GB/s) | |
| ProRes 422 | `cutepiproresdec` | 31 | 38-39 | 27 | 36 | |
| VP9 | `cutepivp9dec` | - | 38 | - | 27 | elecard Ushaika 30 |
| H.264 (software, 4K) | `cutepih264dec` (new) | - | - | - | - | jellyfish 40 Mbit/s 29.5 -> 37, elecard TheaterSquare 21.8 -> 26 (before = `avdec_h264`) |
| ProRes 422 HQ | `cutepiproresdec` | 25 | 33 | 20 | 31 | |
| AVIF (synthetic clip) | `cutepianimdec` | - | 30 | - | - | |
| AV1 10-bit | `cutepidav1ddec` | - | 26 | 15.7 | 16.5 | jellyfish 40 Mbit/s 9.0 -> 15.6 |
| PNG video | `cutepipngvdec` | 20 | 26 | - | 22 | |
| ProRes 4444 | `cutepiproresdec` | 15 | 21 | 12 | 18 | |
| APNG | `cutepianimdec` | (did not open when named `.png`) | 17 | - | 18 | |
| WebP animated | `cutepianimdec` | 13.7 | 16.4 | 10.6 | 10.6 | |
| FFV1 | `cutepiffv1dec` | - | 15 | - | 8.4 | |
| JPEG XL | `cutepianimdec` | 3.4 | 3.5 | - | 3.4 | |

**CineForm 1080p:** BBB 213-216 fps, Ritual 203-204 fps (decode only, real footage encoded with GoPro's SDK, 4:2:2 10-bit).

**ProRes 4444 with alpha (`cutepiyuvpack`):** converting `A444_10LE` / `A444_12LE` to `RGBA` runs at 13.7 fps (decode + convert) at 2160p, against 5.0 fps with `videoconvert`.

### Against the targets

- **2160p60 on both clips:** HEVC (hardware), Motion JPEG, WMV 8, VP8, Hap. On the easy clip only: Theora, MPEG-4 ASP, MPEG-2, CineForm, GIF. That is 5 (10 on easy footage) of 22 codec families; the goal of 75% (17) is **not met**.
- **CineForm 90 fps:** met at 1080p (over 200 fps), **not met** at 2160p (54-64 fps).
- **AV1 45 fps at 2160p:** only about reached on the easy 8-bit clip (44 fps), **not met** on Ritual (25 fps) or 10-bit (16.5-26 fps). Time is in dav1d's own decoding.
- **JPEG XL 20×:** **not reached** and no route found. All the time is inside libjxl (one 4K picture is about 0.3 s on four cores); one decoder per picture gave 5-15% on some files and was 2.4× slower on others.
- **H.264 2160p60 is impossible:** it needs 1.94 million macroblocks/s, and the hardware does about 0.8 million and takes at most 1920 pixels in either direction.

### Ten more formats (26 December 2026)

Measured 26 December 2026 on a Raspberry Pi 4 (4 GB, ARM 2.0 GHz, CuTePi idle), file in RAM, into `fakevideosink sync=false`, with
`make tuned`. "Stock" is what GStreamer picks on Raspberry Pi OS without this repo (one run); "now" is two runs, except where marked.

| Format | Element | Clip | Stock (fps) | Now (fps) |
|---|---|---|---|---|
| Resolume DXV (DXT1) | `cutepidxvdec` | 1080p / 2160p | does not play | 123-127 / 26-29 |
| Resolume DXV3 (DXT5, alpha) | `cutepidxvdec` | 1080p | does not play | 118-120 |
| NotchLC | `cutepinotchlcdec` | 1080p, alpha | does not play | 62-68 |
| Ut Video (MOV only) | `cutepiutvideodec` | 1080p / 2160p | does not play | 184-189 / 44-47 |
| MagicYUV | `cutepimagicyuvdec` | 1080p / 2160p | does not play | 166-171 / 39 |
| NewTek SpeedHQ | `cutepispeedhqdec` | 1080p / 2160p | 276 / 82 | 285-318 / 83-87 |
| HuffYUV | `cutepihuffyuvdec` | 1080p / 2160p | 93 / 25 | 98-107 / 28-30 |
| DV | `cutepidvdec` | 576p | 635 | 692-709 |
| DVCPRO HD | `cutepidvdec` | 1440x1080 | 143 | 152-155 |
| VC-1 | `cutepivc1dec` | 720p60, 13 Mbit/s | 134 | 161 |
| WMV 9 | `cutepiwmv3dec` | 640x384 | 323 | 429-433 |
| VVC / H.266 | `cutepivvcdec` | 720p / 1080p / 2160p | 46 / 21 / - | 65 / 30 / 7.9 (one run) |
| JPEG 2000 (RGB) | `cutepij2kdec` | 1080p / 2160p | 1.5 / - (`openjpegdec`) | 4.1 / 1.1 (one run) |
| Cinema DCP (12-bit XYZ) | `cutepij2kdec` | 2K / 4K | 1.5 / - (`openjpegdec`) | 3.7 / 1.2 (one run) |

- **2160p60:** only SpeedHQ reaches it. **JPEG 2000 and Cinema DCP are not playable on a Pi 4:** a DCP needs 24 fps.
  `openjpegdec` uses one thread by default; with `max-threads=4` it reaches 3.1 (2K DCP) and 2.8 (1080p RGB).
- **Clips:** our own encodes of Big Buck Bunny, except NotchLC, DXV3 (one picture repeated), VC-1 and WMV 9 (samples.ffmpeg.org,
  fate-suite.ffmpeg.org) and VVC (elecard.com). They are 24 to 60 frames long, except DV (120), VC-1 (300), WMV 9 (506) and VVC (600).

**Limits of the new formats:**
- **Ut Video in AVI and MKV does not play:** GStreamer's demuxers leave out the picture size. *Interlaced* Ut Video in MOV decodes
  wrongly, because `qtdemux` drops the flag that says so.
- **Old DXV files** (`DXDI`) are refused by `qtdemux` in the two samples we have. DXV3 files play.
- **VVC:** a stream that shows only 1280x720 of a coded 1920x1080 picture fails, in stock `avdec_h266` too.
- **Cinema DCP** comes out as 16-bit `RGBA64_LE` in Rec.709, with FFmpeg's colour conversion. Encrypted packages do not play.
- **DV and SpeedHQ:** on ARM, FFmpeg's own rounding differs from x86 by at most 1 step on 0.04% of the values measured. Ours equals the Pi's
  own FFmpeg.

**Checks:** 37 real samples decode byte for byte like FFmpeg. Of the 6 others, 3 DVCPRO HD files differ only by a crop stored in the file
(two of them checked with the crop off: equal), 1 is refused by FFmpeg too, 1 is damaged (equal to an unpatched FFmpeg 8.1.4), and the DCP
is within 0.4 of 65535 on average of the exact formula. 208 damaged files: no crash (two hangs, which `gst-launch-1.0` also has without our
elements). The smoke test passes 130 of 130 on the PC and 134 of 134 on the Pi 4 (including `cutepisysdmabuf`, WMV 8 in ASF, tuned FFmpeg 8.1.4, and `cutepicfhddec`).

**Tried and dropped (JPEG 2000):** the common case of the bit decoder without a call, and skipping empty 4x4 blocks: no gain.

### What changed in this round

- **ProRes and DNxHR (`common/zero-copy-ffmpeg-decoder/ffmpeg/cutepi.patch`):** run, level and sign come from one table lookup instead of three bit-stream reads; ProRes puts each slice together in a 4 KB buffer in the cache and copies it out as rows; a NEON shortcut handles flat blocks; FFmpeg's buffers start on a 64-byte cache line. ProRes gained +22 to +52%, DNxHR up to +18% (no gain on easy footage). On the PC the same lookup alone gives ProRes 1.7-1.9×, but the Pi waits for memory.
- **New `cutepih264dec`:** software H.264 without a frame copy, 19-28% faster than `avdec_h264` at 2160p. Accepts only what the Pi's hardware cannot (>1920 pixels in a direction, High 10, 4:2:2, 4:4:4), so 1080p stays in hardware.
- **CineForm:** own fast 4:2:2 decoder (`cfhd_fast.h`) tried first, GoPro's SDK for the rest, FFmpeg for what the SDK rejects. One worker per core; at most 4 SDK copies per process (more use up glibc's static TLS and GStreamer's `libav` plugin then cannot load); workers without a copy use the fast decoder only.
- **Hap / Hap Q:** texture rows are converted while decompressed; vector palettes for Hap Q. Limited by the memory bus now.
- **PNG and animated images:** two rows unfiltered at once and faster inflate in `common/fast_png.h`; APNG files named `.png` are now recognised; GIF/WebP/APNG redo only the changed part of a picture on kept buffers, and soft transparency rounds like libwebp / FFmpeg. AVIF and JPEG XL handle premultiplied alpha and react immediately to stop and seek; AVIF defaults to BT.601 when unnamed (as libavif), and damaged or changing sizes no longer read past the picture.
- **AV1 (`cutepidav1ddec`):** 10-bit up to 1.8× faster at high bit rates (output buffers, frame delay, no drain between frames); latency is reported.
- **Motion JPEG (`cutepimjpegdec`):** a damaged frame costs nothing extra; two-field frames are decoded whole.
- **Shared elements:** `cutepiyuvpack` adds `A444_10LE`/`A444_12LE` to `RGBA`, keeps interlaced 4:2:2/4:4:4/A420 field colours separate, uses the display pool's real row length, and fixes stop-and-play-again crashes; `cutepibob` fixes stop-and-play-again crashes, reads field order from pictures when caps omit it, handles odd-width YUY2, errors instead of freezing when DMA memory runs out, and no longer hangs on stop while the application holds pictures; `cutepisysdmabuf` no longer fails after 2 s on a paused pipeline with a long queue, no longer overwrites buffers used by a shallow copy, and always registers (erroring on start without `/dev/dma_heap/system`). All FFmpeg-based elements drain held pictures on format change (3 frames were lost), enforce a 32-megapixel limit, fix cropped Theora buffer sizing, and add two 16-bit alpha FFV1 formats.

### What was tried and did not help

- **ProRes:** clearing target cache lines with `dc zva` (slower: 27 vs. 29 fps); prefetching the target (slower); 10- and 11-bit lookup tables (no better than 9-bit: they push coefficients out of the L1 cache).
- **FFV1:** bit reader in registers (+2%), `clz` loop (-10%), branch-free state update (-9%).
- **JPEG XL:** one decoder per picture gave 5-15% on some files and was 2.4× slower on others.

### Known limits

- Clips are 2 s or less for the big formats; no 1-hour soak test.
- All timings are decode only, not on screen.
- The Pi is overclocked (ARM 2.0 GHz); at the stock 1.5/1.8 GHz expect lower.
- Not run: the kernel patches, direct HEVC on a display plane.
- Known issue: GoPro's CineForm SDK crashed on about 1 in 6600 randomly damaged RGB samples.

### Clip sources

- **Big Buck Bunny 2160p60:** https://download.blender.org/demo/movies/BBB/
- **Netflix RitualDance:** https://media.xiph.org/video/derf/
- **Elecard:** https://www.elecard.com/videos
- **Jellyfish:** https://repo.jellyfin.org/test-videos/
- **Native samples:** https://samples.ffmpeg.org/ and https://fate-suite.ffmpeg.org/
- **JPEG XL conformance:** https://github.com/libjxl/conformance

---

## Is there a 10× improvement in every codec? (x86-64 PC)

**Short answer: no — not for every codec.**

Only **PNG RGBA** reached 10× over GStreamer's stock decoder (`11.8×`). For **HAP, HAP Q, QuickTime Animation, ProRes 422 HQ, DNxHR 8-bit 4:2:2, and FFV1 alpha**, reaching 10× over stock while writing full decoded frames to RAM is ruled out by measured memory-write bandwidth on the test PC. For **MJPEG, AV1, and Theora**, bandwidth does not rule out 10× over stock, but 10× was neither achieved nor demonstrated. Reaching another 10× over our current plugins is ruled out by the same bandwidth ceiling for everything except **AV1, AVIF I420, and JPEG XL**, where no route to a further 10× was found.

> **Scope note:** Every measurement from here on was taken on an **x86_64 PC (Intel Core i9-12900H, 16 threads)**, before the Pi 4 work above. The PNG, APNG, HAP and Theora code has changed since.

---

## Test system, method, and memory-write ceiling

- **Host:** x86_64 PC (Intel Core i9-12900H, 16 threads).
- **Metric:** 1080p steady-state decode throughput in fps, median of 3 runs.
- **Bandwidth ceiling:** Measured memory write bandwidth on this PC is **36 GB/s**. Dividing 36 GB/s by each format's decoded 1080p frame size gives a practical upper bound for decoders that write full frames to RAM. It is a practical limit, not an absolute one: small buffers reused inside L3 cache could exceed it.

---

## Measured results (1080p, x86_64 PC, i9-12900H, 16 threads)

### Codecs with a stock GStreamer comparison

| Codec | Stock (fps) | Ours (fps) | Bandwidth ceiling (fps) | Status |
|---|---|---|---|---|
| **MJPEG 4:2:0** | 657 (`jpegdec`) | **4218** (6.4×) | 11574 | Implemented ([`cutepimjpegdec`](codecs/mjpeg/parallel-mjpeg-decoder/)) |
| **PNG RGBA** | 139 (`pngdec`) | **1639** (11.8×) | 4340 | Implemented ([`cutepipngvdec`](codecs/png/parallel-png-video-decoder/)) |
| **AV1** | 175 (`av1dec`) | **757** (4.3×) | 11574 | Implemented ([`cutepidav1ddec`](codecs/av1/dav1d-decoder/)) |
| **Theora** | 570 (`theoradec`) | **1612** (2.8×) | 11574 | Implemented, new ([`cutepitheoradec`](common/zero-copy-ffmpeg-decoder/)) |
| **HAP** | 634 (`avdec_hap`) | **1304** (2.1×) | 4340 (6.8× stock) | Implemented, new ([`cutepihapdec`](codecs/hap/parallel-hap-decoder/)) |
| **HAP Q** | 527 (`avdec_hap`) | **1239** (2.4×) | 4340 (8.2× stock) | Implemented, new ([`cutepihapdec`](codecs/hap/parallel-hap-decoder/)) |
| **QuickTime Animation ARGB** | 603 (`avdec_qtrle`) | **1357** (2.3×) | 4340 (7.2× stock) | Implemented, new ([`cutepiqtrledec`](codecs/qtrle/fast-qtrle-decoder/)) |
| **ProRes 422 HQ** | 641 (`avdec_prores`) | not measured | 4340 (6.8× stock) | [`cutepiproresdec`](common/zero-copy-ffmpeg-decoder/) added later |
| **DNxHR 8-bit 4:2:2** | 1086 (`avdec_dnxhd`) | not measured | 8681 (8.0× stock) | [`cutepidnxhddec`](common/zero-copy-ffmpeg-decoder/) added later |
| **FFV1 alpha** | 738 (`avdec_ffv1`) | not measured | 6944 (9.4× stock) | [`cutepiffv1dec`](common/zero-copy-ffmpeg-decoder/) added later |

### Our plugins only (no stock comparison)

All rows below are implemented in [`cutepianimdec`](codecs/animated-images/frame-parallel-animated-decoder/) and measured at 1080p on the same x86_64 PC (i9-12900H, 16 threads):

| Codec | Ours (fps) | Bandwidth ceiling (fps) |
|---|---|---|
| **GIF** | 1030 | 4340 |
| **APNG** | 1263 | 4340 |
| **WebP lossy** | 587 | 4340 |
| **WebP lossless** | 554 | 4340 |
| **AVIF sequence I420** | 906 | 11574 |
| **JPEG XL** | 68 | 4340 |

### What the numbers rule in and out

1. **10× over stock — achieved only for PNG RGBA (`11.8×`).**
2. **10× over stock — ruled out by RAM write bandwidth:** HAP (`6.8×` ceiling), HAP Q (`8.2×`), QuickTime Animation ARGB (`7.2×`), ProRes 422 HQ (`6.8×`), DNxHR 8-bit 4:2:2 (`8.0×`), and FFV1 alpha (`9.4×`) cannot reach 10× over stock on this PC while writing full frames to RAM.
3. **10× over stock — not ruled out, not achieved:** MJPEG 4:2:0 (`6.4×`), AV1 (`4.3×`), and Theora (`2.8×`) sit below the 11574 fps ceiling, so bandwidth does not rule out 10× over stock, but 10× was neither achieved nor demonstrated.
4. **Another 10× over our current plugins:** Ruled out by the same bandwidth ceiling for every codec except **AV1** (`757` vs. `11574`), **AVIF sequence I420** (`906` vs. `11574`), and **JPEG XL** (`68` vs. `4340`), where the ceiling does not rule it out, but no route to a further 10× was found.

---

## Leads outside full-frame CPU decoding

### 1. HAP as compressed GPU textures — *proposal only (not implemented)*

This is the biggest lead because it avoids writing full RGBA frames to RAM at all. HAP frames are already GPU block-compressed (DXT/BCn), so a GPU texture path can skip CPU expansion to RGBA and send **4–8× less data** to the GPU.

Single-core CPU time per 1080p frame on the x86_64 PC (i9-12900H):

| Variant | Stock (`avdec_hap`) | Ours (`cutepihapdec`) | Unpack + memory copy | Speedup vs. stock / ours |
|---|---|---|---|---|
| **HAP** | 2.6 ms | 0.73 ms | **0.16 ms** | ~16× / 4.5× |
| **HAP Alpha** | 3.5 ms | 1.33 ms | **0.29 ms** | ~12× / 4.6× |
| **HAP Q** | 8.8 ms | 2.03 ms | **0.30 ms** | ~29× / 6.8× |

**Caveats:**
- CPU side only — no real GPU upload or drawing was timed.
- Measured on synthetic clips on the x86_64 PC.
- Raspberry Pi 4 GPU driver support for these compressed texture formats is unconfirmed.
- Requires an OpenGL rendering path, and [`README.md`](README.md#pi-4-hardware-settings) records that OpenGL mixing of moving 1080p60 on the Pi 4 runs at ~16 fps.

### 2. JPEG 2000 — *setting only (no code)*

Ranking FFmpeg's decoder ahead of `openjpegdec` needs no plugin code:

```sh
GST_PLUGIN_FEATURE_RANK=avdec_jpeg2000:257
```

*(Measured with rank `300`; `257` uses the same `primary + 1` convention as [`codecs/vp8/README.md`](codecs/vp8/README.md).)*

Measured on the x86_64 PC (i9-12900H), lossless RGB 1080p:
- **16 threads:** `10.3` → **`74.8` steady fps** (`7.3×`); wall-clock including startup: `10.2` → `49.6` fps.
- **4 cores:** `10.3` → **`22.2` fps**.
- **Compatibility & quality:** Also plays 4:2:0 and 4:2:2 10-bit test clips on which the default `openjpegdec` errored. Lossless RGB, RGBA, gray, and 4:4:4 output is identical to `openjpegdec`; lossy RGB differs by at most 1 level in `0.054%` of values.
- **Warning — do not use as a blanket default:** `avdec_jpeg2000` **fails on `rgb48` and on 12-bit XYZ (used by cinema DCP)**.
- Not yet tested on a Raspberry Pi 4.

### 3. Animated JPEG XL frame parallelism — *prototype only (not in `cutepianimdec`)*

A standalone prototype runs several `libjxl` decoders in parallel, each taking every *N*th frame using `JxlDecoderSkipFrames`:

- **16 threads (x86_64 PC):** ~**98 fps** vs. `66` fps for the current plugin.
- **4 cores (x86_64 PC):** **57 fps** vs. `46` fps for the current plugin.
- **Correctness:** Identical output hash at 1, 4, and 16 threads.
- **Pi 4 result:** On the Raspberry Pi 4, running one decoder per picture gave 5-15% on some files and was 2.4× slower on others; all the time is inside `libjxl` (one 4K picture takes about 0.3 s on four cores).

This is a prototype only — not integrated into [`cutepianimdec`](codecs/animated-images/frame-parallel-animated-decoder/).

---

## Implementation status and verification

| Item | Status | Notes |
|---|---|---|
| [`cutepihapdec`](codecs/hap/parallel-hap-decoder/), [`cutepiqtrledec`](codecs/qtrle/fast-qtrle-decoder/), [`common/zero-copy-ffmpeg-decoder/`](common/zero-copy-ffmpeg-decoder/) (21 elements, including new `cutepih264dec`) | **Implemented** | Tested on a Pi 4 |
| Updated existing plugins (`cutepimjpegdec`, `cutepipngvdec`, `cutepianimdec`, `cutepidav1ddec`, `cutepicfhddec`, `cutepiqtmkvparse`, `cutepibob`, `cutepiyuvpack`, `cutepisysdmabuf`) | **Implemented** | Multi-core/SIMD/streaming and robustness updates, tested on a Pi 4 |
| `GST_PLUGIN_FEATURE_RANK=avdec_jpeg2000:257` | **Setting only** | No code; unsafe as a blanket default (`rgb48` and 12-bit XYZ fail) |
| Animated JPEG XL `JxlDecoderSkipFrames` worker pool | **Prototype only** | Not in `cutepianimdec`; on the Pi 4 gave 5-15% on some files and 2.4× slower on others |
| HAP compressed GPU texture path | **Proposal only** | Not implemented; CPU-side timing only |

**Correctness checks:**
- [`tools/smoke-test.sh`](tools/smoke-test.sh): **130 of 130 pass** on the PC and **134 of 134 pass** on the Pi 4 (with `make tuned`, CineForm SDK `-DNDEBUG`, `/dev/dma_heap/system`, and `asfdemux`); [`tools/ffmpeg-neon-test.c`](tools/ffmpeg-neon-test.c) passes **8 of 8** (0 differences across 1M random blocks per function on ARM64).
- [`tools/ffmpeg-neon-test.c`](tools/ffmpeg-neon-test.c): the NEON code equals FFmpeg's C on 1 million random blocks per function, on the Pi.
- ProRes / DNxHR tuned build: pixels identical to the previous build on 14 clips on the Pi.
- [`tools/restart-test.c`](tools/restart-test.c): stop and play again.
- Damaged files: `760 + 624 + 60 + 56` runs in this round, no crash. `gst-launch-1.0` itself sometimes hangs after a demuxer error (67 of 1500 runs without any of our elements).
- The PNG decompressor ([`common/stream_inflate.h`](common/stream_inflate.h)) gave the same result as `zlib` on 26,667 streams and on damaged ones.
- CineForm: frame counts, automatic selection and multi-stream behaviour are tested. Known issue: GoPro's SDK itself crashed on about 1 in 6600 randomly damaged RGB samples.

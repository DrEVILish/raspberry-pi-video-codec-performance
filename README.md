# Raspberry Pi 4 Video Codec Performance

**Standalone GStreamer plugins, firmware settings, and reproducible benchmarks that dramatically speed up video and animated-image decoding on a Raspberry Pi 4 (4 GB).**

Out of the box on Raspberry Pi OS, many video and animated-image formats decode too slowly for smooth playback, show only their first frame, or fail to open at all. This repository addresses that with:

- **Nine standalone GStreamer plugins** that either auto-plug into `playbin`/`decodebin` without changing your player, or slot explicitly into custom pipelines.
- **Pi 4 firmware and GStreamer settings**, including a clock-floor fix that raises stock-clock hardware H.264 decode from **54 to 90 fps**.
- **Measured benchmarks and bit-exact/PSNR picture-quality checks**, plus the optimisations we tested that did not pay off.

Built for [CuTePi](https://github.com/DrEVILish/CuTePi), a cue-based media player for the Pi 4, and packaged as standalone code any GStreamer application can use.

**Contents:** [Benchmarks](#benchmarks) · [Quickstart](#quickstart) · [Plugins](#plugins-and-elements) · [Hardware settings](#pi-4-hardware-settings) · [Picture quality](#picture-quality) · [Methodology & history](#methodology-and-benchmark-history) · [What to optimise next](#what-to-optimise-next) · [Repository layout](#repository-layout) · [FAQ](#faq) · [Contributing](#contributing) · [Licence](#licence)

---

## Benchmarks

Numbers are flat-out decode throughput in frames per second (fps) into `fakesink sync=false`. Smooth playback requires a decode rate comfortably above the clip's frame rate (typically 25, 30, or 60 fps). **Stock** is standard Raspberry Pi OS with GStreamer's default decoders; **With this repo** adds the plugins and settings here.

Unless noted, every row was measured on 12 November 2026 on the same Pi 4 (median of 3 alternating runs, one clip at a time, with a picture active on the display to reflect realistic memory bandwidth). See [Test system and method](#test-system-and-method).

### Formats sped up or made playable

| Format | Test clip | Stock | With this repo | Result |
|---|---|---|---|---|
| **Motion JPEG** | 1080p30, AVI | 57.5 fps (`v4l2jpegdec`) | **334 fps** | **5.8× faster** |
| **PNG video** (with alpha) | 1080p, MOV | 49.2 fps | **178 fps** | **3.6× faster** |
| **Animated GIF** | 1080p | 43.6 fps | **168 fps** | **3.9× faster** |
| Animated GIF (with alpha) | 1080p | 62.3 fps | **134 fps** | 2.1× faster |
| **AV1** | 1080p30, MKV | 33.3 fps | **108 fps** | **3.2× faster** |
| **VP8** | 720p30, WebM | 240 fps | **466 fps** | 1.9× faster (rank setting) |
| **GoPro CineForm** 4:2:2 | 1080p25, MOV | 21.1 fps | **81.4 fps** | **3.9× faster** |
| GoPro CineForm 4:2:2 | 4K (2160p25) | 1.4 fps | **23.0 fps** | 16× faster |
| GoPro CineForm RGB / RGBA 12-bit | 1080p25 | 11.5 / 8.5 fps | **50.5 / 41.5 fps** (alpha kept) | 4.4× / 4.9× faster |
| **APNG** (animated PNG) | 1080p | first frame only | **149 fps** (93 with alpha) | now plays |
| **Animated WebP** | 1080p | fails to play | **55.7 fps** (69.7 with alpha) | now plays |
| **AVIF animation** (`avis`) | 1080p | fails to play | **65.4 fps** (52.5 with alpha) | now plays |
| **JPEG XL** animation | — | fails to play | plays, with alpha | now plays |
| **HAP / HAP Alpha in MKV** | 1080p | fails to play | **95.6 / 84.3 fps** | now plays |
| **DNxHR in MKV** | 1080p HQ | fails to play | **145 fps** | now plays |
| **1080i deinterlacing** (after HW H.264) | 1080i25 | 59.6 pictures/s | **124 pictures/s** | 2.1× faster |
| **H.264 hardware decode** | 1080p | 53–54 fps | **90 fps** (98 overclocked) | 1.7× faster (firmware clock floor) |

*The 1080i deinterlacing and H.264 hardware decode rows come from earlier measurements on the same Pi because repeating them requires rebooting with different firmware settings (details in [`common/`](common/) and [`hardware/`](hardware/)).*

### Why the gains are so large

- **Frame parallelism:** Intra-only video and animated images (MJPEG, PNG video, CineForm, GIF, APNG, WebP) normally decode one frame at a time on one core. The plugins decode multiple frames in parallel and emit them in order.
- **Faster existing decoders:** AV1 switches from libaom (`av1dec`) to `libdav1d`; VP8 switches from `vp8dec` (libvpx) to `avdec_vp8` (FFmpeg) via a single rank override.
- **x86 SIMD ported to ARM NEON:** GoPro's CineForm SDK only targeted x86; this repo ports its SSE2/MMX paths to AArch64 NEON.
- **Missing GStreamer formats:** Adds animated WebP, APNG, AVIF sequences, JPEG XL animations, and Matroska `V_QUICKTIME` parsing for HAP, DNxHR, and QuickTime Animation.
- **Hardware clocks:** One `config.txt` change stops the Pi 4 firmware from idling the H.264/ISP/core blocks at half speed during hardware decode.

<details>
<summary><b>Formats that already play well on stock Raspberry Pi OS</b> (measured, nothing to change)</summary>

| Format | Test clip | Speed | Decoder |
|---|---|---|---|
| H.264 (hardware) | 1080p30 / 1080p60 / 720p50 | 81 / 80 / 200 fps\* | Pi hardware decoder |
| H.264 High 10 (10-bit) | 1080p30 | 73–78 fps | FFmpeg (software) |
| HEVC / H.265 (hardware) | 1080p30 / 1080p60 / 4K30 | 140 / 143 / 110 fps | Pi hardware decoder |
| HEVC Main 10 (hardware) | 1080p30 | 102–106 fps | Pi hardware decoder |
| VP9 | 1080p30 | 113–117 fps (65 with alpha) | libvpx |
| MPEG-2 | 1080i25 | 178 fps | FFmpeg |
| MPEG-4 Part 2 (DivX, Xvid) | 720p30 / 1080p | 401–414 / 200 fps | FFmpeg |
| Theora | 720p30 | 159 fps | libtheora |
| WMV 2 | 720p30 | 161–165 fps | FFmpeg ([needs one package](codecs/wmv/)) |
| Apple ProRes 422 / HQ / LT / Proxy | 1080p25 | 74–88 fps | FFmpeg |
| Apple ProRes 422 HQ | 4K (2160p25) | 21.5 fps | FFmpeg (too slow for 4K) |
| Apple ProRes 4444 / 4444 XQ | 1080p25 | 47 / 51–54 fps | FFmpeg |
| Avid DNxHR HQ (MOV) | 1080p25 | 142–146 fps | FFmpeg |
| HAP (MOV) | 1080p25 | 96 fps | FFmpeg |
| QuickTime Animation | 720p25 | 312 fps | FFmpeg |
| FFV1 | 1080p25 | 114–118 fps | FFmpeg |

\* These H.264 figures include one extra copy per frame caused by `fakesink`. Without it (`fakevideosink`), the Pi decodes 1080p at 99–103 fps (see [`codecs/h264/`](codecs/h264/)). Ranges reflect run-to-run variation.

</details>

---

## Quickstart

```sh
# 1. Install build tools and GStreamer headers (Raspberry Pi OS / Debian / Ubuntu)
sudo apt install build-essential pkg-config git ffmpeg \
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
    gstreamer1.0-plugins-good gstreamer1.0-libav

# 2. Clone the repository
git clone https://github.com/DrEVILish/raspberry-pi-video-codec-performance.git
cd raspberry-pi-video-codec-performance

# 3. Build and smoke-test the 8 standalone plugins (~1 minute on a Pi 4; installs nothing)
tools/smoke-test.sh

# 4. Install the plugins you want — for your user only (no sudo):
make -C codecs/mjpeg/parallel-mjpeg-decoder install
#    ...or system-wide (every user and service):
sudo make -C codecs/mjpeg/parallel-mjpeg-decoder install-system

# 5. Verify GStreamer sees the element
gst-inspect-1.0 cutepimjpegdec
```

### Usage notes

- **Smoke test coverage:** [`tools/smoke-test.sh`](tools/smoke-test.sh) builds every plugin except `cutepicfhddec`, generates small test clips with `ffmpeg`, checks frame counts and auto-plugging, verifies byte-for-byte GIF pixel equality against FFmpeg, and confirms a malformed `65535×65535` GIF is rejected cleanly without crashing (12/12 passing on a Pi 4).
- **Automatic vs. explicit pipelines:** The five decoders register at `primary + 1` (257) and `cutepiqtmkvparse` at `primary` (256), so `playbin` and `decodebin` select them automatically. The three `common/` elements register at `none` (0) and are placed explicitly in pipelines.
- **Test without installing:** `GST_PLUGIN_PATH=$PWD/codecs/mjpeg/parallel-mjpeg-decoder gst-launch-1.0 ...`
- **Disable without uninstalling:** `GST_PLUGIN_FEATURE_RANK=cutepimjpegdec:0`
- **CineForm:** Build and install the AArch64-ported SDK first with [`codecs/cineform/cineform-sdk-aarch64/build.sh`](codecs/cineform/cineform-sdk-aarch64/build.sh), then build [`codecs/cineform/gstreamer-element/`](codecs/cineform/gstreamer-element/). See [`codecs/cineform/`](codecs/cineform/).
- **Motion JPEG and `v4l2jpegdec`:** Stock Raspberry Pi OS registers the hardware JPEG decoder `v4l2jpegdec` at the same rank (`primary + 1`). In our tests it decoded at 57 fps and never signalled EOS. With `cutepimjpegdec` installed ours was chosen; to guarantee it, set `GST_PLUGIN_FEATURE_RANK=v4l2jpegdec:0`.
- **Firmware clock settings** are separate and require a reboot — see [`hardware/firmware-clocks/`](hardware/firmware-clocks/).

---

## Plugins and elements

Nine standalone GStreamer plugins live in this repository (six under [`codecs/`](codecs/), three shared utilities under [`common/`](common/)). Element names retain the `cutepi` prefix from CuTePi so pipelines stay identical across both projects.

| Element | What it does | Rank / use | Folder |
|---|---|---|---|
| `cutepimjpegdec` | Frame-parallel Motion JPEG decoder (1–4 `jpegdec` workers, default 3; moving video only; restarts a worker's pipeline after a 1 s drop timeout so stale frames cannot misalign) | `primary + 1` (auto) | [`codecs/mjpeg/parallel-mjpeg-decoder/`](codecs/mjpeg/parallel-mjpeg-decoder/) ([notes](codecs/mjpeg/)) |
| `cutepipngvdec` | Frame-parallel PNG video decoder for MOV/MKV via `libpng16` (1–4 workers, default 4; straight-alpha RGBA; 32 MP frame limit; moving video only) | `primary + 1` (auto) | [`codecs/png/parallel-png-video-decoder/`](codecs/png/parallel-png-video-decoder/) ([notes](codecs/png/)) |
| `cutepianimdec` | Animated GIF, APNG, WebP, AVIF (still and `avis` sequence), and JPEG XL decoder with straight-alpha RGBA; registers APNG/AVIF/JXL type finders; 32 MP / 512 MB safety limits | `primary + 1` (auto) | [`codecs/animated-images/frame-parallel-animated-decoder/`](codecs/animated-images/frame-parallel-animated-decoder/) ([notes](codecs/animated-images/)) |
| `cutepidav1ddec` | AV1 decoder wrapping system `libdav1d` (`max-frame-delay=4`, zero-copy output with `GstVideoMeta`, 8/10-bit) | `primary + 1` (auto) | [`codecs/av1/dav1d-decoder/`](codecs/av1/dav1d-decoder/) ([notes](codecs/av1/)) |
| `cutepicfhddec` | GoPro CineForm decoder using the AArch64-ported CineForm SDK (1–4 workers, default 3; per-element `dlmopen` isolation from a 4-copy process pool; YUY2/BGRA; FFmpeg fallback on rejected samples) | `primary + 1` (auto) | [`codecs/cineform/gstreamer-element/`](codecs/cineform/gstreamer-element/) ([SDK port & notes](codecs/cineform/)) |
| `cutepiqtmkvparse` | Matroska `V_QUICKTIME` track parser enabling HAP / HAP Alpha, DNxHR / DNxHD, and QuickTime Animation in MKV (`file://` URIs) | `primary` (auto) | [`codecs/hap/quicktime-in-matroska-parser/`](codecs/hap/quicktime-in-matroska-parser/) ([notes](codecs/hap/)) |
| `cutepibob` | NEON line-interpolated bob deinterlacer (1080i → 50p/60p, single cached read pass, follows stream field order automatically unless `tff` is set, optional CMA DMABuf output for I420) | `none` (explicit) | [`common/bob-deinterlacer-neon/`](common/bob-deinterlacer-neon/) |
| `cutepiyuvpack` | NEON 10-bit (`I420_10LE`, `I422_10LE`) and 8-bit 4:2:2 (`Y42B`) to 8-bit `I420` packer; passes other formats through untouched | `none` (explicit) | [`common/yuv-pack-neon/`](common/yuv-pack-neon/) |
| `cutepisysdmabuf` | Copies software-decoded `I420`/`NV12` into `/dev/dma_heap/system` for zero-copy V3D GPU import (`glupload`) without CMA or the ISP | `none` (explicit) | [`common/system-dmabuf-upload/`](common/system-dmabuf-upload/) |

### Build and runtime architecture

- **Single-file plugins:** Each plugin is one C file plus a short `Makefile` sharing rules from [`tools/plugin.mk`](tools/plugin.mk) (`make`, `make check`, `make install`, `sudo make install-system`, `make uninstall`).
- **No codec `-dev` packages required:** `cutepidav1ddec`, `cutepipngvdec`, and `cutepianimdec` load shared libraries at run time via `dlopen` using Debian trixie / Raspberry Pi OS sonames (`libdav1d.so.7`, `libpng16.so.16`, `libwebp.so.7`, `libwebpdemux.so.2`, `libavif.so.16`, `libjxl.so.0.11`, `libjxl_threads.so.0.11`). Headers for dav1d, libwebp, libavif, and libjxl are vendored; libpng's simplified API types are declared inline. A missing library disables only the format that needs it.
- **Portable C + NEON:** NEON paths run on AArch64 (and ARMv7 with NEON for `cutepiyuvpack`); every plugin also includes a portable C fallback and builds cleanly on x86-64.
- **Hardened against malformed input:** `cutepianimdec` and `cutepipngvdec` enforce 32-megapixel frame limits (plus a 512 MB file limit and strict ISOBMFF box/offset bounds checks in the AVIF parser) so damaged files error out instead of crashing or exhausting RAM.

---

## Pi 4 hardware settings

These matter more than any software optimisation. Full evidence, measurements, and caveats are in [`hardware/README.md`](hardware/README.md).

1. **Codec clock floor (biggest single win).** When the ARM is idle, the firmware drops the H.264 decoder, ISP, and VPU core to half speed (250/250/200 MHz), and hardware decoding does not wake the ARM. Adding `h264_freq_min=500`, `isp_freq_min=500`, and `core_freq_min=500` to `config.txt` raises 1080p H.264 decode from **54 to 90 fps** at stock clocks and voltage. See [`hardware/firmware-clocks/`](hardware/firmware-clocks/) (its install script preserves your original `config.txt.codec-perf-bak` and refuses to edit malformed marker blocks).
2. **Optional overclock.** Measured stable and bit-exact on the test Pi with active cooling: codec blocks, core, and V3D at 650 MHz, ARM at 2.0 GHz, +75 mV (`over_voltage_delta=75000`, no `force_turbo`). Decode rises from 90 → 98 fps; encode from 74 → 93 fps.
3. **ISP and H.264 share the VideoCore.** Running `v4l2convert` alongside hardware H.264 decode drops decode from 92 to 70–79 fps. Avoid ISP copies next to hardware decode.
4. **Uncached decoder memory.** V4L2 MMAP frames are write-combined (6.1 ms to read a 1080p frame on the CPU vs. 3.3 ms from cached memory). Read each frame once.
5. **Display planes over GL compositing.** GStreamer's OpenGL mixer cannot sustain moving 1080p60 video on the V3D (~16 fps). Put video on hardware display planes (`kmssink` or a DRM plane sink) and reserve the GPU for small overlays.
6. **System dma-heap for GPU-only frames.** The V3D samples non-contiguous `/dev/dma_heap/system` buffers in place with no CMA usage (`cutepisysdmabuf`). Display planes still require contiguous CMA memory.
7. **Kernel driver patches.** [`codecs/h264/bcm2835-codec-patches/`](codecs/h264/bcm2835-codec-patches/) adds clock requests, a non-decoder start-order fix, and `allow_cache_hints` to `bcm2835-codec`. **Compile-tested only; never loaded on hardware.**

---

## Picture quality

**Nothing we checked looks worse, and the one real loss we found (missing alpha in FFmpeg-encoded CineForm RGBA) is fixed.** Every frame of every test clip was compared against its reference decoder; **identical** means every visible pixel of every frame matches bit for bit. One open item is marked below.

| Comparison | Result |
|---|---|
| **Motion JPEG:** `cutepimjpegdec` vs. GStreamer `jpegdec` (3 clips, 750 frames) | **identical** |
| **PNG video:** `cutepipngvdec` vs. GStreamer `pngdec` (480 frames) | **identical** |
| **AV1:** `cutepidav1ddec` (dav1d) vs. GStreamer `av1dec` (libaom), 2 clips | **identical** |
| **Animated GIF:** vs. FFmpeg GIF decoder (3 files, 630 frames) | **identical** |
| **Animated GIF with alpha:** vs. FFmpeg, compared with alpha applied (200 frames) | **identical** |
| **APNG** (opaque and alpha): vs. FFmpeg | **identical** |
| **Animated WebP** (opaque and alpha): vs. libwebp's own decoder | **identical** |
| **JPEG XL:** vs. FFmpeg's libjxl decoder | **identical** |
| **AVIF animations** (opaque and alpha): vs. libavif's `avifdec` (sampled frames, x86-64) | **identical** (FFmpeg differs at 33–39 dB due to different YUV→RGB colour maths) |
| **VP8:** FFmpeg `avdec_vp8` (our rank setting) vs. `vp8dec` (libvpx) | **identical** |
| **HAP, HAP Alpha, DNxHR, ProRes, CineForm in MKV:** vs. same video in MOV | **identical** |
| **HEVC:** Pi hardware decoder vs. FFmpeg software decoder | **identical** |
| **CineForm 4:2:2:** ported GoPro SDK vs. FFmpeg CineForm decoder | 58 dB — two independent decoders; difference is invisible |
| **CineForm RGBA** (3 files): `cutepicfhddec` vs. FFmpeg | **Fixed** (previously dropped alpha on FFmpeg-encoded files): alpha identical or 60 dB, colour 58–62 dB |
| **CineForm RGB 12-bit:** our YUY2 output (for Pi display planes) vs. FFmpeg RGB | **Open:** 42 dB as YUV, 33 dB as RGB — squeezing RGB into 8-bit 4:2:2 YUV loses chroma detail (and RGB comparison may include a colour-matrix mismatch); decoding to RGB would avoid it |
| **1080i bob deinterlacer:** `cutepibob` vs. `deinterlace method=linear` (250 frames) | **identical** when field order matches (auto-detected from stream caps unless `tff` is set; test clip needs `tff=false`) |
| **10-bit to 8-bit packer:** `cutepiyuvpack` vs. `videoconvert` | 46–53 dB — minor rounding differences; invisible |
| **H.264:** Pi hardware decoder (raised clocks) vs. FFmpeg software decoder | 80 dB (77.9–81.8 per frame) — tiny rounding differences well below visibility; cause unknown (FFmpeg and GStreamer software decoders match exactly) |

*PSNR (Peak Signal-to-Noise Ratio, in dB): higher is closer. Above ~45 dB differences are not visible; 50–60 dB means a few pixels differ by a single step.*

---

## Methodology and benchmark history

### Test system and method

| Item | Details |
|---|---|
| Board | Raspberry Pi 4 Model B Rev 1.5, 4 GB, active cooling |
| OS & kernel | Raspberry Pi OS (Debian 13 trixie) 64-bit, kernel `6.18.50+rpt-rpi-v8` |
| Clocks | Codec (H.264, ISP, HEVC), core, and V3D 650 MHz; ARM 2.0 GHz; +75 mV (see [`hardware/`](hardware/)) unless stated |
| Software | GStreamer 1.26.2, FFmpeg 7.1.5, dav1d 1.5.1, libpng 1.6.48, libwebp 1.5.0, libavif 1.2.1, libjxl 0.11.2 |
| Throughput | `playbin` (video only) into `fakesink sync=false`; frames counted first to last; median of 3 alternating runs (stock vs. repo) |
| Test clips | CuTePi codec test set: FFmpeg `testsrc2` with frame counter, 5–16 s per clip |
| Quality | Per-frame MD5 of visible pixels against the reference decoder; FFmpeg PSNR where frames differ |

**What this repository does not claim:** Earlier "1080p60 on screen" verdicts from CuTePi's GPU compositor were withdrawn because that compositor was not drawing most layers when they were taken. Only flat-out decoder measurements and correctness checks are quoted here. Untested items are noted in each folder (notably, [`codecs/h264/bcm2835-codec-patches/`](codecs/h264/bcm2835-codec-patches/) is compile-tested only).

<details>
<summary><b>First round: original gains</b> (October/November 2026)</summary>

Measured at 650 MHz codec/core/3D and 2.0 GHz ARM, flat out into `fakesink`, on an earlier clip set. Correctness verified against reference decoders (byte-identical or ±1, as noted per folder).

| Codec / task | Before | After | How | Folder |
|---|---|---|---|---|
| **H.264 hardware decode, 1080p** | 53–54 fps | **90 fps** (98 overclocked) | ★ firmware clock floor for the codec block | [`hardware/`](hardware/), [`codecs/h264/`](codecs/h264/) |
| **H.264 hardware encode, 1080p 10 Mbit/s** | 41.7 fps | **74.4 fps** (93 overclocked) | ★ same firmware setting | [`hardware/`](hardware/) |
| **Deinterlacing 1080i** (HW H.264) | 59.6 pictures/s (`deinterlace method=linear`) | **124.3 pictures/s** | NEON bob deinterlacer, one pass, zero-copy input | [`common/bob-deinterlacer-neon/`](common/bob-deinterlacer-neon/) |
| **AV1 1080p60** | 32.1 fps (`av1dec`, libaom) | **76.4 fps** | GStreamer element for dav1d | [`codecs/av1/`](codecs/av1/) |
| **Motion JPEG 1080p 4:2:0** | 115 fps (`jpegdec`) | **294 fps** | frames decoded on several cores, in order | [`codecs/mjpeg/`](codecs/mjpeg/) |
| **Motion JPEG 1080p 4:2:2** | 92 fps | **241 fps** | same | [`codecs/mjpeg/`](codecs/mjpeg/) |
| **PNG video 1080p RGBA** (MOV/MKV) | 45.8 fps (`pngdec`) | **145 fps** | frames decoded on several cores by libpng | [`codecs/png/`](codecs/png/) |
| **Animated GIF 1080p** | ~33–35 fps (`avdec_gif`) | **87–92 fps** (106 with alpha) | frame-parallel LZW decode, in-order compositor | [`codecs/animated-images/`](codecs/animated-images/) |
| **Animated WebP 1080p** | unplayable (`webpdec`: stills only; `WebPAnimDecoder` 12 fps) | **45.7 fps** (42.0 with alpha) | libwebp demux API, frames in parallel | [`codecs/animated-images/`](codecs/animated-images/) |
| **APNG 1080p** | first frame only | **58.9 fps** (50.5 with alpha) | new decoder, libpng in parallel | [`codecs/apng/`](codecs/apng/) |
| **AVIF image sequences 1080p** | unplayable (libavif alone 35.4) | **60.2 fps** (39.5 with alpha) | custom ISOBMFF parser + frame-threaded dav1d | [`codecs/avif/`](codecs/avif/) |
| **JPEG XL animations** | unplayable | **plays, with alpha** | libjxl | [`codecs/jpeg-xl/`](codecs/jpeg-xl/) |
| **CineForm 1080p on ARM** | 19–23 fps (FFmpeg `cfhd`) | **82 / 92 / 98 fps** (2/3/4 decoders) | GoPro CineForm SDK ported to AArch64 (SSE2/MMX → NEON) | [`codecs/cineform/`](codecs/cineform/) |
| **10-bit & 4:2:2 to I420** (ProRes, DNxHR, 10-bit HEVC/H.264) | 20 ms/frame (`videoconvert`) | **2.35 ms/frame** | NEON packer | [`common/yuv-pack-neon/`](common/yuv-pack-neon/) |
| **VP8, two 1080p60 streams at once** | 6 + 6 fps (`vp8dec`, libvpx) | **56 + 56 fps** | rank FFmpeg's decoder first (one setting) | [`codecs/vp8/`](codecs/vp8/) |
| **HAP, DNxHR, QuickTime Animation in MKV** | "no decoder for video/x-unknown" | **plays** (identical to MOV) | parser for Matroska `V_QUICKTIME` tracks | [`codecs/hap/`](codecs/hap/) |
| **ProRes / DNxHR / HAP / MJPEG under load** | QoS spiral: 1–3 fps shown | **no spiral** | QoS off for intra-only decoders | [`codecs/prores/`](codecs/prores/), [`docs/intra-only-qos.md`](docs/intra-only-qos.md) |
| **Video thumbnails (ffmpeg)** | 6.2 s CPU (AV1), 6.4 s (H.264) | **0.4 s** | decode only the nearest keyframe | [`docs/background-work.md`](docs/background-work.md) |

★ = Pi 4 hardware optimisation (firmware/clock/memory/GPU specifics), collected in [`hardware/README.md`](hardware/README.md).

</details>

<details>
<summary><b>November 2026: animated images faster again</b> (Pi 4 and x86-64)</summary>

Synthetic FFmpeg `testsrc2` clips, 1080p30, 150 frames (alpha WebP: 90), best of 3 runs, flat out into `fakesink`. "Before" is `cutepianimdec` as first published. Output is byte-identical, seeks included.

| Clip, 1080p, Raspberry Pi 4 | Before | After | Change |
|---|---|---|---|
| Animated GIF | 60.5 fps | **99 fps** | +64% |
| APNG | 75 fps | **125 fps** | +67% |
| Animated WebP, opaque | 58 fps | **94 fps** | +62% |
| Animated WebP, with alpha | 38 fps | **44 fps** | +16% |

- **GIF:** LZW reads codes 8 bytes at a time and writes each string directly to its destination (improved again in round two).
- **WebP, APNG:** With four decode workers, memory bandwidth is the bottleneck (copying one 1080p RGBA frame takes 5–14 ms). Frames that replace their region decode straight into the output buffer, copying only pixels outside that region from the previous frame.
- **Seek fix:** Fixed a hang on flushing seeks while frames were actively decoding.

Same change on x86-64 (Debian 13 container, 2 cores of an Intel Core i5-12600K, 4 GB):

| Clip, 1080p, x86-64 | Before | After | Peak memory |
|---|---|---|---|
| Animated GIF | 160 fps | **309 fps** | 72 → 73 MB |
| APNG, opaque | 207 fps | **237 fps** | 146 → 176 MB |
| APNG, with alpha | 188 fps | **202 fps** | — |
| Animated WebP, opaque | 185 fps | **245 fps** | 126 → 124 MB |
| Animated WebP, with alpha | 190 fps | **200 fps** | 121 → 137 MB |
| Animated WebP, lossless | 186 fps | **217 fps** | — |

Peak memory grows by at most 30 MB because decoded-ahead frames can each hold an output buffer (up to 8 × 8 MB at 1080p).

</details>

<details>
<summary><b>November 2026, second round: every decoder CuTePi uses</b></summary>

Steady-state rate from first frame to last into `fakesink`, median of 5 alternating A/B runs with CuTePi showing a picture on the display. Byte-identical output on every clip.

| Decoder, clip | Before | After | Change | What changed |
|---|---|---|---|---|
| `cutepianimdec` GIF, 1080p30 `testsrc2` | 111 fps | **166 fps** | +50% | Copy each LZW string directly from earlier in the output instead of walking the prefix chain byte by byte |
| `cutepianimdec` GIF, CuTePi test image | 852 fps | **1250 fps** | +47% | Same |
| `cutepidav1ddec` AV1, 1080p60 (SVT-AV1 preset 11, CRF 35) | 115 fps | **133 fps** | +16% | Default `max-frame-delay=4` instead of dav1d's 2 on four cores |
| `cutepidav1ddec` AV1, CuTePi test clip 1080p30 | 110 fps | **128 fps** | +16% | Same |
| `cutepimjpegdec` MJPEG, CuTePi test clip (AVI 1080p30) | 322 fps | **360 fps** | +12% | Any free worker takes the next frame, up to 2 frames in flight per worker |
| `cutepimjpegdec` MJPEG 4:2:2 `-q:v 2`, 1080p60 | 281 fps | **307 fps** | +9% | Same |
| `cutepimjpegdec` MJPEG 4:2:0 `-q:v 3`, 1080p60 | 341 fps | **366 fps** | +7% | Same; 3 workers at 8.1 ms/frame top out at 370 fps |
| `cutepianimdec` AVIF sequence, 1080p30 | 74 fps | **81 fps** | +9% | dav1d `max_frame_delay=4`, as for AV1 |
| `cutepipngvdec` PNG RGBA in MOV, 1080p60 | 161 fps | **171 fps** | +6% (+11% in 2nd A/B) | Same work-stealing dispatch as MJPEG; now at libpng's 4-thread ceiling (174 fps) |
| `cutepianimdec` APNG / WebP / WebP alpha | 157 / 107 / 48 fps | 157 / 106 / 49 fps | 0% | Cores are already saturated inside libpng/zlib and libwebp |

</details>

<details>
<summary><b>Ideas tried that were not worth it</b></summary>

| Idea | Outcome |
|---|---|
| Skip PNG checksums (`PNG_IGNORE_ADLER32`, `png_set_crc_action`) | ~1% on 1 thread, within noise on 4: Debian's libpng is not built with `inflateValidate`, so the Adler-32 flag is a no-op |
| `libdeflate` instead of `zlib` for PNG | 72 vs. 46 fps on 1 thread, but **84 vs. 174 fps on 4**: inflating a whole frame at once saturates the memory bus |
| `-O3 -mcpu=cortex-a72` instead of `-O2` | No measurable change |
| NEON fast path in the WebP/APNG compositor | No gain for APNG; WebP dropped 58 → 50 fps (bottleneck is memory passes, not arithmetic) |
| Four MJPEG workers by default | 7–11% faster, but default of 3 leaves a core free for the rest of the system |
| CineForm: zero-fill, prefetch, `-mcpu=cortex-a72`, 4 decoders | No gain for 4:2:2 or 4K (memory-bound); RGBA gained 21% and RGB 12-bit 4% from converting rows as decoded and skipping a rounding-mode read |
| CineForm: dynamic dispatch with 2 frames in flight per worker | No change (82 fps): 1 decoder 44 fps, 2 → 72, 3 → 83, 4 → 78–85; memory bus is the limit |
| WebP alpha: branchless/division-free blend for clear or opaque pixels | No change: libwebp decode (57 ms CPU/frame) + blend (19 ms) already saturate all four cores |
| Faster bob deinterlacer or 10-bit packer | No end-to-end gain: bob runs at 145–152 pictures/s (2× hardware decode's 77 fps), and ProRes plays at 72 fps with or without the packer |

</details>

---

## What to optimise next

> **Note:** Nothing in this section is implemented yet.

### Findings from auditing stock GStreamer decoders on the Pi 4

- **ProRes 4K (2160p25)** is the only measured stock format that falls below real time (**19–20 fps** with ~3.1 of 4 cores busy) and is the only clear candidate for a new NEON decoder.
- **JPEG 2000 threading** is a one-property win: `openjpegdec` defaults to `max-threads=0` (**241 ms** per 1080p still) and drops to **113 ms** with `max-threads=4`.
- **Thread tuning on other video decoders** (`thread-type`, `max-threads`, `threads`) changed results by **≤ 5%**.
- **`playbin` overhead on DNxHR HQ:** 50 fps via `playbin` vs. 139 fps in a direct `qtdemux` pipeline.
- **Other stills** (per 1080p image, including ~48 ms process startup): JPEG XL 26 ms extra, BMP 66 ms, TIFF 95 ms, 4000×3000 JPEG 109 ms.

<details>
<summary><b>Full stock-decoder audit numbers</b> (<code>playbin</code>, <code>sync=false</code>)</summary>

| Format | Test clip | Stock speed | Notes |
|---|---|---|---|
| **ProRes 422 HQ** | 2160p25 | **19–20 fps** | **Below real time**; ~3.1 of 4 cores busy |
| ProRes 4444 alpha | 1080p25 | 44 fps | |
| ProRes 422 / 422 HQ / Proxy | 1080p25 / 1080p60 / — | 77 / 75 / 85 fps | |
| DNxHR HQ | 1080p25 | 50 fps (`playbin`) / 139 fps (direct `qtdemux`) | Large `playbin` overhead |
| VP9 | 1080p30 | 107–113 fps (68 with `threads=1`) | |
| FFV1 | 1080p25 | 115 fps | |
| Theora | 720p30 | 154 fps | |
| WMV2 | 720p30 | 166 fps | |
| MPEG-2 | 1080i25 | 171 fps | |
| VP8 | 720p30 | 228 fps | |
| QuickTime Animation | 720p25 | 272 fps | |
| MPEG-4 ASP | 720p30 | 378 fps | |

</details>

### Formats not covered yet (not yet benchmarked on the Pi)

| Format | Where you meet it | Opportunity |
|---|---|---|
| **NotchLC** | Media servers (Disguise, Notch) | **High:** intra-only, so parallel frame decode should help like MJPEG; FFmpeg's decoder is likely slow (est.) |
| **Resolume DXV3** | VJ software (Resolume) | **Medium-high:** same pattern as HAP; first verify GStreamer recognises the files |
| **JPEG 2000 / DCP** | Cinema packages at events | **Medium:** 2K DCP likely decodes in single-digit fps today (est.); parallel frames + faster colour conversion could make it playable |
| **HEIC / HEIF stills** | iPhone photos | **Medium:** no GStreamer decoder; tiles are HEVC, which the Pi has hardware for |
| **Image sequences** (DPX, EXR, TIFF) | Post-production | **Medium-low:** storage/memory-bound; read ahead and decode in parallel |
| **VVC / H.266** | Rare so far | **Medium-low:** two software decoders exist; measure and pick the faster |
| **Uncompressed** (v210, UYVY) | Capture and broadcast | **Low-medium:** needs a fast SSD; unpacking could reuse [`common/yuv-pack-neon/`](common/yuv-pack-neon/) |
| VC-1, MPEG-1, H.263, Cinepak, legacy formats | Old files | **Low:** light to decode; verify playback and document |
| Audio: AAC, MP3, Opus, FLAC, PCM, E-AC-3, DTS | Everywhere | **Low for speed** (a few percent of one core each); startup latency and channel mixing are worth checking |

Not worth starting yet: **AV2** (finalised in 2026, no fast decoder or real content yet), **EVC** (almost unused), **JPEG XS** (live broadcast format, not a file format).

---

## Repository layout

| Folder | Scope | Contents |
|---|---|---|
| [`hardware/`](hardware/) | Pi 4 hardware | ★ Firmware clock settings, overclock, VideoCore/ISP/V3D/memory findings |
| [`codecs/h264/`](codecs/h264/) | H.264 / AVC | ★ `bcm2835-codec` kernel patches, clock fix, 1080i deinterlacing, measurement pitfalls |
| [`codecs/hevc/`](codecs/hevc/) | H.265 / HEVC | ★ Hardware decoder clocks, SAND128 tiling, measured rates |
| [`codecs/mjpeg/`](codecs/mjpeg/), [`codecs/png/`](codecs/png/), [`codecs/av1/`](codecs/av1/), [`codecs/cineform/`](codecs/cineform/), [`codecs/hap/`](codecs/hap/) | Accelerated / added codecs | GStreamer plugins (`cutepimjpegdec`, `cutepipngvdec`, `cutepidav1ddec`, `cutepicfhddec` + ★ AArch64 SDK port, `cutepiqtmkvparse`) and notes |
| [`codecs/animated-images/`](codecs/animated-images/) | GIF, APNG, WebP, AVIF, JXL | `cutepianimdec` plugin; per-format notes in [`gif/`](codecs/gif/), [`apng/`](codecs/apng/), [`webp/`](codecs/webp/), [`avif/`](codecs/avif/), [`jpeg-xl/`](codecs/jpeg-xl/) |
| [`codecs/vp8/`](codecs/vp8/), [`codecs/wmv/`](codecs/wmv/), [`codecs/ac3/`](codecs/ac3/) | Config / rank fixes | VP8 rank override (9× for two streams), ASF/WMV packaging without hijacking AC-3/MPEG-2 |
| [`codecs/prores/`](codecs/prores/), [`codecs/dnxhr/`](codecs/dnxhr/), [`codecs/qtrle/`](codecs/qtrle/), [`codecs/ffv1/`](codecs/ffv1/) | Intermediate / lossless | Intra-only QoS fix, 10-bit packing, MKV support/bugs, alpha limits |
| [`codecs/mpeg2/`](codecs/mpeg2/), [`codecs/mpeg4-asp/`](codecs/mpeg4-asp/), [`codecs/vp9/`](codecs/vp9/), [`codecs/theora/`](codecs/theora/) | Measured software codecs | Decoder choice, 1080i/alpha limits, multi-stream notes |
| [`common/`](common/) | Shared elements | `cutepibob`, `cutepiyuvpack`, `cutepisysdmabuf` |
| [`docs/`](docs/) | Guides & upstream | [`intra-only-qos.md`](docs/intra-only-qos.md), [`background-work.md`](docs/background-work.md), [`pitfalls.md`](docs/pitfalls.md), [`upstream/`](docs/upstream/) |
| [`tools/`](tools/) | Build & test | [`plugin.mk`](tools/plugin.mk), [`smoke-test.sh`](tools/smoke-test.sh) |

---

## FAQ

**Why is hardware H.264 decoding slow on my Raspberry Pi 4?**
The firmware holds the H.264 block at 250 MHz unless the ARM is running at full speed, and `bcm2835-codec` never requests a higher clock. Add `h264_freq_min=500`, `isp_freq_min=500`, and `core_freq_min=500` to `config.txt` ([`hardware/firmware-clocks/`](hardware/firmware-clocks/)). 1080p decode rises from 54 to 90 fps.

**How do I deinterlace 1080i on a Raspberry Pi 4 in real time?**
GStreamer's `deinterlace` reads uncached hardware frames twice (~60 pictures/s). [`common/bob-deinterlacer-neon/`](common/bob-deinterlacer-neon/) (`cutepibob`) reads each row once and reaches 124 pictures/s, matching `deinterlace method=linear fields=all`. Left unset, it follows the stream's field order in caps; set `tff` to override.

**How do I play AV1 smoothly on a Raspberry Pi 4?**
Use dav1d instead of libaom: [`codecs/av1/`](codecs/av1/) (`cutepidav1ddec`) loads system `libdav1d.so.7` and decodes 1080p at 108 fps (3.2× GStreamer's default `av1dec`) with identical pictures.

**Why do animated WebP/APNG/AVIF files play slowly or show only the first frame in GStreamer?**
GStreamer 1.26's `webpdec` handles WebP stills only, and stock Raspberry Pi OS lacks APNG demuxing and AVIF-sequence/JPEG XL playback (FFmpeg 7.1 cannot decode animated WebP either). [`codecs/animated-images/`](codecs/animated-images/) (`cutepianimdec`) adds all five with alpha and frame-parallel decoding.

**Can ProRes, DNxHR, CineForm, or HAP play on a Raspberry Pi 4?**
Yes at 1080p in software: ProRes 422 decodes at 74–88 fps, DNxHR HQ at 142–146 fps, HAP at 96 fps, and CineForm at 81 fps with the ported SDK ([`codecs/cineform/`](codecs/cineform/)). 4K ProRes (21 fps) and 4K CineForm (23 fps) are too slow. HAP and DNxHR in MKV need [`codecs/hap/`](codecs/hap/). Disable QoS on intra-only decoders ([`docs/intra-only-qos.md`](docs/intra-only-qos.md)) so brief stalls do not trigger seconds of dropped frames.

**Is overclocking needed?**
No. The big H.264 jump (54 → 90 fps) comes from keeping the codec clocks at their *stock* maximum. The optional overclock adds roughly 9% more.

**Does any of this work on the Raspberry Pi 5?**
Yes for the GStreamer plugins (portable C with NEON paths). No for the firmware settings and kernel patches: the Pi 5 has no H.264 hardware decoder block and uses different clock names.

---

## Contributing

- Ready-to-file upstream bug reports (including an FFmpeg Matroska muxer bug and a GStreamer `matroskademux` `V_QUICKTIME` gap) live in [`docs/upstream/`](docs/upstream/).
- Measurements from other boards, OS releases, or clock settings are welcome via issues or pull requests. Please include the board model, clocks (`vcgencmd measure_clock`), OS/kernel version, and the exact command run.

---

## Licence

| Component | Licence | Details |
|---|---|---|
| Own GStreamer plugins, scripts, build files, and docs | **LGPL-2.1-or-later** | [`LICENSE`](LICENSE); every own source file carries an `SPDX-License-Identifier` line |
| CineForm AArch64 port files (`codecs/cineform/cineform-sdk-aarch64/`: `Makefile`, `build.sh`, `cfdec.cpp`, `cutepi_rand.c`, `compat/` wrappers, `mmx2neon.h`, `cutepi.patch`) | **MIT OR Apache-2.0** | Matches the GoPro CineForm SDK ([`LICENSE-MIT`](codecs/cineform/cineform-sdk-aarch64/LICENSE-MIT), [`LICENSE-APACHE`](codecs/cineform/cineform-sdk-aarch64/LICENSE-APACHE)); the SDK itself is cloned at build time and not stored in this repository |
| [`codecs/cineform/cineform-sdk-aarch64/compat/sse2neon.h`](codecs/cineform/cineform-sdk-aarch64/compat/sse2neon.h) | **MIT** | Stated in its own header |
| Kernel patches ([`codecs/h264/bcm2835-codec-patches/`](codecs/h264/bcm2835-codec-patches/)) | **GPL-2.0** | [`codecs/h264/bcm2835-codec-patches/LICENSE`](codecs/h264/bcm2835-codec-patches/LICENSE) |
| Vendored headers: dav1d | **BSD-2-Clause** | [`codecs/av1/dav1d-decoder/include/LICENSE.dav1d`](codecs/av1/dav1d-decoder/include/LICENSE.dav1d) |
| Vendored headers: libwebp | **BSD-3-Clause** | [`codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libwebp`](codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libwebp) |
| Vendored headers: libavif | **BSD-2-Clause** | [`codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libavif`](codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libavif) |
| Vendored headers: libjxl | **BSD-3-Clause** | [`codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libjxl`](codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libjxl) |

The plugins load external shared libraries (`libdav1d`, `libpng`, `libwebp`, `libavif`, `libjxl`, and `libcutepi-cfhd.so`) at run time (`dlopen` / `dlmopen`).

<sub>Keywords: Raspberry Pi 4 video decoding performance, Raspberry Pi hardware video acceleration, BCM2711, VideoCore VI, V3D, V4L2 M2M, bcm2835-codec, v4l2h264dec, h264_v4l2m2m, rpi-hevc-dec, config.txt h264_freq, isp_freq, core_freq, GStreamer plugin, gst-launch-1.0, playbin, decodebin, NEON SIMD, AArch64, ARM64, Cortex-A72, deinterlace 1080i, bob deinterlacer, Motion JPEG decoder, MJPEG multithreaded, PNG video, animated GIF, APNG, animated WebP, AVIF sequence, JPEG XL animation, AV1 dav1d GStreamer, VP8 VP9 libvpx, Theora, ProRes, DNxHR, DNxHD, CineForm SDK ARM port, sse2neon, HAP codec Matroska, QuickTime Animation qtrle, FFV1, WMV ASF, dma-buf, dma-heap, CMA, zero-copy EGLImage, kmssink, glvideomixer, QoS, frame dropping, video playback stutter Raspberry Pi, picture quality PSNR.</sub>

# Raspberry Pi 4 Video Codec Performance

**Standalone GStreamer plugins, firmware settings, and reproducible benchmarks for fast video and animated-image decoding on a Raspberry Pi 4 (4 GB).**

Out of the box on Raspberry Pi OS, many video and animated-image formats decode too slowly for smooth playback, show only their first frame, or fail to open at all. This repository fixes that with:

- **Twelve standalone GStreamer plugins (32 elements)** that auto-plug into `playbin`/`decodebin` without changing your player, plus three explicit utility elements for deinterlacing, pixel packing, and zero-copy GPU upload.
- **Pi 4 firmware and GStreamer settings**, including a `config.txt` clock-floor fix that lifts stock-clock hardware H.264 decode from **54 to 90 fps**.
- **Real-footage 1080p and 4K benchmarks, pixel-exact/PSNR quality checks, and dead ends** documented honestly—including what still hits the Pi 4's hardware and memory-bus limits (see [`PERFORMANCE-REPORT.md`](PERFORMANCE-REPORT.md) for the full breakdown and x86-64 ceiling analysis).

Built for [CuTePi](https://github.com/DrEVILish/CuTePi), a cue-based media player for the Pi 4, and packaged as standalone C plugins any GStreamer application can use.

**Contents:** [Benchmarks](#benchmarks) · [Performance report](PERFORMANCE-REPORT.md) · [Quickstart](#quickstart) · [Plugins](#plugins-and-elements) · [Hardware settings](#pi-4-hardware-settings) · [Picture quality](#picture-quality) · [Methodology & history](#methodology-and-benchmark-history) · [What's next](#whats-next) · [Repository layout](#repository-layout) · [FAQ](#faq) · [Contributing](#contributing) · [Licence](#licence)

---

## Benchmarks

All numbers are flat-out decode throughput in frames per second (fps) into a null video sink (`fakevideosink sync=false` for the 4K and December runs; `fakesink sync=false` for the earlier 1080p table). Smooth playback needs a decode rate comfortably above the clip's frame rate.

### 4K (2160p) on a Raspberry Pi 4

Measured December 2026 on a Raspberry Pi 4 (4 GB), ARM at 2.0 GHz, CuTePi player idle, files cached in RAM, into `fakevideosink sync=false` (two runs each, range shown). All FFmpeg-based elements use `make tuned` in [`common/zero-copy-ffmpeg-decoder/`](common/zero-copy-ffmpeg-decoder/).

- **BBB:** Big Buck Bunny 2160p60 (animation, clean/easy).
- **Ritual:** Netflix RitualDance 2160p60 (live action, noisy/hard).
- **Third-party clips:** Published Elecard and Jellyfin 4K test streams.

| Codec | Element | BBB (fps) | Ritual (fps) | Third-party 4K clip (fps) |
|---|---|---|---|---|
| **HEVC (hardware)** | `v4l2slh265dec` | — | — | 105 (Jellyfin 40 Mbit/s), 97 (Elecard TSU) |
| **Motion JPEG** | `cutepimjpegdec` | 98–101 | 96–98 | |
| **NewTek SpeedHQ** | `cutepispeedhqdec` | 83–87 | — | *(stock: 82)* |
| **Theora** | `cutepitheoradec` | 76–78 | 44 | |
| **WMV 8** | `cutepiwmv2dec` | 71 | 62–63 | |
| **MPEG-4 ASP** | `cutepimpeg4dec` | 65–68 | 53–54 | |
| **MPEG-2** | `cutepimpeg2dec` | 66–67 | 56–57 | |
| **HAP** | `cutepihapdec` | 64–66 | 62–63 | |
| **GoPro CineForm 4:2:2** | `cutepicfhddec` | 64 *(was 21)* | 54 *(was 18)* | |
| **Animated GIF** | `cutepianimdec` | 63–64 | 20 | |
| **VP8** | `cutepivp8dec` | 60 | 62–63 | |
| **DNxHR HQ** | `cutepidnxhddec` | 49–50 | 37–38 *(was 32)* | |
| **HAP Q** | `cutepihapdec` | 45–47 | 43–45 | |
| **Ut Video (MOV)** | `cutepiutvideodec` | 44–47 | — | *(stock: fails to play)* |
| **AV1 8-bit** | `cutepidav1ddec` | 44 | 25 | 19.2 (Elecard CityHall) |
| **QuickTime Animation** | `cutepiqtrledec` | 40–41 | 13 *(22 MB/frame)* | |
| **MagicYUV** | `cutepimagicyuvdec` | 39 | — | *(stock: fails to play)* |
| **ProRes 422** | `cutepiproresdec` | 38–39 *(was 31)* | 36 *(was 27)* | |
| **VP9** | `cutepivp9dec` | 38 | 27 | 30 (Elecard Ushaika) |
| **H.264 (software, 4K)** | `cutepih264dec` | — | — | 37 (Jellyfin 40 Mbit/s, stock `avdec_h264`: 29.5)<br>26 (Elecard TheaterSquare, stock: 21.8) |
| **ProRes 422 HQ** | `cutepiproresdec` | 33 *(was 25)* | 31 *(was 20)* | |
| **AVIF** *(synthetic clip)* | `cutepianimdec` | 30 | — | |
| **HuffYUV** | `cutepihuffyuvdec` | 28–30 | — | *(stock: 25)* |
| **Resolume DXV (DXT1)** | `cutepidxvdec` | 26–29 | — | *(stock: fails to play)* |
| **AV1 10-bit** | `cutepidav1ddec` | 26 | 16.5 | 15.6 (Jellyfin 40 Mbit/s, was 9.0) |
| **PNG video** | `cutepipngvdec` | 26 *(was 20)* | 22 | |
| **ProRes 4444** | `cutepiproresdec` | 21 *(was 15)* | 18 *(was 12)* | |
| **APNG** | `cutepianimdec` | 17 | 18 | |
| **Animated WebP** | `cutepianimdec` | 16.4 | 10.6 | |
| **FFV1** | `cutepiffv1dec` | 15 | 8.4 | |
| **VVC / H.266** | `cutepivvcdec` | — | — | 7.9 (Elecard 4K) |
| **JPEG XL** | `cutepianimdec` | 3.5 | 3.4 | |
| **Cinema DCP / JPEG 2000** | `cutepij2kdec` | 1.2 (4K DCP) / 1.1 (RGB) | — | *(2K DCP: 3.7 fps)* |

**What hits 4K60 on a Pi 4:** HEVC (hardware), Motion JPEG, NewTek SpeedHQ, WMV 8, VP8, and HAP sustain 60+ fps on both clean and noisy footage (SpeedHQ measured on BBB only). Theora, MPEG-4 ASP, MPEG-2, CineForm 4:2:2, and GIF reach 60+ fps on clean animation and drop below 60 on noisy live action.

**Hard hardware ceilings at 4K:**
- **H.264 4K60** is impossible on the Pi 4's video block (limited to 1920 px in either dimension and ~0.8M macroblocks/s vs. 1.94M needed). `cutepih264dec` handles >1080p and 10-bit/4:2:2/4:4:4 streams in software at 26–37 fps while leaving 1080p 8-bit in hardware.
- **JPEG XL (~3.5 fps)** and **Cinema DCP / JPEG 2000 (3.7 fps at 2K, 1.2 fps at 4K)** are CPU-bound inside entropy/wavelet decoding (`libjxl` and FFmpeg's J2K decoder) and are not real-time playable at cinema or 4K rates on a Pi 4.
- **Caveats:** These are decode-only numbers (no display scanout) on an overclocked Pi 4 (2.0 GHz ARM); expect lower throughput at stock 1.5/1.8 GHz clocks or under multi-cue memory pressure.

### Production, broadcast, and lossless formats at 1080p / SD (Pi 4)

Measured December 2026 on the same Pi 4 with `make tuned` (real Big Buck Bunny encodes, plus real NotchLC, DXV3, VC-1, WMV 9, and VVC streams from `samples.ffmpeg.org`, `fate-suite.ffmpeg.org`, and Elecard).

| Format | Element | Resolution | Stock (fps) | With this repo (fps) |
|---|---|---|---|---|
| **GoPro CineForm 4:2:2** | `cutepicfhddec` | 1080p (BBB / Ritual) | ~21 | **213–216 / 203–204** |
| **DV / DVCPRO HD** | `cutepidvdec` | 576p / 1440×1080 | 635 / 143 | **692–709 / 152–155** |
| **WMV 9** | `cutepiwmv3dec` | 640×384 | 323 | **429–433** |
| **NewTek SpeedHQ** | `cutepispeedhqdec` | 1080p | 276 | **285–318** |
| **Ut Video (MOV)** | `cutepiutvideodec` | 1080p | fails to play | **184–189** |
| **MagicYUV** | `cutepimagicyuvdec` | 1080p | fails to play | **166–171** |
| **VC-1** | `cutepivc1dec` | 720p60, 13 Mbit/s | 134 | **161** |
| **Resolume DXV (DXT1 / DXV3 DXT5)** | `cutepidxvdec` | 1080p | fails to play | **123–127 / 118–120** |
| **HuffYUV** | `cutepihuffyuvdec` | 1080p | 93 | **98–107** |
| **NotchLC** | `cutepinotchlcdec` | 1080p (alpha) | fails to play | **62–68** |
| **VVC / H.266** | `cutepivvcdec` | 720p / 1080p | 46 / 21 | **65 / 30** |
| **JPEG 2000 RGB / 2K Cinema DCP** | `cutepij2kdec` | 1080p / 2K XYZ | 1.5 *(3.1 w/ 4 threads)* | **4.1 / 3.7** |

### Core 1080p formats vs. stock Raspberry Pi OS

Measured 12 November 2026 on synthetic `testsrc2` clips (median of 3 alternating runs, with an active picture on the display).

| Format | Test clip | Stock | With this repo | Gain |
|---|---|---|---|---|
| **Motion JPEG** | 1080p30, AVI | 57.5 fps (`v4l2jpegdec`) | **334 fps** | **5.8×** |
| **PNG video** (with alpha) | 1080p, MOV | 49.2 fps | **178 fps** | **3.6×** |
| **Animated GIF** | 1080p | 43.6 fps | **168 fps** (134 alpha) | **3.9×** |
| **AV1** | 1080p30, MKV | 33.3 fps (`av1dec`) | **108 fps** | **3.2×** |
| **VP8** | 720p30, WebM | 240 fps (`vp8dec`) | **466 fps** | **1.9×** |
| **GoPro CineForm RGB / RGBA 12-bit** | 1080p25 | 11.5 / 8.5 fps | **50.5 / 41.5 fps** | **4.4× / 4.9×** |
| **APNG** | 1080p | first frame only | **149 fps** (93 alpha) | now plays |
| **Animated WebP** | 1080p | fails to play | **55.7 fps** (69.7 alpha) | now plays |
| **AVIF animation** (`avis`) | 1080p | fails to play | **65.4 fps** (52.5 alpha) | now plays |
| **JPEG XL animation** | — | fails to play | plays, with alpha | now plays |
| **HAP / HAP Alpha in MKV** | 1080p | fails to play | **95.6 / 84.3 fps** | now plays |
| **DNxHR in MKV** | 1080p HQ | fails to play | **145 fps** | now plays |
| **1080i deinterlacing** (after HW H.264) | 1080i25 | 59.6 pictures/s | **124 pictures/s** | **2.1×** |
| **H.264 hardware decode** | 1080p | 53–54 fps | **90 fps** (98 overclocked) | **1.7×** |

### Why these gains happen

- **Frame parallelism:** Intra-only video and animated images normally decode one frame at a time on a single core. Decoding several frames in parallel and emitting them in order uses all four Cortex-A72 cores.
- **Zero-copy buffers:** `gst-libav` (`avdec_*`) copies every decoded frame into a GStreamer buffer. At 4K on a Pi 4, that extra memory pass costs roughly a third of total throughput; wrapping FFmpeg's and dav1d's own reference-counted buffers via `GstVideoMeta` removes the copy.
- **Better decoders and NEON SIMD:** Swapping libaom for `libdav1d` (AV1), porting GoPro's CineForm SDK SSE2/MMX paths to AArch64 NEON, adding cache-friendly row-by-row decoders (`cfhd_fast.h`, `fast_png.h`, `stream_inflate.h`), and tuning FFmpeg's ARM64 paths (`make tuned`).
- **Missing GStreamer demuxing and format glue:** Adding animated WebP, APNG, AVIF sequences, JPEG XL, Matroska `V_QUICKTIME` parsing (HAP, DNxHR, QuickTime Animation), QuickTime FourCC mapping (NotchLC, DXV, Ut Video, MagicYUV, DVCPRO HD), and Cinema DCP 12-bit XYZ / DXV3 YCoCg colour conversion.
- **Hardware clocks:** Keeping the VideoCore H.264/ISP/core clocks at their stock 500 MHz ceiling instead of letting the firmware idle them at 250 MHz when the ARM is quiet.

<details>
<summary><b>Formats that already play well on stock Raspberry Pi OS</b></summary>

| Format | Test clip | Stock speed | Decoder |
|---|---|---|---|
| H.264 (hardware) | 1080p30 / 1080p60 / 720p50 | 81 / 80 / 200 fps\* | Pi hardware decoder |
| H.264 High 10 (10-bit) | 1080p30 | 73–78 fps | FFmpeg (software) |
| HEVC / H.265 (hardware) | 1080p30 / 1080p60 / 4K30 | 140 / 143 / 110 fps | Pi hardware decoder |
| HEVC Main 10 (hardware) | 1080p30 | 102–106 fps | Pi hardware decoder |
| VP9 | 1080p30 | 113–117 fps (65 alpha) | libvpx |
| MPEG-2 | 1080i25 | 178 fps | FFmpeg |
| MPEG-4 Part 2 (DivX, Xvid) | 720p30 / 1080p | 401–414 / 200 fps | FFmpeg |
| Theora | 720p30 | 159 fps | libtheora |
| WMV 2 | 720p30 | 161–165 fps | FFmpeg ([needs one package](codecs/wmv/)) |
| Apple ProRes 422 / HQ / LT / Proxy | 1080p25 | 74–88 fps | FFmpeg |
| Apple ProRes 4444 / 4444 XQ | 1080p25 | 47 / 51–54 fps | FFmpeg |
| Avid DNxHR HQ (MOV) | 1080p25 | 142–146 fps | FFmpeg |
| HAP (MOV) | 1080p25 | 96 fps | FFmpeg |
| QuickTime Animation | 720p25 | 312 fps | FFmpeg |
| FFV1 | 1080p25 | 114–118 fps | FFmpeg |

\* Includes one extra copy per frame caused by `fakesink`. Into `fakevideosink`, 1080p hardware H.264 reaches 99–103 fps (see [`codecs/h264/`](codecs/h264/)).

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

# 3. Build and smoke-test the standalone plugins (installs nothing)
tools/smoke-test.sh

# 4. Install any plugin — for your user only (no sudo):
make -C codecs/mjpeg/parallel-mjpeg-decoder install
#    ...or system-wide (every user and systemd service):
sudo make -C codecs/mjpeg/parallel-mjpeg-decoder install-system

# 5. Confirm GStreamer picked it up
gst-inspect-1.0 cutepimjpegdec
```

### Build & usage notes

- **Testing without installing:** `GST_PLUGIN_PATH=$PWD/codecs/mjpeg/parallel-mjpeg-decoder gst-launch-1.0 ...`
- **Temporarily disabling a plugin:** `GST_PLUGIN_FEATURE_RANK=cutepimjpegdec:0`
- **Automatic vs. explicit elements:** Decoders register at `primary + 1` (257) and `cutepiqtmkvparse` at `primary` (256), so `playbin`/`decodebin` pick them automatically. The three `common/` utility elements (`cutepibob`, `cutepiyuvpack`, `cutepisysdmabuf`) register at `none` (0) for explicit pipeline use.
- **Zero-copy FFmpeg plugin (21 decoders):** Install `libavcodec-dev libavutil-dev` and run `make` in [`common/zero-copy-ffmpeg-decoder/`](common/zero-copy-ffmpeg-decoder/). On a Pi 4, run `make tuned` instead—it builds a small private LGPL FFmpeg 8.1.4 with our ARM64/NEON patches in about 6 minutes.
- **GoPro CineForm:** Build and install the AArch64-ported SDK first with [`codecs/cineform/cineform-sdk-aarch64/build.sh`](codecs/cineform/cineform-sdk-aarch64/build.sh) (compiled with `-DNDEBUG`), then build [`codecs/cineform/gstreamer-element/`](codecs/cineform/gstreamer-element/).
- **Motion JPEG vs. `v4l2jpegdec`:** Stock Raspberry Pi OS registers `v4l2jpegdec` at `primary + 1`; in our tests it topped out at 57 fps and never signalled EOS. Set `GST_PLUGIN_FEATURE_RANK=v4l2jpegdec:0` to guarantee `cutepimjpegdec` is always chosen.
- **Firmware clock floor:** Requires editing `config.txt` and rebooting — see [`hardware/firmware-clocks/`](hardware/firmware-clocks/).
- **Test suite:** [`tools/smoke-test.sh`](tools/smoke-test.sh) verifies auto-plugging, frame counts, byte-for-byte pixel equality against reference decoders, colour/layout regressions, restart stability ([`tools/restart-test.c`](tools/restart-test.c)), HTTP streaming, and malformed-file rejection. It passes **130/130** on x86-64 and **134/134** on a Raspberry Pi 4 (including `cutepisysdmabuf`, WMV 8 in ASF, tuned FFmpeg 8.1.4, and `cutepicfhddec`). [`tools/ffmpeg-neon-test.c`](tools/ffmpeg-neon-test.c) also verifies all tuned FFmpeg NEON kernels against FFmpeg's C reference across 1 million random blocks per function on ARM64 (**8/8 OK, 0 differences**).

---

## Plugins and elements

Twelve standalone GStreamer plugins providing **32 elements** live in this tree. Element names keep the `cutepi` prefix from CuTePi so pipelines are identical between both projects.

| Element | What it does | Rank | Folder |
|---|---|---|---|
| `cutepimjpegdec` | Frame-parallel Motion JPEG decoder (up to 32 workers). Uses `libturbojpeg.so.0` into standard-layout pooled buffers with direct `jpegdec` fallback, decodes two-field frames whole, and enforces a 32 MP SOF limit. | `primary + 1` | [`codecs/mjpeg/parallel-mjpeg-decoder/`](codecs/mjpeg/parallel-mjpeg-decoder/) ([notes](codecs/mjpeg/)) |
| `cutepipngvdec` | Frame-parallel PNG video decoder for MOV/MKV with eager draining and latency reporting. Uses a cache-friendly streaming zlib + SIMD unfilter ([`common/fast_png.h`](common/fast_png.h)), falling back to `libpng16` for uncommon bit depths or interlacing. | `primary + 1` | [`codecs/png/parallel-png-video-decoder/`](codecs/png/parallel-png-video-decoder/) ([notes](codecs/png/)) |
| `cutepianimdec` | Progressive streaming decoder for animated GIF, APNG (including files named `.png`), WebP (animated & stills), AVIF (stills with orientation tags & `avis` sequences), and JPEG XL. Supports segment loops/out-points, early seeks, seek skip-ahead, and 32 MP / 512 MB safety limits. | `primary + 1` | [`codecs/animated-images/frame-parallel-animated-decoder/`](codecs/animated-images/frame-parallel-animated-decoder/) ([notes](codecs/animated-images/)) |
| `cutepidav1ddec` | Zero-copy AV1 decoder wrapping system `libdav1d` (8/10/12-bit, including 12-bit grey). Passes through static HDR metadata (`mastering-display-info`, `content-light-level`), reports exact `frame_delay` latency, and caps live picture RAM at 1 GB. | `primary + 1` | [`codecs/av1/dav1d-decoder/`](codecs/av1/dav1d-decoder/) ([notes](codecs/av1/)) |
| `cutepicfhddec` | Multi-threaded GoPro CineForm decoder: tries our fast 4:2:2 decoder (`cfhd_fast.h`) first, acquires GoPro's AArch64-ported SDK lazily for RGB/RGBA/interlaced, and falls back to FFmpeg per frame if needed. | `primary + 1` | [`codecs/cineform/gstreamer-element/`](codecs/cineform/gstreamer-element/) ([SDK & notes](codecs/cineform/)) |
| `cutepiqtmkvparse` | Matroska `V_QUICKTIME` track parser enabling HAP, DNxHR/DNxHD, and QuickTime Animation in MKV (`file://` including `Tracks`-at-end via `SeekHead`, and `http://`/`https://` via `libcurl`). Preserves PAR, colour metadata, and standard framerates. | `primary` | [`codecs/hap/quicktime-in-matroska-parser/`](codecs/hap/quicktime-in-matroska-parser/) ([notes](codecs/hap/)) |
| `cutepihapdec` | Frame-parallel SIMD HAP (`Hap1`), HAP Alpha (`Hap5`), and HAP Q (`HapY`) decoder (SSSE3/NEON, bit-identical to `avdec_hap`), converting texture rows while decompressing. | `primary + 1` | [`codecs/hap/parallel-hap-decoder/`](codecs/hap/parallel-hap-decoder/) ([notes](codecs/hap/)) |
| `cutepiqtrledec` | Copy-on-write, SIMD-accelerated QuickTime Animation (`qtrle`) decoder for 24-bit RGB and 32-bit ARGB. Updates only changed regions in place and negotiates `ARGB`, `RGBA`, or `BGRA` directly. | `primary + 1` | [`codecs/qtrle/fast-qtrle-decoder/`](codecs/qtrle/fast-qtrle-decoder/) ([notes](codecs/qtrle/)) |
| 21 FFmpeg decoders (`cutepivp8dec`, `cutepivp9dec`, `cutepimpeg2dec`, `cutepimpeg4dec`, `cutepih264dec`, `cutepiwmv2dec`, `cutepiwmv3dec`, `cutepivc1dec`, `cutepitheoradec`, `cutepidnxhddec`, `cutepiproresdec`, `cutepiffv1dec`, `cutepinotchlcdec`, `cutepidxvdec`, `cutepij2kdec`, `cutepiutvideodec`, `cutepimagicyuvdec`, `cutepispeedhqdec`, `cutepidvdec`, `cutepihuffyuvdec`, `cutepivvcdec`) | Multi-threaded, zero-copy FFmpeg decoders sharing one plugin. `cutepih264dec` handles only what Pi 4 hardware cannot (>1920 px, 10-bit, 4:2:2, 4:4:4). Converts Cinema DCP `XYZ12LE`, `RGB48LE`, `GBRAP16LE`, `YA8`/`YA16LE`, and DXV3 HQ `YCoCg`; `make tuned` links a faster private FFmpeg 8.1.4. | `primary + 1` | [`common/zero-copy-ffmpeg-decoder/`](common/zero-copy-ffmpeg-decoder/) |
| `cutepibob` | Multi-band NEON/AVX2/SSE2 line-interpolated bob deinterlacer (1080i → 50p/60p) reading uncached hardware frames in a single pass. Follows stream field order unless `tff` is set; optional CMA DMABuf output for `I420`. | `none` | [`common/bob-deinterlacer-neon/`](common/bob-deinterlacer-neon/) |
| `cutepiyuvpack` | Multi-band NEON/AVX2/SSSE3/SSE2 pixel packer: 10/12-bit & 4:2:2/4:4:4 YUV to `I420`, and `ARGB`/`BGRA`/`ABGR`/`A420`/`A444_10LE`/`A444_12LE` to `RGBA` (keeping interlaced fields separate). Passes other formats through unchanged. | `none` | [`common/yuv-pack-neon/`](common/yuv-pack-neon/) |
| `cutepisysdmabuf` | Copies software-decoded `I420`/`NV12` into `/dev/dma_heap/system` for zero-copy V3D GPU import (`glupload`) without touching CMA or the ISP. | `none` | [`common/system-dmabuf-upload/`](common/system-dmabuf-upload/) |

### Architecture notes

- **Minimal build dependencies:** Most plugins are a single C file using shared rules in [`tools/plugin.mk`](tools/plugin.mk) and load codec libraries dynamically at runtime (`dlopen`) against Debian trixie / Raspberry Pi OS sonames (`libdav1d.so.7`, `libpng16.so.16`, `libwebp.so.7`, `libwebpdemux.so.2`, `libavif.so.16`, `libjxl.so.0.11`, plus optional `libturbojpeg.so.0` and `libcurl.so.4`). Missing optional libraries cleanly disable only the affected format. Only `cutepiffdec` (system build) and `cutepicfhddec` need codec headers at build time.
- **Portable SIMD:** AArch64 NEON paths run on the Pi 4 (plus ARMv7 NEON in `cutepiyuvpack` and `cutepiqtrledec`); x86-64 gets runtime-dispatched SSE2/SSSE3/AVX2 paths, and every plugin has a plain C fallback.
- **Hardened against malformed files:** Decoders enforce a 32-megapixel frame cap (plus a 512 MB file cap in `cutepianimdec`, a 1 GB live-buffer cap in `cutepidav1ddec`, per-decode wavelet scratch in `cutepij2kdec`, and `-DNDEBUG` on GoPro's CineForm SDK). Fuzzing across thousands of damaged and truncated files produced no crashes in our decoders.

---

## Pi 4 hardware settings

Hardware and firmware tuning matters more than any software optimisation on the Pi 4. Full measurements and caveats live in [`hardware/README.md`](hardware/README.md).

1. **Codec clock floor (biggest single win):** When the ARM is idle, the Pi 4 firmware drops the H.264 decoder, ISP, and VPU core to half speed (250/250/200 MHz), and hardware decoding never wakes the ARM. Adding `h264_freq_min=500`, `isp_freq_min=500`, and `core_freq_min=500` to `config.txt` lifts 1080p H.264 decode from **54 to 90 fps** at stock clocks and voltage. See [`hardware/firmware-clocks/`](hardware/firmware-clocks/).
2. **Optional overclock:** Stable and bit-exact on our actively cooled Pi 4: codec blocks, core, and V3D at 650 MHz, ARM at 2.0 GHz, +75 mV (`over_voltage_delta=75000`, no `force_turbo`). Hardware H.264 decode rises from 90 → 98 fps; encode from 74 → 93 fps.
3. **Avoid ISP copies alongside hardware decode:** The ISP and H.264 decoder share VideoCore bandwidth; running `v4l2convert` next to hardware H.264 decode drops throughput from 92 to 70–79 fps.
4. **Read uncached decoder buffers once:** V4L2 MMAP buffers are write-combined (6.1 ms/frame CPU read at 1080p vs. 3.3 ms cached). Any CPU filter after hardware decode should touch each byte once.
5. **Use DRM display planes, not OpenGL compositing:** GStreamer's GL mixer cannot sustain moving 1080p60 on V3D (~16 fps). Put video on hardware display planes (`kmssink` or an atomic DRM plane sink) and reserve V3D for small overlays.
6. **System dma-heap for GPU-only frames:** V3D can sample non-contiguous `/dev/dma_heap/system` buffers directly (`cutepisysdmabuf`) without spending CMA memory. Display planes still require contiguous CMA.
7. **Kernel driver patches:** [`codecs/h264/bcm2835-codec-patches/`](codecs/h264/bcm2835-codec-patches/) adds clock requests, a start-order fix, and `allow_cache_hints` to `bcm2835-codec`. **Compile-tested only; never loaded on hardware.**

---

## Picture quality

Every decoder was verified frame-by-frame against its reference decoder. **Identical** means every visible pixel of every frame matches bit-for-bit.

| Comparison | Result |
|---|---|
| **Motion JPEG:** `cutepimjpegdec` vs. `jpegdec` (3 clips, 750 frames, incl. 1080p/320×180 layout) | **identical** (when requesting `I420`; preserves `Y42B`/`Y444` natively when downstream accepts it) |
| **PNG video:** `cutepipngvdec` vs. `pngdec` (480 frames, 8-bit) | **identical** |
| **AV1:** `cutepidav1ddec` (dav1d) vs. `av1dec` (libaom) | **identical** |
| **Animated GIF & APNG** (opaque & soft alpha): vs. FFmpeg (8-bit) | **identical** |
| **Animated WebP** (opaque & alpha): vs. libwebp's own decoder | **identical** |
| **JPEG XL:** vs. FFmpeg's libjxl decoder | **identical** |
| **AVIF sequences** (opaque & alpha): vs. libavif's `avifdec` | **identical** |
| **FFmpeg-based codecs** (VP8, VP9, MPEG-1/2, MPEG-4, H.264, WMV 8/9, VC-1, Theora, ProRes, DNxHR, FFV1, NotchLC, DXV, Ut Video, MagicYUV, SpeedHQ, DV/DVCPRO, HuffYUV, VVC, JPEG 2000) | **identical** to FFmpeg's reference C/SIMD decode (10-bit DNxHR highlight wrap fixed via `av_clip_int16`; DXV3 HQ `YCoCg` converted to `RGBA`; Cinema DCP 12-bit `XYZ` mapped to 16-bit `RGBA64_LE`) |
| **HAP / HAP Alpha / HAP Q & QuickTime Animation:** `cutepihapdec`, `cutepiqtrledec` vs. `avdec_hap`, `avdec_qtrle` | **identical** |
| **HEVC:** Pi 4 hardware decoder vs. FFmpeg software decoder | **identical** |
| **1080i bob deinterlacer:** `cutepibob` vs. `deinterlace method=linear` (250 frames) | **identical** when field order matches |
| **CineForm 4:2:2 & RGBA:** `cutepicfhddec` vs. FFmpeg | **58–62 dB** (alpha identical or 60 dB — two independent decoders, visually indistinguishable) |
| **CineForm RGB 12-bit:** YUY2 output vs. FFmpeg RGB | **Open (42 dB YUV / 33 dB RGB):** converting RGB to 8-bit 4:2:2 YUY2 drops chroma detail; decoding directly to RGB would avoid it |
| **10-bit to 8-bit packer:** `cutepiyuvpack` vs. `videoconvert` | **46–53 dB** (minor rounding differences, visually indistinguishable) |
| **H.264 hardware decode:** Pi 4 V4L2 vs. FFmpeg software | **80 dB** (77.9–81.8 per frame, well below visibility) |

*PSNR above ~45 dB is visually indistinguishable; 50–60 dB typically means a handful of pixels differ by ±1.*

---

## Methodology and benchmark history

### Test system

| Item | Details |
|---|---|
| Board | Raspberry Pi 4 Model B Rev 1.5, 4 GB, active cooling |
| OS & kernel | Raspberry Pi OS (Debian 13 trixie) 64-bit, kernel `6.18.50+rpt-rpi-v8` |
| Clocks | Codec (H.264, ISP, HEVC), core, and V3D 650 MHz; ARM 2.0 GHz; +75 mV unless noted |
| System libraries | GStreamer 1.26.2, FFmpeg 7.1.5 (private tuned build: FFmpeg 8.1.4), dav1d 1.5.1, libpng 1.6.48, libwebp 1.5.0, libavif 1.2.1, libjxl 0.11.2 |
| Verification | Per-frame MD5/raw compare against reference decoders; FFmpeg PSNR where outputs differ |

**What is not claimed:** Earlier "1080p60 on screen" numbers from CuTePi's GPU compositor were withdrawn after discovering the compositor was skipping layers. Only flat-out decoder measurements and pixel-correctness checks are reported here. Multi-hour soak tests and concurrent 4K display-plane stress tests have not been run.

<details>
<summary><b>Earlier benchmark rounds (October–November 2026)</b></summary>

#### First round (October/November 2026, synthetic 1080p clips into `fakesink`)

| Codec / task | Before | After | How | Folder |
|---|---|---|---|---|
| **H.264 hardware decode, 1080p** | 53–54 fps | **90 fps** (98 OC) | ★ firmware clock floor | [`hardware/`](hardware/), [`codecs/h264/`](codecs/h264/) |
| **H.264 hardware encode, 1080p 10 Mbit/s** | 41.7 fps | **74.4 fps** (93 OC) | ★ firmware clock floor | [`hardware/`](hardware/) |
| **Deinterlacing 1080i** (HW H.264) | 59.6 pictures/s | **124.3 pictures/s** | NEON bob, single pass | [`common/bob-deinterlacer-neon/`](common/bob-deinterlacer-neon/) |
| **AV1 1080p60** | 32.1 fps (`av1dec`) | **76.4 fps** | `libdav1d` element | [`codecs/av1/`](codecs/av1/) |
| **Motion JPEG 1080p 4:2:0 / 4:2:2** | 115 / 92 fps | **294 / 241 fps** | frame-parallel decode | [`codecs/mjpeg/`](codecs/mjpeg/) |
| **PNG video 1080p RGBA** | 45.8 fps | **145 fps** | frame-parallel decode | [`codecs/png/`](codecs/png/) |
| **Animated GIF / WebP / APNG / AVIF 1080p** | 33 fps / unplayable | **87–92 / 45.7 / 58.9 / 60.2 fps** | `cutepianimdec` | [`codecs/animated-images/`](codecs/animated-images/) |
| **CineForm 1080p on ARM** | 19–23 fps | **82–98 fps** *(later 203–216 with `cfhd_fast.h`)* | AArch64 NEON SDK port | [`codecs/cineform/`](codecs/cineform/) |
| **10-bit & 4:2:2 to I420** | 20 ms/frame | **2.35 ms/frame** | NEON packer | [`common/yuv-pack-neon/`](common/yuv-pack-neon/) |
| **VP8, two 1080p60 streams at once** | 6 + 6 fps | **56 + 56 fps** | rank FFmpeg first | [`codecs/vp8/`](codecs/vp8/) |
| **Video thumbnails (ffmpeg)** | 6.2–6.4 s CPU | **0.4 s** | nearest keyframe only | [`docs/background-work.md`](docs/background-work.md) |

#### Second round (November 2026, work-stealing & LZW/dav1d tuning, Pi 4 1080p)

| Decoder, clip | Before | After | What changed |
|---|---|---|---|
| `cutepianimdec` GIF (`testsrc2` / test image) | 111 / 852 fps | **166 / 1250 fps** | Copy LZW strings directly from earlier output |
| `cutepidav1ddec` AV1 1080p60 | 115 fps | **133 fps** | Default `max-frame-delay=4` on 4 cores |
| `cutepimjpegdec` MJPEG 4:2:0 / 4:2:2 | 341 / 281 fps | **366 / 307 fps** | Work-stealing queue, 2 frames in flight/worker |
| `cutepianimdec` AVIF sequence | 74 fps | **81 fps** | `max_frame_delay=4` in dav1d |
| `cutepipngvdec` PNG RGBA 1080p60 | 161 fps | **171 fps** | Work-stealing dispatch |

</details>

<details>
<summary><b>Optimisations we tried that did not pay off</b></summary>

| Idea | Outcome |
|---|---|
| `libdeflate` instead of `zlib` for PNG on Pi 4 | Faster on 1 thread (72 vs. 46 fps), **slower on 4** (84 vs. 174 fps): full-frame inflation saturates the memory bus. Replaced by cache-resident streaming inflate in [`common/stream_inflate.h`](common/stream_inflate.h). |
| Skip PNG checksums (`PNG_IGNORE_ADLER32`) | Within noise on 4 threads; Debian's libpng omits `inflateValidate`. |
| NEON compositor for WebP/APNG | No gain on APNG; WebP dropped 58 → 50 fps (memory-bound, not ALU-bound). |
| ProRes `dc zva` cache-line clearing, prefetch, 10/11-bit tables | `dc zva` and prefetch were slower on Pi 4; tables larger than 9-bit evicted coefficients from L1. |
| FFV1 register bit reader / `clz` loop / branchless state | +2% / −10% / −9%; dropped. |
| JPEG XL one decoder per picture on Pi 4 | +5–15% on some clips, 2.4× slower on others; bottleneck sits inside `libjxl` (~0.3 s per 4K frame on 4 cores). |
| `-O3 -mcpu=cortex-a72` on our own plugins | No measurable change vs. `-O2` (does help in `make tuned` FFmpeg). |

</details>

---

## What's next

- **HAP and DXV3 as compressed GPU textures *(biggest remaining 4K lead)*:** Both formats are already DXT/BCn block-compressed. Uploading compressed blocks directly to the GPU instead of expanding to 33 MB RGBA frames cuts RAM writes by 4–8× (4.5–6.8× lower CPU time in x86-64 tests; see [`PERFORMANCE-REPORT.md`](PERFORMANCE-REPORT.md)). Needs Pi 4 V3D compressed-texture validation and a fast display path.
- **Unimplemented formats:** HEIC/HEIF stills (HEVC tiles could feed the Pi 4 hardware decoder), post-production image sequences (DPX, OpenEXR, TIFF with parallel read-ahead), and uncompressed broadcast (`v210`, `UYVY` via NEON unpacking).
- **Audio & remaining edge cases:** Audio decoding uses negligible CPU (startup latency and channel mixing are worth auditing); animated JXL duration reporting and AVIF `colr`-box priority remain open minor items.

---

## Repository layout

| Path | Contents |
|---|---|
| [`PERFORMANCE-REPORT.md`](PERFORMANCE-REPORT.md) | Detailed 4K Pi 4 benchmarks, bandwidth-ceiling analysis, and x86-64 comparison |
| [`hardware/`](hardware/) | Pi 4 firmware clock settings, overclock measurements, VideoCore/ISP/V3D/memory findings |
| [`codecs/`](codecs/) | Standalone decoder plugins (`mjpeg`, `png`, `animated-images`, `av1`, `cineform`, `hap`, `qtrle`) and per-codec notes (`h264`, `hevc`, `prores`, `dnxhr`, `ffv1`, `mpeg2`, `mpeg4-asp`, `theora`, `vp8`, `vp9`, `wmv`, `gif`, `apng`, `webp`, `avif`, `jpeg-xl`, `ac3`) |
| [`common/`](common/) | Shared elements (`zero-copy-ffmpeg-decoder/`, `bob-deinterlacer-neon/`, `yuv-pack-neon/`, `system-dmabuf-upload/`) and shared headers (`fast_png.h`, `stream_inflate.h`, `aligned_pool.h`) |
| [`docs/`](docs/) | Guides ([`intra-only-qos.md`](docs/intra-only-qos.md), [`background-work.md`](docs/background-work.md), [`pitfalls.md`](docs/pitfalls.md)) and upstream bug reports ([`docs/upstream/`](docs/upstream/)) |
| [`tools/`](tools/) | Shared build rules ([`plugin.mk`](tools/plugin.mk)), test suite ([`smoke-test.sh`](tools/smoke-test.sh)), NEON verifier ([`ffmpeg-neon-test.c`](tools/ffmpeg-neon-test.c)), restart & inflate tests |

---

## FAQ

**Why is hardware H.264 decoding slow on a Raspberry Pi 4?**
When the ARM is idle, the firmware holds the H.264 block at 250 MHz, and `bcm2835-codec` never requests a higher clock. Setting `h264_freq_min=500`, `isp_freq_min=500`, and `core_freq_min=500` in `config.txt` ([`hardware/firmware-clocks/`](hardware/firmware-clocks/)) raises 1080p decode from 54 to 90 fps without overclocking.

**How do I deinterlace 1080i in real time on a Pi 4?**
Stock GStreamer `deinterlace` reads uncached hardware frames twice (~60 pictures/s). [`common/bob-deinterlacer-neon/`](common/bob-deinterlacer-neon/) (`cutepibob`) reads each row once and reaches 124 pictures/s with identical output to `deinterlace method=linear fields=all`.

**Can ProRes, DNxHR, CineForm, HAP, NotchLC, DXV, or Cinema DCP play on a Pi 4?**
At 1080p, yes for everything except Cinema DCP: CineForm 4:2:2 reaches 203–216 fps, SpeedHQ 285–318 fps, Ut Video 184–189 fps, MagicYUV 166–171 fps, DNxHR HQ 142–146 fps, DXV 118–127 fps, HAP 96 fps, ProRes 422 74–88 fps, and NotchLC 62–68 fps. At 4K, SpeedHQ (83–87 fps), HAP (62–66 fps), and CineForm 4:2:2 (54–64 fps) approach or clear 60 fps, while ProRes 422 reaches 36–39 fps. Cinema DCP decodes accurately in 16-bit RGB (`cutepij2kdec`), but tops out at 3.7 fps at 2K—not enough for real-time 24 fps cinema playback. Disable QoS on intra-only decoders ([`docs/intra-only-qos.md`](docs/intra-only-qos.md)) so brief stalls do not trigger frame-drop spirals.

**Why do animated WebP, APNG, AVIF, and JPEG XL files fail or show only one frame in stock GStreamer?**
GStreamer 1.26's `webpdec` handles stills only, and stock Raspberry Pi OS lacks APNG demuxing and AVIF-sequence/JPEG XL animation support. [`codecs/animated-images/`](codecs/animated-images/) (`cutepianimdec`) adds all five with alpha, seeks, and segment looping.

**Is overclocking required?**
No. The big hardware H.264 jump (54 → 90 fps) comes from keeping the codec clocks at their *stock* maximum. Overclocking adds roughly 9% on top for hardware decode and scales software decode roughly with ARM frequency.

**Does this work on a Raspberry Pi 5?**
The GStreamer plugins do (portable C + AArch64 NEON). The firmware clock settings and `bcm2835-codec` kernel patches do not—the Pi 5 has no hardware H.264 decoder block and uses different clock controls.

---

## Contributing

- Ready-to-file upstream bug reports (including an FFmpeg Matroska muxer bug and GStreamer's `matroskademux` `V_QUICKTIME` gap) are in [`docs/upstream/`](docs/upstream/).
- Benchmarks from other boards, OS versions, or clock settings are welcome via issues or pull requests—please include board model, `vcgencmd measure_clock` output, kernel/GStreamer versions, and the exact command run.

---

## Licence

| Component | Licence | Details |
|---|---|---|
| Own GStreamer plugins, scripts, build files, and docs | **LGPL-2.1-or-later** | [`LICENSE`](LICENSE); every source file carries an `SPDX-License-Identifier` header |
| CineForm AArch64 port files (`codecs/cineform/cineform-sdk-aarch64/`) | **MIT OR Apache-2.0** | Matches the GoPro CineForm SDK ([`LICENSE-MIT`](codecs/cineform/cineform-sdk-aarch64/LICENSE-MIT), [`LICENSE-APACHE`](codecs/cineform/cineform-sdk-aarch64/LICENSE-APACHE)); SDK source is fetched at build time |
| [`codecs/cineform/cineform-sdk-aarch64/compat/sse2neon.h`](codecs/cineform/cineform-sdk-aarch64/compat/sse2neon.h) | **MIT** | Stated in header |
| Kernel patches ([`codecs/h264/bcm2835-codec-patches/`](codecs/h264/bcm2835-codec-patches/)) | **GPL-2.0** | [`codecs/h264/bcm2835-codec-patches/LICENSE`](codecs/h264/bcm2835-codec-patches/LICENSE) |
| Vendored headers: dav1d, libavif | **BSD-2-Clause** | [`LICENSE.dav1d`](codecs/av1/dav1d-decoder/include/LICENSE.dav1d), [`LICENSE.libavif`](codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libavif) |
| Vendored headers: libwebp, libjxl | **BSD-3-Clause** | [`LICENSE.libwebp`](codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libwebp), [`LICENSE.libjxl`](codecs/animated-images/frame-parallel-animated-decoder/include/LICENSE.libjxl) |

Runtime libraries (`libdav1d`, `libpng`, `libwebp`, `libavif`, `libjxl`, `libcutepi-cfhd.so`, optional `libturbojpeg` and `libcurl`) are loaded via `dlopen`/`dlmopen`. The FFmpeg elements link against `libavcodec` and `libavutil`; `make tuned` statically links a private LGPL build of FFmpeg 8.1.4 with our patches in [`common/zero-copy-ffmpeg-decoder/ffmpeg/`](common/zero-copy-ffmpeg-decoder/ffmpeg/).

<sub>Keywords: Raspberry Pi 4 video decoding performance, Raspberry Pi hardware video acceleration, BCM2711, VideoCore VI, V3D, V4L2 M2M, bcm2835-codec, v4l2h264dec, h264_v4l2m2m, rpi-hevc-dec, config.txt h264_freq, isp_freq, core_freq, GStreamer plugin, gst-launch-1.0, playbin, decodebin, NEON SIMD, AArch64, ARM64, Cortex-A72, deinterlace 1080i, bob deinterlacer, Motion JPEG decoder, MJPEG multithreaded, PNG video, animated GIF, APNG, animated WebP, AVIF sequence, JPEG XL animation, AV1 dav1d GStreamer, VP8 VP9 libvpx, Theora, ProRes, DNxHR, DNxHD, CineForm SDK ARM port, sse2neon, HAP codec Matroska, QuickTime Animation qtrle, NotchLC, Resolume DXV, Ut Video, MagicYUV, NewTek SpeedHQ, DVCPRO HD, HuffYUV, VC-1, WMV, VVC H.266, JPEG 2000, Cinema DCP, FFV1, dma-buf, dma-heap, CMA, zero-copy EGLImage, kmssink, glvideomixer, QoS, frame dropping, picture quality PSNR.</sub>

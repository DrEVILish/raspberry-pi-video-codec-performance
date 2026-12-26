# FFmpeg decoders without the extra frame copy (`cutepi*dec`)

One GStreamer plugin that provides 21 FFmpeg decoders running on all cores. FFmpeg writes straight into the buffer
GStreamer passes on, so no frame is copied after decoding. On a Pi 4 the memory bus is the limit at 4K, so each copy
costs a lot.

Measured 24 December 2026 on a Raspberry Pi 4 (4 GB, ARM 2.0 GHz, CuTePi idle), 3840x2160, file in RAM, into
`fakevideosink sync=false`, with `make tuned` (two runs each; `-` = not measured; "Before" = this repo's plugins
before this round unless noted). Full method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

| Element | Codec | BBB before | BBB now | Ritual before | Ritual now | Third-party clip, now |
|---|---|---|---|---|---|---|
| `cutepitheoradec` | Theora | - | 76-78 | - | 44 | |
| `cutepiwmv2dec` | WMV 8 | - | 71 | - | 62-63 | |
| `cutepimpeg4dec` | MPEG-4 ASP | - | 65-68 | - | 53-54 | |
| `cutepimpeg2dec` | MPEG-2 | - | 66-67 | - | 56-57 | |
| `cutepivp8dec` | VP8 | - | 60 | - | 62-63 | |
| `cutepidnxhddec` | DNxHR HQ | 48-50 | 49-50 | 32 | 37-38 | |
| `cutepiproresdec` | ProRes 422 | 31 | 38-39 | 27 | 36 | |
| `cutepiproresdec` | ProRes 422 HQ | 25 | 33 | 20 | 31 | |
| `cutepiproresdec` | ProRes 4444 | 15 | 21 | 12 | 18 | |
| `cutepivp9dec` | VP9 | - | 38 | - | 27 | elecard Ushaika 30 |
| `cutepih264dec` (new) | H.264 (software, 4K) | - | - | - | - | jellyfish 40 Mbit/s 29.5 -> 37, elecard TheaterSquare 21.8 -> 26 (before = `avdec_h264`) |
| `cutepiffv1dec` | FFV1 | - | 15 | - | 8.4 | |

**`cutepih264dec`:** software H.264 without a frame copy, 19-28% faster than `avdec_h264` at 2160p. Its sink caps
accept only what the Pi 4 hardware decoder cannot handle: width or height over 1920 pixels, or High 10, 4:2:2, and
4:4:4 profiles. It autoplugs there, and 1080p 8-bit 4:2:0 stays in hardware.

## Ten more formats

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
elements). The smoke test passes 113 of 113 on the PC; it was not rerun on the Pi.

**Safety and format handling (all elements):**
- Pictures still held inside the decoder are drained when the stream's format changes (previously 3 frames were lost).
- Pictures over 32 megapixels are refused (prevents a 60 KB file from allocating 1.7 GB).
- Cropped Theora frames are no longer described as larger than their buffer.
- Supports two additional 16-bit alpha FFV1 formats (`A420_16LE`, `A422_16LE`).

## Build

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libavcodec-dev libavutil-dev
make            # uses the system's FFmpeg
make tuned      # downloads, checks and patches FFmpeg 8.1.4 and links it in; about 6 minutes on a Pi 4
make install    # or: sudo make install-system
```

`make tuned` keeps its FFmpeg inside this plugin. The FFmpeg on your system is not touched. To go back, delete
`ffmpeg/build/` and `libgstcutepiffdec.so`, then run `make`.

## What the tuned FFmpeg changes

[`ffmpeg/cutepi.patch`](ffmpeg/cutepi.patch) and [`ffmpeg/aarch64/`](ffmpeg/aarch64/). None of it changes a pixel.

- **ProRes and DNxHR:** run, level and sign come from one table lookup instead of three bit-stream reads; ProRes puts
  each slice together in a 4 KB buffer in the cache and copies it out as rows; a NEON shortcut handles flat blocks;
  FFmpeg's buffers start on a 64-byte cache line. ProRes gained +22 to +52% and DNxHR up to +18% (no gain on easy
  footage). On a PC the same lookup alone gives ProRes 1.7-1.9×, but the Pi waits for memory.
- **JPEG 2000 / DCP:** the wavelet step handles 16 columns at a time instead of one, so it no longer waits for memory on every sample. DCP
  went from 1.6 to 3.7 fps with identical pixels. What is left is bit-by-bit decoding that cannot be split further.
- **NEON transforms** (the maths that turns coded blocks into pixels) for ProRes, Theora and WMV 2.
- **Theora:** unchanged areas are copied as whole rows instead of block by block.
- **DNxHR:** each strip of 16 lines is decoded in the CPU cache, then written out once.
- **WMV 2:** several frames are decoded at once.
- **MPEG-style transform:** empty rows are skipped.
- **Built with** `-O3 -mcpu=cortex-a72`, the Pi 4's CPU.

## Checks

- [`tools/ffmpeg-neon-test.c`](../../tools/ffmpeg-neon-test.c): the NEON code equals FFmpeg's C on 1 million random
  blocks per function, on the Pi.
- ProRes and DNxHR pixels are identical to the previous build on 14 clips on the Pi.
- [`tools/smoke-test.sh`](../../tools/smoke-test.sh): 113 of 113 pass on the PC with `make tuned`; before the
  ten newer formats, on the Pi 94 of 95 passed (the one failure compared 10-bit DNxHR with Raspberry Pi OS's own FFmpeg,
  whose rounding differs from every other FFmpeg build; ours equals FFmpeg's reference C code, and the test now skips
  it there).
- Damaged files: 760 + 624 + 60 + 56 runs across the repo in this round, no crash (`gst-launch-1.0` itself sometimes
  hangs after a demuxer error: 67 of 1500 runs without any of our elements).

ProRes 4444 comes out as 12-bit here. The `avdec_prores` tested on Raspberry Pi OS gives 10-bit.

## Licence

FFmpeg is built with its LGPL-2.1-or-later parts only (no `--enable-gpl`). If you hand out a tuned
`libgstcutepiffdec.so`, FFmpeg's LGPL terms apply to it: offer the source, which `build.sh` and the patch describe.

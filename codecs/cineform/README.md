# GoPro CineForm on Raspberry Pi 4 / ARM64: the CineForm SDK ported to AArch64 (NEON), and a GStreamer decoder

CineForm (`cfhd`) is GoPro's wavelet intermediate codec, used in editing (MOV/AVI, 4:2:2 10-bit, RGB(A) 12-bit).
FFmpeg's `cfhd` decoder is slow (19-23 fps at 1080p on a Pi 4). The official [GoPro CineForm
SDK](https://github.com/gopro/cineform-sdk) (Apache-2.0 / MIT) is much faster, but it's hand-optimised with x86 SSE2 and
MMX intrinsics and doesn't build for ARM. This folder has:

| Folder | What |
|---|---|
| [`cineform-sdk-aarch64/`](cineform-sdk-aarch64/) | ★ the port: NEON stand-ins for the x86 intrinsics headers, a native Makefile, two decoder fixes, `build.sh` |
| [`gstreamer-element/`](gstreamer-element/) | `cutepicfhddec`: GStreamer decoder combining our fast 4:2:2 decoder (`cfhd_fast.h`), the ported SDK, and FFmpeg fallback |

**2160p on a Pi 4 (`cutepicfhddec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| CineForm 4:2:2 | `cutepicfhddec` | 21 | 64 | 18 | 54 |

**1080p on a Pi 4 (real footage encoded with GoPro's SDK, 4:2:2 10-bit, decode only):** BBB **213-216 fps**, Ritual
**203-204 fps**.

The 90 fps target is met at 1080p (over 200 fps), not at 2160p (54-64 fps). 2160p60 is reached on the easy clip only
(BBB 64 fps; Ritual 54 fps). Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**Earlier SDK-only results** (1080p60 CineForm, 194 Mbit/s, to YUY2, Raspberry Pi 4, before `cfhd_fast.h`):

| Decoder | fps |
|---|---|
| FFmpeg `cfhd` (`avdec_cfhd`) | 19-23 |
| CineForm SDK, one core | 48 |
| CineForm SDK, its own 4 threads | 87 (but ±1 run-to-run differences, also on x86) |
| `cutepicfhddec` (SDK only), 2 / 3 / 4 decoders | **82 / 92 / 98** |

**Correctness:** single-threaded SDK output is **bit-identical** to the x86 SSE2 build for every frame compared.
`cfhd_fast.h`'s 10-bit rows are bit-identical to FFmpeg's `cfhd.c`.

## The port (★ hardware: SSE2/MMX → NEON)

- **Headers:** `compat/emmintrin.h`, `xmmintrin.h`, `mmintrin.h` and `mm_malloc.h` stand in for the x86 headers.
  They're put ahead of the system ones (`-I compat`) and pull in:
  - [sse2neon](https://github.com/DLTcollab/sse2neon) (MIT): SSE/SSE2 on NEON.
  - `compat/mmx2neon.h` (new, in this repo): the ~50 64-bit MMX intrinsics the SDK uses that sse2neon lacks
    (`_mm_*_pi16`, `_si64`, ...), on 64-bit NEON vectors with Intel's saturation and shift-count semantics.
- **Makefile:** a native build without cmake, giving one `libcutepi-cfhd.so` (decoder + encoder). Flags:
  `-fsigned-char` (x86's `char`), `-fpermissive`, `-flax-vector-conversions`. On x86-64 it builds the SDK's own SSE2
  path.
- **Fix, bounds** (`cutepi.patch`, `Codec/decoder.c`): the threaded entropy decoder scanned for a band-end marker
  with no bound. A sample without one (FFmpeg's CineForm *encoder* writes such samples) ran it off the end of the
  buffer. It now stops at the end of the sample and fails it.
- **Fix, deterministic dither** (`cutepi_rand.c` + `-Drand=cutepi_rand`, and a reset in the patch): the SDK dithers
  10-to-8-bit output with libc `rand()`, whose global state made output vary between runs and threads. Each sample
  now dithers from the same generator state.
- **Faster RGBA** (`cutepi.patch`): RGBA to BGRA went through a 16-bit copy of the whole frame, written and then
  read back (16 MB each way at 1080p). With one decoder thread, each pair of rows is now converted as soon as it is
  decoded, through two rows that stay in the cache: 34 → 41 fps at 1080p with three decoders, output unchanged.
- **Faster RGB to YUY2** (`compat/mmx2neon.h`): sse2neon's `_mm_cvtps_epi32` read the rounding mode from FPCR at
  every call. The SDK never changes it, so the conversion is now direct: 48 → 50 fps, output unchanged.

### Build the library

```sh
sudo apt install git build-essential uuid-dev
git clone https://github.com/DrEVILish/raspberry-pi-video-codec-performance.git
cd raspberry-pi-video-codec-performance/codecs/cineform/cineform-sdk-aarch64
./build.sh                  # clones gopro/cineform-sdk at the pinned commit, adds the port, builds (~2 min on a Pi 4)
sudo ./build.sh install     # -> /usr/local/lib/cutepi/libcutepi-cfhd.so
```

`build.sh` step by step, if you'd rather do it by hand:

```sh
git clone https://github.com/gopro/cineform-sdk.git && cd cineform-sdk
git checkout 11574d0295771edccadd17af14af74a539f924c7     # the commit the patch is made against
cp -r ../compat .  &&  cp ../Makefile .  &&  cp ../cutepi_rand.c Codec/
git apply ../cutepi.patch
make -j4 && sudo make install                              # PREFIX=/usr/local by default
```

The library exports the SDK's own C API (`CFHD_OpenDecoder`, `CFHD_DecodeSample`, ...), so other programs can link
it too. [`cineform-sdk-aarch64/cfdec.cpp`](cineform-sdk-aarch64/cfdec.cpp) is a small example and benchmark: it
decodes a CineForm MOV to raw YUY2 and times it.

## The GStreamer element

`cutepicfhddec` decodes `video/x-cineform` with three decoders, tried in order:
1. **Own fast 4:2:2 decoder (`cfhd_fast.h`):** progressive 10-bit 4:2:2 straight to `YUY2`, decoding each wavelet band
   row by row in the CPU cache so only the finished picture is written to RAM.
2. **GoPro's CineForm SDK:** handles the rest (RGB, RGBA, Bayer, interlaced, two-frame groups, colour metadata). Each
   SDK copy runs single-threaded in its own link namespace (`dlmopen`) so globals are not shared. The SDK's own
   multithreading is not used because it differs by ±1 between runs and does not recover from a rejected sample.
3. **FFmpeg fallback (`avdec_cfhd`):** CineForm written by FFmpeg's encoder is partly rejected by the SDK. From the
   first rejected sample, the element decodes the rest of the stream with FFmpeg's decoder (an internal pipeline), so
   no frame is lost.

- **Workers:** one worker per CPU core by default (`n-workers=0`, up to 12), taking frames from a shared work-stealing
  queue and emitting them in order.
- **SDK copy limit:** at most **4** copies of the SDK are loaded per process (loading more uses up glibc's static TLS
  and GStreamer's `libav` plugin then cannot load). Workers without a copy use the fast 4:2:2 decoder only.
- **Output:** `YUY2`, or `BGRA` for RGBA CineForm.
- **Rank** `primary + 1`.
- **Known issue:** the GoPro SDK itself crashed on about 1 in 6600 randomly damaged RGB samples.

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev gstreamer1.0-libav
cd codecs/cineform/gstreamer-element
make CINEFORM_SDK=../cineform-sdk-aarch64/cineform-sdk     # needs the SDK clone from build.sh (for its headers)
make check && make install                                 # or: sudo make install-system
gst-launch-1.0 playbin uri=file:///path/to/cineform.mov
```

**Where the library is:** the element loads `/usr/local/lib/cutepi/libcutepi-cfhd.so` by default. Point it elsewhere
with `CUTEPI_CFHD_LIB=/path/to/libcutepi-cfhd.so`. If the library is missing, the element doesn't register and
`avdec_cfhd` is used.

| Property | Default | |
|---|---|---|
| `n-workers` | 0 | worker decoders (`0` = one per CPU core, up to 12) |

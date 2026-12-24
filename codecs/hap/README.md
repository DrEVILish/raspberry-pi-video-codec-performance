# HAP, DNxHR and QuickTime Animation in MKV (Matroska) with GStreamer: cutepiqtmkvparse

**2160p on a Pi 4 (`cutepihapdec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| Hap | `cutepihapdec` | 62 | 64-66 | - | 62-63 |
| Hap Q | `cutepihapdec` | 41 | 45-47 | - | 43-45 |

Hap reaches 2160p60 on both clips (decode only); Hap Q does not. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

**Problem:**
- **The codec details are inside the track.** Matroska stores QuickTime-only codecs (HAP, HAP Alpha/Q, DNxHR/DNxHD,
  QuickTime Animation `qtrle`) as `V_QUICKTIME` tracks, whose `CodecPrivate` is the QuickTime sample description:
  fourcc, size, depth.
- **GStreamer drops them.** `matroskademux` doesn't map those tracks: its pad says only
  `video/x-unknown, codec-id=V_QUICKTIME`, with no fourcc, size or frame rate. Nothing can be plugged after it, so
  `playbin` fails with "no decoder for video/x-unknown".
- **FFmpeg reads the same files**, and the MOV versions play.

**Fix:**
- `cutepiqtmkvparse` is a parser autoplugged on exactly those pads.
- It takes the track number from the stream-id (`matroskademux` ends it with `/<track number>`).
- It asks upstream for the file's URI and reads that track's header with a minimal EBML reader: Tracks only, a few
  KB, stopping at the first Cluster.
- It then sets the caps `qtdemux` gives the same stream in a MOV:

| Fourcc | Caps | Decoder then plugged |
|---|---|---|
| `Hap1`, `Hap5`, `HapY`, `HapM`, `HapA`, ... | `video/x-hap, variant=<fourcc>` | `cutepihapdec` (`Hap1`/`Hap5`/`HapY`, or `avdec_hap`) |
| `AVdh`, `AVdn` | `video/x-dnxhd` | `cutepidnxhddec` if installed, or `avdec_dnxhd` |
| `rle ` | `video/x-rle, layout=quicktime, depth=<depth>` | `cutepiqtrledec` (`24`/`32`-bit, or `avdec_qtrle`) |

- **Extra fields:** width and height come from `PixelWidth`/`PixelHeight`, the frame rate from `DefaultDuration`.
- **Frames pass through untouched.** Frames decoded from MKV are **byte-identical** to the same streams in MOV
  (tested with HAP, HAP Alpha, DNxHR LB, QuickTime Animation).
- **Unmapped fourccs**, or a QuickTime Animation track without a depth, give a clear element error instead of a
  wrong picture.

**Known limit:** QuickTime Animation MKVs **written by FFmpeg** can't be decoded by anyone. FFmpeg's Matroska muxer
zeroes the sample description after the fourcc (depth, width and height 0). See
[`../qtrle/`](../qtrle/) and [`docs/upstream/`](../../docs/upstream/).

## Install

```sh
sudo apt install build-essential pkg-config libgstreamer1.0-dev gstreamer1.0-libav
git clone https://github.com/DrEVILish/raspberry-pi-video-codec-performance.git
cd raspberry-pi-video-codec-performance/codecs/hap/quicktime-in-matroska-parser
make && make check && make install          # or: sudo make install-system
```

## Use and verify

```sh
ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 5 -c:v hap hap.mkv
gst-launch-1.0 playbin uri=file://$PWD/hap.mkv                 # plays (was: no decoder for video/x-unknown)
GST_DEBUG=cutepiqtmkvparse:4 gst-launch-1.0 filesrc location=hap.mkv ! matroskademux ! cutepiqtmkvparse ! fakesink
#   INFO ... track 1 of .../hap.mkv: video/x-hap, variant=(string)Hap1, width=(int)1920, height=(int)1080, framerate=(fraction)60/1
```

The parser supports `file://` (`filesrc`) as well as `http://` and `https://` sources (via `libcurl.so.4` HTTP Range prefix reads of just the Matroska `Tracks` header). Over HTTP without `libcurl.so.4` installed it reports an error.

## HAP performance & parallel decoding (`cutepihapdec`)

- **Decoding:** [`parallel-hap-decoder/`](parallel-hap-decoder/) adds `cutepihapdec` at `primary + 1` for `Hap1`, `Hap5`, and `HapY`, decoding Snappy/chunked frames across a work-stealing worker pool (`n-workers`, `max-in-flight`) using SSSE3/NEON DXT kernels bit-identical to `avdec_hap`. Texture rows are converted while they are decompressed (staying in cache), and Hap Q uses vector palettes. On a Pi 4 it is limited by the memory bus now.
- **Earlier 1080p measurements:** on an x86-64 PC (i9-12900H, 16 threads), 1080p throughput rose from `520–641 fps` (`avdec_hap`) to `1,200–1,400 fps` (`2.0x–2.4x` speedup with exact MD5 parity across `Hap1`, `Hap5`, and `HapY`). On the Pi 4, stock `avdec_hap` decodes 1080p HAP at `73 fps` flat out; HAP Alpha (DXT5) is heavier.
- **The bandwidth cost:** the decoder outputs 8 MB of RGBA/RGBx per 1080p frame (33 MB at 2160p), so moving it to the display is a large part of the cost.
- **Intra-only:** HAP is intra-only, so turn QoS off for it ([`docs/intra-only-qos.md`](../../docs/intra-only-qos.md)).

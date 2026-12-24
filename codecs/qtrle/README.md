# QuickTime Animation (qtrle) on the Raspberry Pi 4: MKV bug, colour-conversion cost, copies

**2160p on a Pi 4 (`cutepiqtrledec`, ARM 2.0 GHz, decode only into `fakevideosink sync=false`):**

| Codec | Element | BBB before | BBB now | Ritual before | Ritual now |
|---|---|---|---|---|---|
| QuickTime Animation | `cutepiqtrledec` | 34 | 40-41 | - | 13 (22 MB a frame: 60 fps would need 1.3 GB/s) |

2160p60 is not reached. Method and clip sources: [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md).

QuickTime Animation is run-length coded RGB, `RGB` (24-bit) or `ARGB` (with alpha). Each frame is a delta on the
previous one, so frames can't be skipped or decoded in parallel. GStreamer uses FFmpeg's `avdec_qtrle`.

- **Don't put it in MKV when writing with FFmpeg.** FFmpeg's Matroska muxer writes the QuickTime sample description
  zeroed after the fourcc (depth, width and height 0). Neither FFmpeg nor GStreamer can then decode the file:
  "Unsupported colorspace: 0 bits/sample?". Use MOV. A correctly written MKV plays through
  [`../hap/`](../hap/)'s parser. Upstream report: [`docs/upstream/`](../../docs/upstream/).
- **Avoid a CPU colour pass on ARGB.**
  - **The cost:** `avdec_qtrle` outputs `ARGB`, and converting it to `RGBA` with `videoconvert` costs 17.7 ms of CPU
    a 1080p frame, which capped the alpha variant at about 10 fps.
  - **The fix:** feed a sink or upload path that takes `ARGB` as it is. DRM's `BGRA8888` is `ARGB` in GStreamer's
    byte order, so a display plane that lists `BGRA8888` can take it directly (check your plane's formats with
    `modetest -p`). Or do the byte reorder with NEON inside a copy you make
    anyway.
- **One 8 MB copy a frame you can't avoid in GStreamer today.** For decoders that reuse their previous frame
  (`reget_buffer`), `GstVideoDecoder`'s `finish_frame` deep-copies every output frame, because the AVFrame still
  maps the memory.
- **Use `cutepiqtrledec` (`fast-qtrle-decoder/`) for fast decoding & zero-overhead `RGBA` / `BGRA` output.**
  - **What it fixes:** `cutepiqtrledec` registers at `primary + 1` for 24-bit `RGB` and 32-bit `ARGB` QuickTime RLE. It decodes four bands of the picture at once, keeps a ring of recent canvases to mutate unchanged regions in place (falling back to a 4-band copy when downstream retains buffers), accelerates fills/swizzles with AVX2/SSSE3/NEON, and negotiates `ARGB` (bit-exact with `avdec_qtrle`), `RGBA`, or `BGRA` directly when downstream requests it—eliminating the external `videoconvert` pass.
  - **Verified 1080p throughput (x86-64 PC, i9-12900H, 16 threads; an earlier run than [`PERFORMANCE-REPORT.md`](../../PERFORMANCE-REPORT.md), same `2.3x` for `ARGB`):** `1,120 fps` (`ARGB`, `2.3x` vs `avdec_qtrle`'s `489 fps`), `1,567 fps` (`RGBA` direct vs `avdec_qtrle ! videoconvert` at `361 fps`, `4.3x`), and `1,702 fps` (`RGB`, `2.15x` vs `avdec_qtrle`'s `791 fps`), all bit-identical to `avdec_qtrle`.

## Build and use (`cutepiqtrledec`)

```sh
cd raspberry-pi-video-codec-performance/codecs/qtrle/fast-qtrle-decoder
make && make check && make install        # or: sudo make install-system
gst-launch-1.0 playbin uri=file://$PWD/anim_argb.mov
```

For paths downstream still using `avdec_qtrle`:
- **Don't set `direct-rendering=false`** on `avdec_qtrle`: it outputs the first frame and drops the rest (1 of 480),
  a gst-libav bug.

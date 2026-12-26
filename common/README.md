# Shared GStreamer elements: NEON deinterlacer, NEON packer/converter, FFmpeg decoders, zero-copy GPU upload

Elements that help several codecs. Each folder builds one GStreamer plugin (`make`, `make check`, `make install`).

| Element | Folder | Helps | Notes / gain |
|---|---|---|---|
| `cutepibob` | [`bob-deinterlacer-neon/`](bob-deinterlacer-neon/) | every interlaced source (1080i/576i H.264, MPEG-2, DV, ProRes...) | **2.1×** GStreamer's `deinterlace method=linear` (124.3 vs 59.6 pictures/s, 1080i H.264, hardware decode); reads field order from caps or pictures; handles odd-width YUY2 |
| `cutepiyuvpack` | [`yuv-pack-neon/`](yuv-pack-neon/) | 10/12-bit, 4:2:2, 4:4:4, and alpha YUV/RGB sources (ProRes 422/4444, DNxHR, H.264 High 10, HEVC Main 10, FFV1/VP9 alpha) | **8.5×** `videoconvert` for 1080p 10-bit 4:2:2 to `I420` (2.35 vs 20 ms); 2160p ProRes 4444 (`A444_10LE`/`A444_12LE` to `RGBA`) decode + convert **13.7 vs 5.0 fps** |
| `cutepi*dec` (21 decoders) | [`zero-copy-ffmpeg-decoder/`](zero-copy-ffmpeg-decoder/) | VP8, VP9, MPEG-2, MPEG-4 ASP, H.264 (>1920 px / High 10 / 4:2:2 / 4:4:4), WMV 8, Theora, DNxHR, ProRes, FFV1, NotchLC, DXV, VC-1, WMV 9, JPEG 2000 / DCP, Ut Video, MagicYUV, SpeedHQ, DV, HuffYUV, VVC | decodes on all cores without the extra frame copy; `cutepih264dec` 19-28% faster than `avdec_h264` at 2160p; ProRes +22 to +52% and DNxHR up to +18% with `make tuned` |
| `cutepisysdmabuf` | [`system-dmabuf-upload/`](system-dmabuf-upload/) | software-decoded `I420`/`NV12` going to the GPU (EGL/GLES, `glupload`) | replaces an ISP copy (`v4l2convert`) by one CPU copy; frees the VideoCore for hardware decode; always registers (errors on start without `/dev/dma_heap/system`), handles long queues while paused, and protects buffers held by shallow copies |

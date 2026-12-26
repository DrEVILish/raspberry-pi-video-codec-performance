#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# smoke-test.sh: build every plugin in this repository and check that each one loads and does its job.
# Makes small test files with ffmpeg in a temporary folder, runs each element through gst-launch-1.0 with the
# freshly built plugins only (GST_PLUGIN_PATH), and counts the frames that come out.
# Needs: build tools (see tools/plugin.mk), ffmpeg, gst-launch-1.0, gst-inspect-1.0, and for the decoders the
# libraries they load at run time (libdav1d, libpng16, libwebp, libavif, libjxl; any that are missing are skipped).
# Usage: tools/smoke-test.sh            (from the repository root)
set -u
for t in ffmpeg ffprobe gst-launch-1.0 gst-inspect-1.0; do command -v $t >/dev/null || { echo "missing: $t"; exit 1; }; done
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d)
HTTP_PID=""
cleanup() {
  if [ -n "$HTTP_PID" ]; then
    kill "$HTTP_PID" 2>/dev/null || true
    wait "$HTTP_PID" 2>/dev/null || true
  fi
  rm -rf "$TMP"
}
trap cleanup EXIT
PLUGINS="common/bob-deinterlacer-neon common/yuv-pack-neon common/system-dmabuf-upload codecs/mjpeg/parallel-mjpeg-decoder
codecs/png/parallel-png-video-decoder codecs/animated-images/frame-parallel-animated-decoder codecs/av1/dav1d-decoder
codecs/hap/quicktime-in-matroska-parser codecs/hap/parallel-hap-decoder codecs/qtrle/fast-qtrle-decoder"
FFDEC_BUILT=0
if [ -f "$ROOT/common/zero-copy-ffmpeg-decoder/ffmpeg/build/libavcodec/libavcodec.a" ] || pkg-config --exists libavcodec libavutil 2>/dev/null; then
  PLUGINS="$PLUGINS common/zero-copy-ffmpeg-decoder"
  FFDEC_BUILT=1
fi
GP=""
for d in $PLUGINS; do
  make -s -C "$ROOT/$d" >/dev/null || { echo "BUILD FAILED: $d"; exit 1; }
  GP="$GP:$ROOT/$d"
done
export GST_PLUGIN_PATH="${GP#:}" GST_REGISTRY="$TMP/registry.bin"
pass=0; fail=0
# frames DESC WANT: run a pipeline ending in "fakesink name=out" and compare the buffers it got with WANT.
frames() {
  n=$(gst-launch-1.0 $1 ! fakesink name=out silent=false -v 2>/dev/null | grep -c "out.*chain")
  if [ "$n" -eq "$2" ]; then echo "ok    $3 ($n frames)"; pass=$((pass+1)); else echo "FAIL  $3 ($n frames, want $2)"; fail=$((fail+1)); fi
}
used_uri() { # used_uri URI ELEMENT LABEL: the element was autoplugged for URI
  if GST_DEBUG=GST_ELEMENT_FACTORY:4 gst-launch-1.0 -q playbin uri="$1" video-sink=fakesink audio-sink=fakesink 2>&1 | grep -q "creating element \"$2\""; then
    echo "ok    $3 (autoplugged $2)"; pass=$((pass+1)); else echo "FAIL  $3 ($2 not autoplugged)"; fail=$((fail+1)); fi
}
used() { used_uri "file://$1" "$2" "$3"; }
ff() { ffmpeg -v error -y -f lavfi -i testsrc2=size=320x240:rate=25 -frames:v 10 "$@" </dev/null; }

frames "videotestsrc num-buffers=10 ! video/x-raw,format=I420,width=320,height=240,framerate=25/1,interlace-mode=interleaved ! cutepibob" 20 "cutepibob: 10 interlaced frames -> 20 pictures"
if gst-inspect-1.0 deinterlace >/dev/null 2>&1; then
  gst-launch-1.0 -q videotestsrc pattern=smpte num-buffers=10 ! video/x-raw,format=I420,width=320,height=240,framerate=25/1,interlace-mode=interleaved,field-order=top-field-first ! cutepibob ! video/x-raw,format=I420 ! filesink location="$TMP/bob_c.raw" >/dev/null 2>&1
  gst-launch-1.0 -q videotestsrc pattern=smpte num-buffers=10 ! video/x-raw,format=I420,width=320,height=240,framerate=25/1,interlace-mode=interleaved,field-order=top-field-first ! deinterlace method=linear fields=all mode=interlaced tff=1 ! video/x-raw,format=I420 ! filesink location="$TMP/bob_r.raw" >/dev/null 2>&1
  if [ -s "$TMP/bob_r.raw" ] && cmp -s "$TMP/bob_c.raw" "$TMP/bob_r.raw"; then
    echo "ok    cutepibob pixels equal GStreamer deinterlace method=linear"; pass=$((pass+1))
  else echo "FAIL  cutepibob pixels differ from deinterlace method=linear"; fail=$((fail+1)); fi
fi
frames "videotestsrc num-buffers=10 ! video/x-raw,format=I420_10LE,width=320,height=240 ! cutepiyuvpack ! video/x-raw,format=I420" 10 "cutepiyuvpack: 10-bit to I420"
frames "videotestsrc num-buffers=10 ! video/x-raw,format=Y444_10LE,width=320,height=240 ! cutepiyuvpack ! video/x-raw,format=I420" 10 "cutepiyuvpack: Y444_10LE to I420"
frames "videotestsrc num-buffers=10 ! video/x-raw,format=A420,width=320,height=240 ! cutepiyuvpack ! video/x-raw,format=RGBA" 10 "cutepiyuvpack: A420 to RGBA"
frames "videotestsrc num-buffers=10 ! video/x-raw,format=A444_12LE,width=320,height=240 ! cutepiyuvpack ! video/x-raw,format=RGBA" 10 "cutepiyuvpack: A444_12LE (ProRes 4444) to RGBA"
# same LABEL FILE CAPS ELEMENT REFERENCE [CAPS-OUT]: both elements turn the one raw picture in FILE into the same bytes.
same() {
  gst-launch-1.0 -q filesrc location="$2" blocksize=9999999 ! "$3" ! $4 ! "${6:-video/x-raw}" ! filesink location="$TMP/same.a" >/dev/null 2>&1
  gst-launch-1.0 -q filesrc location="$2" blocksize=9999999 ! "$3" ! $5 ! "${6:-video/x-raw}" ! filesink location="$TMP/same.b" >/dev/null 2>&1
  if [ -s "$TMP/same.b" ] && cmp -s "$TMP/same.a" "$TMP/same.b"; then echo "ok    $1"; pass=$((pass+1)); else echo "FAIL  $1"; fail=$((fail+1)); fi
  rm -f "$TMP/same.a" "$TMP/same.b"
}
LACED="framerate=25/1,interlace-mode=interleaved,field-order=top-field-first"
ffmpeg -v error -y -f lavfi -i "color=gray:size=640x480,format=yuv422p,geq=lum=128:cb='if(mod(Y,2),200,100)':cr='if(mod(Y,2),60,150)'" -frames:v 1 -f rawvideo "$TMP/two.raw" </dev/null
same "cutepiyuvpack: interlaced 4:2:2, the colours of the fields are not mixed" "$TMP/two.raw" "video/x-raw,format=Y42B,width=640,height=480,$LACED" cutepiyuvpack videoconvert video/x-raw,format=I420
gst-launch-1.0 -q videotestsrc num-buffers=1 ! video/x-raw,format=YUY2,width=33,height=16 ! filesink location="$TMP/odd.raw" >/dev/null 2>&1
gst-inspect-1.0 deinterlace >/dev/null 2>&1 && same "cutepibob: YUY2 of an odd width" "$TMP/odd.raw" "video/x-raw,format=YUY2,width=33,height=16,$LACED" cutepibob "deinterlace method=linear fields=all mode=interlaced"
# Stopped and played again: the worker threads must start clean.
if ${CC:-cc} -o "$TMP/restart" "$ROOT/tools/restart-test.c" $(pkg-config --cflags --libs gstreamer-1.0) 2>/dev/null; then
  for r in "I420,width=1920,height=1080,$LACED ! cutepibob" "I422_10LE,width=1920,height=1080 ! cutepiyuvpack ! video/x-raw,format=I420"; do
    if timeout 60 "$TMP/restart" "videotestsrc num-buffers=2 ! video/x-raw,format=$r ! fakesink" 40 2>/dev/null; then echo "ok    played 40 times over: ${r#*! }"; pass=$((pass+1))
    else echo "FAIL  played 40 times over: ${r#*! }"; fail=$((fail+1)); fi
  done
fi
gst-launch-1.0 -q videotestsrc num-buffers=10 ! video/x-raw,format=ARGB,width=320,height=240 ! cutepiyuvpack ! video/x-raw,format=RGBA ! filesink location="$TMP/yp_c.raw" >/dev/null 2>&1
gst-launch-1.0 -q videotestsrc num-buffers=10 ! video/x-raw,format=ARGB,width=320,height=240 ! videoconvert ! video/x-raw,format=RGBA ! filesink location="$TMP/yp_r.raw" >/dev/null 2>&1
if [ -s "$TMP/yp_r.raw" ] && cmp -s "$TMP/yp_c.raw" "$TMP/yp_r.raw"; then
  echo "ok    cutepiyuvpack ARGB->RGBA pixels equal videoconvert"; pass=$((pass+1))
else echo "FAIL  cutepiyuvpack ARGB->RGBA pixels differ from videoconvert"; fail=$((fail+1)); fi
if [ -e /dev/dma_heap/system ]; then
  frames "videotestsrc num-buffers=10 ! video/x-raw,format=I420,width=320,height=240 ! cutepisysdmabuf" 10 "cutepisysdmabuf: I420 into system dma-heap buffers"
else echo "skip  cutepisysdmabuf (no /dev/dma_heap/system)"; fi
if ff -c:v mjpeg -q:v 3 -pix_fmt yuvj420p "$TMP/m.mov"; then
  used "$TMP/m.mov" cutepimjpegdec "Motion JPEG in MOV"
  if gst-inspect-1.0 jpegdec >/dev/null 2>&1; then
    gst-launch-1.0 -q filesrc location="$TMP/m.mov" ! qtdemux ! cutepimjpegdec ! video/x-raw,format=I420 ! filesink location="$TMP/m_c.raw" >/dev/null 2>&1
    gst-launch-1.0 -q filesrc location="$TMP/m.mov" ! qtdemux ! jpegdec ! video/x-raw,format=I420 ! filesink location="$TMP/m_r.raw" >/dev/null 2>&1
    if [ -s "$TMP/m_r.raw" ] && cmp -s "$TMP/m_c.raw" "$TMP/m_r.raw"; then
      echo "ok    cutepimjpegdec pixels equal jpegdec"; pass=$((pass+1))
    else echo "FAIL  cutepimjpegdec pixels differ from jpegdec"; fail=$((fail+1)); fi
  fi
fi
# Non-16-aligned height (like 1080p): raw buffer layout without GstVideoMeta must match jpegdec.
if ff -vf scale=320:180 -c:v mjpeg -q:v 3 -pix_fmt yuvj420p "$TMP/m180.mov" && gst-inspect-1.0 jpegdec >/dev/null 2>&1; then
  gst-launch-1.0 -q filesrc location="$TMP/m180.mov" ! qtdemux ! cutepimjpegdec ! video/x-raw,format=I420 ! filesink location="$TMP/m180_c.raw" >/dev/null 2>&1
  gst-launch-1.0 -q filesrc location="$TMP/m180.mov" ! qtdemux ! jpegdec ! video/x-raw,format=I420 ! filesink location="$TMP/m180_r.raw" >/dev/null 2>&1
  if [ -s "$TMP/m180_r.raw" ] && cmp -s "$TMP/m180_c.raw" "$TMP/m180_r.raw"; then
    echo "ok    cutepimjpegdec 320x180 layout equals jpegdec"; pass=$((pass+1))
  else echo "FAIL  cutepimjpegdec 320x180 layout differs from jpegdec"; fail=$((fail+1)); fi
fi
# Two fields in one buffer, as Avid and AVI1 files have them: a picture of both, not the first one.
if ffmpeg -v error -y -f lavfi -i testsrc2=size=320x120:rate=25 -frames:v 2 -c:v mjpeg -f image2pipe "$TMP/fields.jpg" </dev/null 2>/dev/null; then
  frames "filesrc location=$TMP/fields.jpg blocksize=9999999 ! image/jpeg,parsed=true,framerate=25/1,width=320,height=240,interlace-mode=interleaved ! cutepimjpegdec ! video/x-raw,height=240" 1 "interlaced Motion JPEG, both fields"
fi
for pf in "rgba" "rgb24 -color_trc bt709"; do   # the second is tagged with a gamma, which must not change the pixels
if ff -c:v png -pred mixed -pix_fmt $pf "$TMP/p.mov"; then
  used "$TMP/p.mov" cutepipngvdec "PNG video in MOV, ${pf%% *}"
  if gst-inspect-1.0 pngdec >/dev/null 2>&1; then
    gst-launch-1.0 -q filesrc location="$TMP/p.mov" ! qtdemux ! cutepipngvdec ! video/x-raw,format=RGBA ! filesink location="$TMP/p_c.raw" >/dev/null 2>&1
    gst-launch-1.0 -q filesrc location="$TMP/p.mov" ! qtdemux ! pngdec ! videoconvert ! video/x-raw,format=RGBA ! filesink location="$TMP/p_r.raw" >/dev/null 2>&1
    if [ -s "$TMP/p_r.raw" ] && cmp -s "$TMP/p_c.raw" "$TMP/p_r.raw"; then
      echo "ok    cutepipngvdec pixels equal pngdec, ${pf%% *}"; pass=$((pass+1))
    else echo "FAIL  cutepipngvdec pixels differ from pngdec, ${pf%% *}"; fail=$((fail+1)); fi
  fi
fi
done
ff -f gif "$TMP/a.gif" && used "$TMP/a.gif" cutepianimdec "animated GIF"
if ff -f apng "$TMP/a.apng" 2>/dev/null; then
  used "$TMP/a.apng" cutepianimdec "animated APNG"
  cp "$TMP/a.apng" "$TMP/named.png" && used "$TMP/named.png" cutepianimdec "animated APNG named .png"
  gst-launch-1.0 -q filesrc location="$TMP/a.apng" ! typefind ! cutepianimdec ! video/x-raw,format=RGBA ! filesink location="$TMP/ap.rgba" >/dev/null 2>&1
  ffmpeg -v error -y -i "$TMP/a.apng" -f rawvideo -pix_fmt rgba "$TMP/ap.ref" </dev/null
  if [ -s "$TMP/ap.ref" ] && cmp -s "$TMP/ap.rgba" "$TMP/ap.ref"; then
    echo "ok    animated APNG pixels equal FFmpeg's"; pass=$((pass+1))
  else echo "FAIL  animated APNG pixels differ from FFmpeg's"; fail=$((fail+1)); fi
fi
# Partly transparent pixels over changing ones, in patches: the blending must round as FFmpeg does.
if ffmpeg -v error -y -f lavfi -i "testsrc2=size=322x250:rate=20,format=rgba,geq=r='r(X,Y)':g='g(X,Y)':b='b(X,Y)':a='if(between(X,40+N*8,140+N*8),mod(X*3+Y+N*5,256),if(between(Y,30,60),255,0))'" -frames:v 12 -c:v apng -f apng "$TMP/fade.png" </dev/null 2>/dev/null; then
  gst-launch-1.0 -q filesrc location="$TMP/fade.png" ! typefind ! cutepianimdec ! video/x-raw,format=RGBA ! filesink location="$TMP/ap.rgba" >/dev/null 2>&1
  ffmpeg -v error -y -f apng -i "$TMP/fade.png" -f rawvideo -pix_fmt rgba "$TMP/ap.ref" </dev/null
  if [ -s "$TMP/ap.ref" ] && cmp -s "$TMP/ap.rgba" "$TMP/ap.ref"; then echo "ok    APNG with soft transparency, pixels equal FFmpeg's"; pass=$((pass+1))
  else echo "FAIL  APNG with soft transparency differs from FFmpeg's"; fail=$((fail+1)); fi
fi
ff -c:v libwebp -loop 0 "$TMP/a.webp" 2>/dev/null && used "$TMP/a.webp" cutepianimdec "animated WebP"
# WebP still larger than 4 KB (arrives in several buffers): RIFF size must be updated at EOS.
if ffmpeg -v error -y -f lavfi -i testsrc2=size=640x480 -frames:v 1 -c:v libwebp -quality 90 "$TMP/still.webp" </dev/null 2>/dev/null; then
  frames "filesrc location=$TMP/still.webp ! typefind ! cutepianimdec" 1 "WebP still (>4 KB)"
fi
# Animated AVIF (I420, compared with FFmpeg) and a lossless JPEG XL picture. In the AVIF, track 0 is the still cover.
for k in "avif 1 I420 yuv420p libaom-av1 -cpu-used 8 -frames:v 10" "jxl 0 RGBA rgba libjxl -distance 0 -frames:v 1"; do
  set -- $k; e=$1 track=$2 gf=$3 pf=$4 c=$5; shift 5
  if ff -c:v "$c" "$@" -pix_fmt "$pf" "$TMP/a.$e" 2>/dev/null; then
    gst-launch-1.0 -q filesrc location="$TMP/a.$e" ! typefind ! cutepianimdec ! video/x-raw,format=$gf ! filesink location="$TMP/i.raw" >/dev/null 2>&1
    ffmpeg -v error -y -i "$TMP/a.$e" -map 0:v:$track -fps_mode passthrough -pix_fmt "$pf" -f rawvideo "$TMP/i.ref" </dev/null
    if [ -s "$TMP/i.ref" ] && cmp -s "$TMP/i.raw" "$TMP/i.ref"; then echo "ok    $e pixels equal FFmpeg's"; pass=$((pass+1))
    else echo "FAIL  $e pixels differ from FFmpeg's"; fail=$((fail+1)); fi
  fi
done
# ffdec ELEMENT LABEL FILE ENCODER-OPTIONS...: autoplugged, and the pixels equal FFmpeg's own.
ffdec() {
  el=$1 label=$2 file="$TMP/$3"; shift 3
  if ! ff "$@" "$file" 2>/dev/null; then echo "skip  $label (this ffmpeg cannot encode it)"; return; fi
  used "$file" "$el" "$label"
  rm -f "$TMP/fd.raw"
  gst-launch-1.0 -q uridecodebin uri="file://$file" ! filesink location="$TMP/fd.raw" >/dev/null 2>&1
  ffmpeg -v error -y -i "$file" -fps_mode passthrough -f rawvideo "$TMP/fd.ref" </dev/null
  if [ -s "$TMP/fd.ref" ] && cmp -s "$TMP/fd.raw" "$TMP/fd.ref"; then echo "ok    $el pixels equal FFmpeg's"; pass=$((pass+1))
  else echo "FAIL  $el pixels differ from FFmpeg's"; fail=$((fail+1)); fi
}
if [ "$FFDEC_BUILT" -eq 1 ]; then
  ffdec cutepitheoradec "Theora in OGV" t.ogv -c:v libtheora -q:v 7
  ffdec cutepivp8dec "VP8 in WebM" vp8.webm -c:v libvpx -deadline realtime
  ffdec cutepivp9dec "VP9 in WebM" vp9.webm -c:v libvpx-vp9 -deadline realtime -cpu-used 8
  ffdec cutepimpeg2dec "MPEG-2 with B-frames in MKV" m2.mkv -c:v mpeg2video -bf 2 -q:v 4
  ffdec cutepimpeg4dec "MPEG-4 with B-frames in MKV" m4.mkv -c:v mpeg4 -bf 2 -q:v 4
  ffdec cutepiwmv2dec "WMV 8 in MKV" w.mkv -c:v wmv2 -q:v 4
  gst-inspect-1.0 asfdemux >/dev/null 2>&1 && ffdec cutepiwmv2dec "WMV 8 in ASF" w.wmv -c:v wmv2 -q:v 4
  ffdec cutepidnxhddec "DNxHR in MOV" dn.mov -c:v dnxhd -profile:v dnxhr_hq -pix_fmt yuv422p
  ffdec cutepiproresdec "ProRes HQ in MOV" pr.mov -c:v prores_ks -profile:v 3 -pix_fmt yuv422p10le
  ffdec cutepiproresdec "ProRes 4444 with alpha, 360x242" p4.mov -vf scale=360:242,format=yuva444p10le,colorchannelmixer=aa=0.5 -c:v prores_ks -profile:v 4 -pix_fmt yuva444p10le
  ffdec cutepiproresdec "ProRes 422 interlaced" pi.mov -c:v prores_ks -profile:v 2 -flags +ildct -pix_fmt yuv422p10le
  # Softer colours: with full ones the values overflow, and FFmpeg's C and SIMD code then disagree with each other.
  # Raspberry Pi OS's own FFmpeg (version ...+rpt) rounds 10-bit DNxHR differently from every other build: no reference.
  ffmpeg -version | head -1 | grep -q "+rpt" || \
    ffdec cutepidnxhddec "DNxHR HQX (10 bit), 360x242" dx.mov -vf scale=360:242,format=yuv422p10le,lutyuv=u=val/2+256:v=val/2+256 -c:v dnxhd -profile:v dnxhr_hqx -pix_fmt yuv422p10le
  ffdec cutepimpeg2dec "MPEG-2 interlaced" mi.mkv -c:v mpeg2video -flags +ildct+ilme -bf 2 -q:v 4
  ffdec cutepiffv1dec "FFV1 in MKV" f.mkv -c:v ffv1 -level 3
  ffdec cutepih264dec "H.264 wider than the hardware takes" h.mkv -vf scale=1936:240 -c:v libx264 -preset ultrafast -bf 2 -pix_fmt yuv420p
  ffdec cutepih264dec "H.264 High 10" h10.mkv -c:v libx264 -preset ultrafast -bf 2 -pix_fmt yuv420p10le
  ffdec cutepidxvdec "Resolume DXV in MOV" dxv.mov -c:v dxv -format dxt1
  ffdec cutepij2kdec "JPEG 2000 RGB in MOV" j2k.mov -c:v jpeg2000 -pix_fmt rgb24
  if gst-inspect-1.0 mxfdemux >/dev/null 2>&1 && ff -vf scale=2048:1080 -r 24 -c:v libopenjpeg -profile cinema2k -pix_fmt xyz12le -f mxf "$TMP/dcp.mxf" 2>/dev/null; then
    used "$TMP/dcp.mxf" cutepij2kdec "Cinema 2K DCP (XYZ12) in MXF"
    frames "filesrc location=$TMP/dcp.mxf ! mxfdemux ! cutepij2kdec ! video/x-raw,format=RGBA64_LE" 10 "Cinema 2K DCP to 16-bit RGB"
  fi
  ffdec cutepiutvideodec "Ut Video in MOV" utv.mov -c:v utvideo
  ffdec cutepiutvideodec "Ut Video in several slices" utv5.mov -c:v utvideo -slices 5
  ffdec cutepimagicyuvdec "MagicYUV in MOV" magy.mov -c:v magicyuv
  ffdec cutepimagicyuvdec "MagicYUV alpha in AVI" magya.avi -c:v magicyuv -pix_fmt gbrap
  ffdec cutepimagicyuvdec "MagicYUV in MKV" magy.mkv -c:v magicyuv
  ffdec cutepiutvideodec "Ut Video alpha in MOV" utva.mov -c:v utvideo -pix_fmt gbrap
  ffdec cutepiffv1dec "FFV1 16-bit alpha in MKV" fa16.mkv -c:v ffv1 -level 3 -pix_fmt yuva422p16le
  # Storage-order PTS (as in remuxed MKV/MP4/ASF): B-frame decoders must not drop frames.
  if ffmpeg -v error -y -i "$TMP/h10.mkv" -c copy -bsf:v "setts=pts=N*40:dts=N*40:time_base=1/1000" "$TMP/h10_badpts.mkv" </dev/null 2>/dev/null; then
    frames "filesrc location=$TMP/h10_badpts.mkv ! matroskademux ! h264parse ! cutepih264dec" 10 "H.264 with storage-order PTS"
  fi
  if ffmpeg -v error -y -i "$TMP/m2.mkv" -c copy -bsf:v "setts=pts=N*40:dts=N*40:time_base=1/1000" "$TMP/m2_badpts.mkv" </dev/null 2>/dev/null; then
    frames "filesrc location=$TMP/m2_badpts.mkv ! matroskademux ! mpegvideoparse ! cutepimpeg2dec" 10 "MPEG-2 with storage-order PTS"
  fi
  if ffmpeg -v error -y -i "$TMP/m4.mkv" -c copy -bsf:v "setts=pts=N*40:dts=N*40:time_base=1/1000" "$TMP/m4_badpts.mkv" </dev/null 2>/dev/null; then
    frames "filesrc location=$TMP/m4_badpts.mkv ! matroskademux ! cutepimpeg4dec" 10 "MPEG-4 with storage-order PTS"
  fi
  # HD VP8 tagged BT.709 in WebM: must keep container colorimetry (pure red stays ~255, not ~232).
  if ffmpeg -v error -y -f lavfi -i "color=red:size=320x240:rate=25,scale=out_color_matrix=bt709,format=yuv420p" -frames:v 2 -c:v libvpx -deadline realtime -colorspace bt709 -color_range tv "$TMP/vp8_709.webm" </dev/null 2>/dev/null; then
    r_val=$(gst-launch-1.0 -q filesrc location="$TMP/vp8_709.webm" ! matroskademux ! cutepivp8dec ! videoconvert ! video/x-raw,format=RGB ! filesink location=/dev/stdout 2>/dev/null | head -c 1 | od -An -tu1 | tr -d ' ')
    if [ -n "$r_val" ] && [ "$r_val" -ge 250 ]; then echo "ok    cutepivp8dec keeps WebM BT.709 colorimetry (R=$r_val)"; pass=$((pass+1))
    else echo "FAIL  cutepivp8dec lost WebM BT.709 colorimetry (R=${r_val:-?})"; fail=$((fail+1)); fi
  fi
  # ProRes 4444 in MKV: matroskademux uses format=4444 (not variant=4444), must stay 12-bit.
  if ffmpeg -v error -y -i "$TMP/p4.mov" -c copy "$TMP/p4.mkv" </dev/null 2>/dev/null; then
    if gst-launch-1.0 -v filesrc location="$TMP/p4.mkv" ! matroskademux ! cutepiproresdec ! fakesink 2>/dev/null | grep -q "A444_12LE"; then
      echo "ok    cutepiproresdec keeps 12-bit A444_12LE in MKV"; pass=$((pass+1))
    else echo "FAIL  cutepiproresdec dropped ProRes 4444 to 10-bit in MKV"; fail=$((fail+1)); fi
  fi
  ffdec cutepispeedhqdec "SpeedHQ in MOV" shq.mov -c:v speedhq
  ffdec cutepidvdec "DV in MOV" dv.mov -vf scale=720:576 -c:v dvvideo -pix_fmt yuv420p
  ffdec cutepidvdec "DVCPRO HD 720p in MOV" dvhd.mov -vf scale=960:720 -r 50 -c:v dvvideo -pix_fmt yuv422p
  ffdec cutepihuffyuvdec "HuffYUV in AVI" huff.avi -c:v huffyuv
  for el in cutepinotchlcdec cutepivc1dec cutepiwmv3dec cutepivvcdec; do
    if gst-inspect-1.0 --exists "$el" 2>/dev/null; then echo "ok    $el registered"; pass=$((pass+1))
    else echo "FAIL  $el not registered"; fail=$((fail+1)); fi
  done
  # Bottom field first, said only by the pictures: the deinterlacer must show them in that order.
  if gst-inspect-1.0 deinterlace >/dev/null 2>&1 && ff -vf setfield=bff -c:v mpeg2video -flags +ildct+ilme -field_order bb -q:v 4 "$TMP/bff.m2v" 2>/dev/null; then
    for e in cutepibob "deinterlace method=linear fields=all mode=interlaced"; do
      gst-launch-1.0 -q filesrc location="$TMP/bff.m2v" ! mpegvideoparse ! cutepimpeg2dec ! $e ! filesink location="$TMP/bff.${e%% *}" >/dev/null 2>&1; done
    if [ -s "$TMP/bff.deinterlace" ] && cmp -s "$TMP/bff.cutepibob" "$TMP/bff.deinterlace"; then echo "ok    cutepibob: bottom field first MPEG-2"; pass=$((pass+1))
    else echo "FAIL  cutepibob: bottom field first MPEG-2"; fail=$((fail+1)); fi
  fi
  # The aspect ratio changes on the way: the pictures still inside the decoder must come out.
  if ff -c:v mpeg2video -bf 2 -aspect 4:3 "$TMP/c1.m2v" 2>/dev/null && ff -c:v mpeg2video -bf 2 -aspect 16:9 "$TMP/c2.m2v" 2>/dev/null; then
    cat "$TMP/c1.m2v" "$TMP/c2.m2v" > "$TMP/c.m2v"
    frames "filesrc location=$TMP/c.m2v ! mpegvideoparse ! cutepimpeg2dec" 20 "MPEG-2 with a change of aspect ratio"
  fi
  # A still picture: Theora sends "same as before" packets, and each one is a frame to show.
  if ffmpeg -v error -y -f lavfi -i color=red:size=320x240:rate=25 -frames:v 10 -c:v libtheora "$TMP/tr.ogv" </dev/null 2>/dev/null; then
    frames "filesrc location=$TMP/tr.ogv ! oggdemux ! cutepitheoradec" "$(ffprobe -v error -count_packets -show_entries stream=nb_read_packets -of csv=p=0 "$TMP/tr.ogv")" "Theora repeated frames"
  fi
else echo "skip  FFmpeg-based decoders (no libavcodec/libavutil headers and no "make tuned" build)"; fi
if [ -f /usr/include/zlib.h ] && ${CC:-cc} -O2 -o "$TMP/sit" "$ROOT/tools/stream-inflate-test.c" -lz 2>/dev/null; then
  if r=$("$TMP/sit" 1500); then echo "ok    PNG decompressor against zlib ($r)"; pass=$((pass+1))
  else echo "FAIL  PNG decompressor against zlib ($r)"; fail=$((fail+1)); fi
fi
if gst-inspect-1.0 jpegenc >/dev/null 2>&1; then
  # A live camera: pictures must be shown when they are due, not a few frames later.
  r=$(gst-launch-1.0 -v videotestsrc is-live=true num-buffers=60 ! video/x-raw,format=I420,width=640,height=360,framerate=30/1 ! jpegenc ! jpegparse ! cutepimjpegdec ! fpsdisplaysink text-overlay=false video-sink="fakesink sync=true qos=true max-lateness=20000000" 2>/dev/null | grep -o 'rendered: [0-9]*, dropped: [0-9]*' | tail -1)
  d=${r##*: }
  if [ -n "$r" ] && [ "$d" -le 5 ]; then echo "ok    live Motion JPEG ($r)"; pass=$((pass+1))
  else echo "FAIL  live Motion JPEG (${r:-nothing shown})"; fail=$((fail+1)); fi
fi
if ff -c:v libsvtav1 -preset 12 "$TMP/v.mkv" 2>/dev/null || ff -c:v libaom-av1 -cpu-used 8 "$TMP/v.mkv" 2>/dev/null; then
  used "$TMP/v.mkv" cutepidav1ddec "AV1 in MKV"
  gst-launch-1.0 -q filesrc location="$TMP/v.mkv" ! matroskademux ! av1parse ! cutepidav1ddec ! filesink location="$TMP/v.raw" >/dev/null 2>&1
  ffmpeg -v error -y -i "$TMP/v.mkv" -f rawvideo -pix_fmt yuv420p "$TMP/v.ref" </dev/null
  if [ -s "$TMP/v.ref" ] && cmp -s "$TMP/v.raw" "$TMP/v.ref"; then echo "ok    cutepidav1ddec pixels equal FFmpeg's"; pass=$((pass+1))
  else echo "FAIL  cutepidav1ddec pixels differ from FFmpeg's"; fail=$((fail+1)); fi
  if command -v python3 >/dev/null 2>&1; then
    python3 - "$TMP" <<'PY'
import random, sys
d = open(sys.argv[1] + "/v.mkv", "rb").read()
for n in range(12):
    b = bytearray(d); r = random.Random(n)
    for _ in range(1 + n): b[r.randrange(len(b) // 4, len(b))] = r.randrange(256)
    open(f"{sys.argv[1]}/bad{n}.mkv", "wb").write(b)
PY
    bad=0
    for f in "$TMP"/bad*.mkv; do
      timeout 10 gst-launch-1.0 -q filesrc location="$f" ! matroskademux ! av1parse ! cutepidav1ddec ! fakesink >/dev/null 2>&1; [ $? -lt 124 ] || bad=$((bad+1))
    done
    if [ "$bad" -eq 0 ]; then echo "ok    12 damaged AV1 files, no crash or hang"; pass=$((pass+1)); else echo "FAIL  $bad damaged AV1 files crashed or hung"; fail=$((fail+1)); fi
  fi
else echo "skip  AV1 (no AV1 encoder in this ffmpeg)"; fi
if ff -pix_fmt yuv420p12le -c:v libaom-av1 -cpu-used 8 "$TMP/v12.mkv" 2>/dev/null; then
  frames "filesrc location=$TMP/v12.mkv ! matroskademux ! cutepidav1ddec ! video/x-raw,format=I420_12LE" 10 "AV1 12-bit"
fi
# Pixels, not just frame counts: the GIF decoder's output must equal FFmpeg's byte for byte.
if [ -f "$TMP/a.gif" ]; then
  gst-launch-1.0 -q filesrc location="$TMP/a.gif" ! typefind ! cutepianimdec ! video/x-raw,format=RGBA ! filesink location="$TMP/g.rgba" >/dev/null 2>&1
  ffmpeg -v error -y -i "$TMP/a.gif" -f rawvideo -pix_fmt rgba "$TMP/g.ref" </dev/null
  if [ -s "$TMP/g.ref" ] && cmp -s "$TMP/g.rgba" "$TMP/g.ref"; then echo "ok    animated GIF pixels equal FFmpeg's"; pass=$((pass+1))
  else echo "FAIL  animated GIF pixels differ from FFmpeg's"; fail=$((fail+1)); fi
fi
# A damaged file must end in an error, never a crash or an abort (exit status 128 and up is a signal):
# a 1x1 GIF whose frame says 65535 x 65535.
printf 'GIF89a\001\000\001\000\000\000\000\054\000\000\000\000\377\377\377\377\200\000\000\000\377\377\377\002\002\104\001\000\073' > "$TMP/bomb.gif"
( ulimit -v 4000000; timeout 60 gst-launch-1.0 -q filesrc location="$TMP/bomb.gif" ! typefind ! cutepianimdec ! fakesink >/dev/null 2>&1 )
rc=$?
if [ "$rc" -lt 128 ]; then echo "ok    GIF with an absurd frame size refused (exit $rc)"; pass=$((pass+1))
else echo "FAIL  GIF with an absurd frame size crashed the pipeline (exit $rc)"; fail=$((fail+1)); fi
# The same for an APNG whose frame sits at x = 0xffffffff (position + size wraps around) and a 65500 x 65500 JPEG.
if command -v python3 >/dev/null 2>&1; then
  python3 - "$TMP" <<'PY'
import struct, sys, zlib
def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
def fctl(n, w, h, x, y): return chunk(b"fcTL", struct.pack(">IIIIIHHBB", n, w, h, x, y, 1, 25, 0, 0))
data = zlib.compress(b"\0" + b"\1\2\3\4" * 2 + b"\0" + b"\1\2\3\4" * 2)
open(sys.argv[1] + "/wrap.apng", "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0))
    + chunk(b"acTL", struct.pack(">II", 2, 0)) + fctl(0, 2, 2, 0, 0) + chunk(b"IDAT", data)
    + fctl(1, 2, 2, 0xffffffff, 0xffffffff) + chunk(b"fdAT", struct.pack(">I", 2) + data) + chunk(b"IEND", b""))
open(sys.argv[1] + "/huge.jpg", "wb").write(b"\xff\xd8\xff\xc0\0\x11\x08" + struct.pack(">HH", 65500, 65500)
    + b"\3\1\x22\0\2\x11\0\3\x11\0\xff\xda\0\x0c\3\1\0\2\0\3\0\0\x3f\0" + b"\0" * 2000 + b"\xff\xd9")
PY
  for p in "wrap.apng ! typefind ! cutepianimdec" "huge.jpg ! jpegparse ! cutepimjpegdec"; do
    timeout 60 gst-launch-1.0 -q filesrc location="$TMP/"$p ! fakesink >/dev/null 2>&1
    rc=$?
    if [ "$rc" -lt 124 ]; then echo "ok    ${p%% *} refused or skipped (exit $rc)"; pass=$((pass+1))
    else echo "FAIL  ${p%% *} crashed or hung the pipeline (exit $rc)"; fail=$((fail+1)); fi
  done
fi
if ff -c:v hap "$TMP/h.mkv"; then
  used "$TMP/h.mkv" cutepiqtmkvparse "HAP in MKV"
  used "$TMP/h.mkv" cutepihapdec "HAP in MKV decoder"
  if gst-inspect-1.0 avdec_hap >/dev/null 2>&1; then
    gst-launch-1.0 -q filesrc location="$TMP/h.mkv" ! matroskademux ! cutepiqtmkvparse ! cutepihapdec ! video/x-raw,format=RGBx ! filesink location="$TMP/hap_c.raw" >/dev/null 2>&1
    gst-launch-1.0 -q filesrc location="$TMP/h.mkv" ! matroskademux ! cutepiqtmkvparse ! avdec_hap ! video/x-raw,format=RGBx ! filesink location="$TMP/hap_r.raw" >/dev/null 2>&1
    if [ -s "$TMP/hap_r.raw" ] && cmp -s "$TMP/hap_c.raw" "$TMP/hap_r.raw"; then
      echo "ok    cutepihapdec pixels equal avdec_hap"; pass=$((pass+1))
    else echo "FAIL  cutepihapdec pixels differ from avdec_hap"; fail=$((fail+1)); fi
  fi
fi
# QuickTime Animation from 480 lines up is decoded in bands
if gst-inspect-1.0 avdec_qtrle >/dev/null 2>&1; then
  for f in argb rgb24; do
    ff -s 1003x601 -c:v qtrle -pix_fmt $f "$TMP/qb.mov" || continue
    for d in cutepiqtrledec avdec_qtrle; do
      gst-launch-1.0 -q filesrc location="$TMP/qb.mov" ! qtdemux ! $d ! filesink location="$TMP/qb.$d" >/dev/null 2>&1
    done
    if [ -s "$TMP/qb.avdec_qtrle" ] && cmp -s "$TMP/qb.cutepiqtrledec" "$TMP/qb.avdec_qtrle"; then echo "ok    qtrle $f 1003x601 pixels equal avdec_qtrle"; pass=$((pass+1))
    else echo "FAIL  qtrle $f 1003x601 pixels differ from avdec_qtrle"; fail=$((fail+1)); fi
    rm -f "$TMP"/qb.*
  done
fi
# every kind of Hap, in pieces, and a width that ends inside a block
if gst-inspect-1.0 avdec_hap >/dev/null 2>&1; then
  for k in hap:320 hap_alpha:320 hap_q:320 hap:98 hap_q:98; do
    ffmpeg -v error -y -f lavfi -i testsrc2=size=320x240:rate=25 -frames:v 10 -vf "crop=${k#*:}:100" -c:v hap -format "${k%:*}" -chunks 4 -pix_fmt rgba "$TMP/hk.mov" </dev/null 2>/dev/null || { echo "skip  Hap ${k%:*} (this ffmpeg cannot encode it)"; continue; }
    for d in cutepihapdec avdec_hap; do
      gst-launch-1.0 -q filesrc location="$TMP/hk.mov" ! qtdemux ! $d ! filesink location="$TMP/hk.$d" >/dev/null 2>&1
    done
    if [ -s "$TMP/hk.avdec_hap" ] && cmp -s "$TMP/hk.cutepihapdec" "$TMP/hk.avdec_hap"; then echo "ok    ${k%:*} ${k#*:}x100 pixels equal avdec_hap"; pass=$((pass+1))
    else echo "FAIL  ${k%:*} ${k#*:}x100 pixels differ from avdec_hap"; fail=$((fail+1)); fi
    rm -f "$TMP"/hk.*
  done
fi
if ff -c:v qtrle -pix_fmt argb "$TMP/q.mov"; then
  used "$TMP/q.mov" cutepiqtrledec "QuickTime Animation (qtrle) in MOV"
  if gst-inspect-1.0 avdec_qtrle >/dev/null 2>&1; then
    gst-launch-1.0 -q filesrc location="$TMP/q.mov" ! qtdemux ! cutepiqtrledec ! video/x-raw,format=ARGB ! filesink location="$TMP/qr_ca.raw" >/dev/null 2>&1
    gst-launch-1.0 -q filesrc location="$TMP/q.mov" ! qtdemux ! avdec_qtrle ! video/x-raw,format=ARGB ! filesink location="$TMP/qr_ra.raw" >/dev/null 2>&1
    if [ -s "$TMP/qr_ra.raw" ] && cmp -s "$TMP/qr_ca.raw" "$TMP/qr_ra.raw"; then
      echo "ok    cutepiqtrledec ARGB pixels equal avdec_qtrle"; pass=$((pass+1))
    else echo "FAIL  cutepiqtrledec ARGB pixels differ from avdec_qtrle"; fail=$((fail+1)); fi
    gst-launch-1.0 -q filesrc location="$TMP/q.mov" ! qtdemux ! cutepiqtrledec ! video/x-raw,format=RGBA ! filesink location="$TMP/qr_cr.raw" >/dev/null 2>&1
    gst-launch-1.0 -q filesrc location="$TMP/q.mov" ! qtdemux ! avdec_qtrle ! videoconvert ! video/x-raw,format=RGBA ! filesink location="$TMP/qr_rr.raw" >/dev/null 2>&1
    if [ -s "$TMP/qr_rr.raw" ] && cmp -s "$TMP/qr_cr.raw" "$TMP/qr_rr.raw"; then
      echo "ok    cutepiqtrledec direct RGBA pixels equal avdec_qtrle + videoconvert"; pass=$((pass+1))
    else echo "FAIL  cutepiqtrledec direct RGBA pixels differ from reference"; fail=$((fail+1)); fi
  fi
fi
# CineForm needs the SDK library: built here, installed, or named in CUTEPI_CFHD_LIB.
SDK="$ROOT/codecs/cineform/cineform-sdk-aarch64/cineform-sdk"
: "${CUTEPI_CFHD_LIB:=/usr/local/lib/cutepi/libcutepi-cfhd.so}"
if [ -f "$CUTEPI_CFHD_LIB" ] && [ -d "${CINEFORM_SDK:-$SDK}/Common" ] && ff -c:v cfhd -pix_fmt yuv422p10le "$TMP/cf.mov" 2>/dev/null; then
  export CUTEPI_CFHD_LIB
  make -s -C "$ROOT/codecs/cineform/gstreamer-element" CINEFORM_SDK="${CINEFORM_SDK:-$SDK}" >/dev/null
  GST_PLUGIN_PATH="$ROOT/codecs/cineform/gstreamer-element:$GST_PLUGIN_PATH" gst-launch-1.0 -q filesrc location="$TMP/cf.mov" ! qtdemux ! cutepicfhddec ! video/x-raw,format=YUY2 ! filesink location="$TMP/cf.raw" >/dev/null 2>&1
  ffmpeg -v error -y -i "$TMP/cf.mov" -f rawvideo -pix_fmt yuv422p10le "$TMP/cf.ref" </dev/null
  # 8 bits are the 10 bits plus a dither of 0 to 3, cut
  if python3 - "$TMP/cf.raw" "$TMP/cf.ref" <<'PY'
import sys, array
a = open(sys.argv[1], "rb").read(); b = array.array("H", open(sys.argv[2], "rb").read())
n, bad = 320 * 240, 0
assert len(a) == 10 * 2 * n and len(b) == len(a)
for f in range(10):
    y, u, v = (b[2 * n * f + o:2 * n * f + e] for o, e in ((0, n), (n, n * 3 // 2), (n * 3 // 2, 2 * n)))
    p = a[2 * n * f:2 * n * (f + 1)]
    for got, want in ((p[0::2], y), (p[1::4], u), (p[3::4], v)):
        bad += sum(g != min(w + 3 >> 2, 255) and g != w >> 2 for g, w in zip(got, want))
sys.exit(bad > 0)
PY
  then echo "ok    cutepicfhddec pixels are FFmpeg's, dithered"; pass=$((pass+1))
  else echo "FAIL  cutepicfhddec pixels differ from FFmpeg's"; fail=$((fail+1)); fi
else echo "skip  CineForm (no libcutepi-cfhd.so, SDK headers or encoder)"; fi
ff -c:v dnxhd -profile:v dnxhr_lb -pix_fmt yuv422p "$TMP/d.mkv" && used "$TMP/d.mkv" cutepiqtmkvparse "DNxHR in MKV"

if command -v python3 >/dev/null 2>&1 && gst-inspect-1.0 souphttpsrc >/dev/null 2>&1; then
  python3 - "$TMP" "$TMP/port" >/dev/null 2>&1 << 'PY' &
import os, sys, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root, port_file = sys.argv[1], sys.argv[2]

class RangeHandler(BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def do_GET(self):
        name = os.path.basename(self.path.split("?", 1)[0])
        path = os.path.join(root, name)
        if not os.path.isfile(path):
            self.send_error(404); return
        with open(path, "rb") as f:
            data = f.read()
        if self.path.startswith("/stall/"):      # half of the file, then nothing more
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data[:len(data) // 2])
            self.wfile.flush()
            time.sleep(60)
            return
        rng = self.headers.get("Range")
        if rng and rng.startswith("bytes="):
            spec = rng[6:].split(",", 1)[0]
            s_str, e_str = spec.split("-", 1)
            start = int(s_str) if s_str else max(0, len(data) - int(e_str))
            end = int(e_str) if (e_str and s_str) else len(data) - 1
            end = min(end, len(data) - 1)
            if start > end or start < 0:
                self.send_response(416); self.end_headers(); return
            chunk = data[start:end + 1]
            self.send_response(206)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
            self.send_header("Content-Length", str(len(chunk)))
            self.end_headers()
            self.wfile.write(chunk)
        else:
            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

srv = ThreadingHTTPServer(("127.0.0.1", 0), RangeHandler)
tmp_port = port_file + ".tmp"
with open(tmp_port, "w") as f:
    f.write(str(srv.server_address[1]) + "\n")
    f.flush()
os.replace(tmp_port, port_file)
srv.serve_forever()
PY
  HTTP_PID=$!
  i=0
  while [ ! -s "$TMP/port" ] && [ "$i" -lt 30 ]; do sleep 0.1; i=$((i+1)); done
  if [ -s "$TMP/port" ]; then
    PORT=$(cat "$TMP/port")
    if python3 -c 'import ctypes; ctypes.CDLL("libcurl.so.4")' 2>/dev/null; then
      if [ -f "$TMP/h.mkv" ]; then
        used_uri "http://127.0.0.1:$PORT/h.mkv" cutepiqtmkvparse "HAP in MKV over HTTP"
        gst-launch-1.0 -q filesrc location="$TMP/h.mkv" ! matroskademux ! cutepiqtmkvparse ! avdec_hap ! filesink location="$TMP/h_f.raw" >/dev/null 2>&1
        gst-launch-1.0 -q souphttpsrc location="http://127.0.0.1:$PORT/h.mkv" ! matroskademux ! cutepiqtmkvparse ! avdec_hap ! filesink location="$TMP/h_h.raw" >/dev/null 2>&1
        if [ -s "$TMP/h_f.raw" ] && cmp -s "$TMP/h_f.raw" "$TMP/h_h.raw"; then
          echo "ok    HAP HTTP pixels equal file://"; pass=$((pass+1))
        else echo "FAIL  HAP HTTP pixels differ from file://"; fail=$((fail+1)); fi
      fi
      if [ -f "$TMP/d.mkv" ]; then
        used_uri "http://127.0.0.1:$PORT/d.mkv" cutepiqtmkvparse "DNxHR in MKV over HTTP"
        gst-launch-1.0 -q filesrc location="$TMP/d.mkv" ! matroskademux ! cutepiqtmkvparse ! avdec_dnxhd ! filesink location="$TMP/d_f.raw" >/dev/null 2>&1
        gst-launch-1.0 -q souphttpsrc location="http://127.0.0.1:$PORT/d.mkv" ! matroskademux ! cutepiqtmkvparse ! avdec_dnxhd ! filesink location="$TMP/d_h.raw" >/dev/null 2>&1
        if [ -s "$TMP/d_f.raw" ] && cmp -s "$TMP/d_f.raw" "$TMP/d_h.raw"; then
          echo "ok    DNxHR HTTP pixels equal file://"; pass=$((pass+1))
        else echo "FAIL  DNxHR HTTP pixels differ from file://"; fail=$((fail+1)); fi
      fi
    else
      echo "skip  HTTP Range cutepiqtmkvparse (no libcurl.so.4)"
    fi
    [ -f "$TMP/a.gif" ] && frames "souphttpsrc location=http://127.0.0.1:$PORT/a.gif ! typefind ! cutepianimdec" 10 "animated GIF over HTTP"
    [ -f "$TMP/a.webp" ] && frames "souphttpsrc location=http://127.0.0.1:$PORT/a.webp ! typefind ! cutepianimdec" 10 "animated WebP over HTTP"
    [ -f "$TMP/a.apng" ] && frames "souphttpsrc location=http://127.0.0.1:$PORT/a.apng ! typefind ! cutepianimdec" 10 "animated APNG over HTTP"
    # Stopping while the server has gone quiet must not hang (Ctrl-C after 2 s, killed after 6 more).
    for f in a.gif a.apng a.webp; do
      [ -f "$TMP/$f" ] || continue
      timeout -s INT -k 6 2 gst-launch-1.0 -q souphttpsrc location="http://127.0.0.1:$PORT/stall/$f" ! typefind ! cutepianimdec ! fakesink >/dev/null 2>&1
      rc=$?
      if [ "$rc" -ne 137 ]; then echo "ok    $f: stops while the server stalls"; pass=$((pass+1))
      else echo "FAIL  $f: hangs when stopped while the server stalls"; fail=$((fail+1)); fi
    done
  else
    echo "FAIL  localhost HTTP test server failed to start"; fail=$((fail+1))
  fi
else
  echo "skip  HTTP streaming checks (need python3 and souphttpsrc)"
fi
CFHD=${CUTEPI_CFHD_LIB:-/usr/local/lib/cutepi/libcutepi-cfhd.so}
if [ -f "$CFHD" ] && make -s -C "$ROOT/codecs/cineform/gstreamer-element" >/dev/null 2>&1; then
  if ff -s 640x480 -c:v cfhd -pix_fmt yuv422p10le "$TMP/c.mov"; then
    export CUTEPI_CFHD_LIB="$CFHD" GST_PLUGIN_PATH="$GST_PLUGIN_PATH:$ROOT/codecs/cineform/gstreamer-element"
    c="filesrc location=$TMP/c.mov ! qtdemux ! cutepicfhddec"
    used "$TMP/c.mov" cutepicfhddec "CineForm in MOV"
    frames "$c ! fakesink $c ! fakesink $c" 10 "CineForm: three streams at once"
  fi
else echo "skip  CineForm (no $CFHD, or the SDK headers are missing)"; fi
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]

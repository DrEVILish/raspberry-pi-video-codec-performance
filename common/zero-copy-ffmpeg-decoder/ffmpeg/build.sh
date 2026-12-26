#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# Builds the private FFmpeg that "make tuned" links into the plugin: FFmpeg 8.1.4, only the decoders used here, LGPL only,
# compiled for the CPU of the Pi 4, plus the NEON code in aarch64/ and cutepi.patch. Installs nothing.
# Usage: build.sh [ffmpeg-8.1.4.tar.xz]   (downloads it when not given). The result is in ffmpeg/build/.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
sha=8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac
tar=${1:-$here/ffmpeg-8.1.4.tar.xz}
[ -f "$tar" ] || { curl -fL https://ffmpeg.org/releases/ffmpeg-8.1.4.tar.xz -o "$tar.part" && mv "$tar.part" "$tar"; }
echo "$sha  $tar" | sha256sum -c -
rm -rf "$here/build"
mkdir "$here/build"
tar xf "$tar" -C "$here/build" --strip-components=1
cp "$here"/aarch64/*.c "$here/build/libavcodec/aarch64/"
cd "$here/build"
patch -p1 < ../cutepi.patch
cpu=; [ "$(uname -m)" != aarch64 ] || cpu="${CPU_FLAGS:--mcpu=cortex-a72}"
asm=; case "$(uname -m)" in x86_64|i?86) command -v nasm >/dev/null || asm=--disable-x86asm ;; esac
./configure --disable-everything --disable-programs --disable-doc --disable-network --disable-autodetect --disable-debug \
  --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale --disable-swresample --enable-pic \
  --optflags="-O3 $cpu" $asm \
  --enable-decoder=theora,vp8,vp9,mpeg1video,mpeg2video,mpeg4,wmv2,dnxhd,prores,ffv1,h264,notchlc,dxv,vc1,wmv3,jpeg2000,utvideo,magicyuv,speedhq,dvvideo,huffyuv,vvc
make -j"$(nproc)"

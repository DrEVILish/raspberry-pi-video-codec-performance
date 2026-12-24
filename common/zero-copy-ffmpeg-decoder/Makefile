# SPDX-License-Identifier: LGPL-2.1-or-later
# cutepi*dec (FFmpeg decoders without the extra frame copy) as one GStreamer plugin. See README.md and ../../tools/plugin.mk.
#   make         uses the system's FFmpeg
#   make tuned   builds a private, faster FFmpeg (ffmpeg/build.sh, about 5 minutes on a Pi 4) and links it in
PLUGIN := libgstcutepiffdec.so
SRCS := ffdec.c
ELEMENT := cutepivp8dec
FF := ffmpeg/build
ifneq ($(wildcard $(FF)/libavcodec/libavcodec.a),)
PKGS := gstreamer-1.0 gstreamer-video-1.0
DEFS := -I$(FF)
LDLIBS := $(FF)/libavcodec/libavcodec.a $(FF)/libavutil/libavutil.a -Wl,-Bsymbolic -Wl,--exclude-libs,ALL
ifneq ($(shell find ffmpeg/cutepi.patch ffmpeg/aarch64 ffmpeg/build.sh -newer $(FF)/libavcodec/libavcodec.a),)
$(warning ffmpeg/ changed since the last "make tuned": run it again)
endif
else
PKGS := gstreamer-1.0 gstreamer-video-1.0 libavcodec libavutil
endif
all:
include ../../tools/plugin.mk

.PHONY: tuned
tuned:
	ffmpeg/build.sh
	rm -f $(PLUGIN)
	$(MAKE) all

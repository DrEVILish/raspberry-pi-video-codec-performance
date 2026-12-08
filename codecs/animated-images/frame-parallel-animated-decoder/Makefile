# SPDX-License-Identifier: LGPL-2.1-or-later
# cutepianimdec as a standalone GStreamer plugin. See README.md in this folder, and ../../../tools/plugin.mk for the targets.
PLUGIN := libgstcutepianimdec.so
SRCS := animdec.c
PKGS := gstreamer-1.0 gstreamer-video-1.0 gstreamer-app-1.0
ELEMENT := cutepianimdec
DEFS := -Iinclude -I../../av1/dav1d-decoder/include   # dav1d headers: one copy, in the AV1 plugin folder
include ../../../tools/plugin.mk

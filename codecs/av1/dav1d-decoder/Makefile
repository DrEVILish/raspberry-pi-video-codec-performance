# SPDX-License-Identifier: LGPL-2.1-or-later
# cutepidav1ddec as a standalone GStreamer plugin. See README.md in this folder, and ../../../tools/plugin.mk for the targets.
PLUGIN := libgstcutepidav1d.so
SRCS := av1dec.c
PKGS := gstreamer-1.0 gstreamer-video-1.0
ELEMENT := cutepidav1ddec
DEFS := -DAV1DEC_PLUGIN -Iinclude
include ../../../tools/plugin.mk

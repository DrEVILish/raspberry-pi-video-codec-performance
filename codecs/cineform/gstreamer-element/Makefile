# SPDX-License-Identifier: LGPL-2.1-or-later
# cutepicfhddec as a standalone GStreamer plugin. See README.md in this folder, and ../../../tools/plugin.mk for the targets.
# the 4:2:2 decoder (cfhd_fast.h) gains a fifth from its loops being unrolled
CFLAGS ?= -O3 -g
PLUGIN := libgstcutepicfhd.so
SRCS := cfhd.c
PKGS := gstreamer-1.0 gstreamer-video-1.0 gstreamer-app-1.0
ELEMENT := cutepicfhddec
CINEFORM_SDK ?= ../cineform-sdk-aarch64/cineform-sdk
DEFS := -DCFHD_PLUGIN -I$(CINEFORM_SDK)/Common
include ../../../tools/plugin.mk

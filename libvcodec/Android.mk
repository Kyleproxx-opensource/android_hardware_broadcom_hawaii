#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := \
    H264Syntax.cpp H264Hw.cpp H264Decoder.cpp \
    Mpeg4Syntax.cpp Mpeg4Tables.cpp Mpeg4Warp.cpp Mpeg4Rewriter.cpp \
    Mpeg4Decoder.cpp \
    VceHw.cpp
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_CLANG := true
LOCAL_MODULE := libhawaii_vdec
LOCAL_MODULE_TAGS := optional
include $(BUILD_STATIC_LIBRARY)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := H264Encoder.cpp RateControl.cpp VceHw.cpp
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_CLANG := true
LOCAL_MODULE := libhawaii_h264enc
LOCAL_MODULE_TAGS := optional
include $(BUILD_STATIC_LIBRARY)

include $(call all-makefiles-under,$(LOCAL_PATH))

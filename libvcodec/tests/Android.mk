#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := omxdec.cpp
LOCAL_C_INCLUDES := frameworks/native/include/media/openmax
LOCAL_SHARED_LIBRARIES := libuip libdl
LOCAL_CFLAGS := -Wall -Werror
LOCAL_LDFLAGS := -Wl,--export-dynamic
LOCAL_MODULE := omxdec
LOCAL_MODULE_TAGS := tests
include $(BUILD_EXECUTABLE)

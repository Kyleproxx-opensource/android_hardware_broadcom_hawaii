#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := omxdec.cpp
LOCAL_C_INCLUDES := frameworks/native/include/media/openmax
LOCAL_SHARED_LIBRARIES := libuip libdl
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_LDFLAGS := -Wl,--export-dynamic
LOCAL_MODULE := omxdec
LOCAL_MODULE_TAGS := tests
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := omxenc.cpp
LOCAL_C_INCLUDES := frameworks/native/include/media/openmax
LOCAL_SHARED_LIBRARIES := libuip libdl
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_LDFLAGS := -Wl,--export-dynamic
LOCAL_MODULE := omxenc
LOCAL_MODULE_TAGS := tests
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := h264dec.cpp
LOCAL_STATIC_LIBRARIES := libhawaii_h264dec
LOCAL_SHARED_LIBRARIES := libuip liblog libcutils
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_MODULE := h264dec
LOCAL_MODULE_TAGS := tests
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := h264enc.cpp
LOCAL_STATIC_LIBRARIES := libhawaii_h264enc
LOCAL_SHARED_LIBRARIES := libuip liblog libcutils
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_MODULE := h264enc
LOCAL_MODULE_TAGS := tests
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := codectest.cpp
LOCAL_C_INCLUDES := frameworks/native/include/media/openmax
LOCAL_SHARED_LIBRARIES := libbinder libgui libmedia libstagefright libstagefright_foundation \
        libutils
LOCAL_MODULE := codectest
LOCAL_MODULE_TAGS := tests
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_SRC_FILES := mcenc.cpp
LOCAL_C_INCLUDES := frameworks/av/media/libstagefright frameworks/native/include/media/openmax
LOCAL_SHARED_LIBRARIES := libstagefright libstagefright_foundation libmedia libbinder libgui \
        libutils libcutils liblog
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_MODULE := mcenc
LOCAL_MODULE_TAGS := tests
include $(BUILD_EXECUTABLE)

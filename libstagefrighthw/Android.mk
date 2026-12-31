LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)

LOCAL_SRC_FILES := \
    HawaiiOMXPlugin.cpp \
    H264EncoderComponent.cpp \
    VideoDecoderComponent.cpp

LOCAL_CFLAGS += $(PV_CFLAGS_MINUS_VISIBILITY) -std=gnu++11 -Wno-unused-parameter

LOCAL_C_INCLUDES:= \
      $(TOP)/frameworks/native/include/media/openmax \
      $(TOP)/frameworks/native/include/media/hardware \
      $(TOP)/system/core/include \
      $(TOP)/frameworks/av/media/libstagefright \
      $(TOP)/frameworks/av/media/libstagefright/include \

LOCAL_STATIC_LIBRARIES := libhawaii_vdec libhawaii_h264enc

LOCAL_SHARED_LIBRARIES :=    \
        libhardware          \
        libstagefright_omx   \
        libuip               \
        libbinder            \
        libutils             \
        libcutils            \
        liblog               \
        libui                \
	libstagefright_foundation

LOCAL_MODULE := libstagefrighthw
LOCAL_PROPRIETARY_MODULE := true

LOCAL_MODULE_TAGS := optional
include $(BUILD_SHARED_LIBRARY)

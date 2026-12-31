LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)

LOCAL_SRC_FILES := \
    BrcmOMXPlugin.cpp \
    H264DecoderComponent.cpp \
    H264EncoderComponent.cpp

LOCAL_CFLAGS += $(PV_CFLAGS_MINUS_VISIBILITY) -std=gnu++11 -Wno-unused-parameter

LOCAL_C_INCLUDES:= \
      $(TOP)/frameworks/native/include/media/openmax \
      $(TOP)/frameworks/native/include/media/hardware \
      $(TOP)/system/core/include \
      $(TOP)/frameworks/av/media/libstagefright \
      $(TOP)/frameworks/av/media/libstagefright/include \

LOCAL_STATIC_LIBRARIES := libhawaii_h264dec libhawaii_h264enc

LOCAL_SHARED_LIBRARIES :=    \
        libhardware          \
        libstagefright_omx   \
        libuip               \
        libbinder            \
        libutils             \
        libcutils            \
        liblog               \
        libui                \
        libdl                \
	libstagefright_foundation

LOCAL_MODULE := libstagefrighthw

LOCAL_MODULE_TAGS := optional
include $(BUILD_SHARED_LIBRARY)

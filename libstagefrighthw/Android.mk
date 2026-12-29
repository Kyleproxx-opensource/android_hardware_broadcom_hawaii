LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)

LOCAL_SRC_FILES := \
    BrcmOMXPlugin.cpp

LOCAL_CFLAGS += $(PV_CFLAGS_MINUS_VISIBILITY) -std=gnu++11

LOCAL_C_INCLUDES:= \
      $(TOP)/frameworks/native/include/media/openmax \
      $(TOP)/frameworks/native/include/media/hardware \
      $(TOP)/system/core/include \

LOCAL_SHARED_LIBRARIES :=    \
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

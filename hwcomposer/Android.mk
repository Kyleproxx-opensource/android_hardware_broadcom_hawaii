LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := hwcomposer.hawaii
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := hwcomposer.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)/../gralloc system/core/libsync/include
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_SHARED_LIBRARIES := libuip liblog libcutils libhardware libEGL libsync
include $(BUILD_SHARED_LIBRARY)

# Differential test against the vendor binary, see tests/run.sh
include $(CLEAR_VARS)
LOCAL_MODULE := libhwc_env
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/hwc_env.cpp
LOCAL_CFLAGS := -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
LOCAL_C_INCLUDES := $(LOCAL_PATH)/../gralloc
LOCAL_SHARED_LIBRARIES := liblog libcutils
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := hwc_hawaii_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/difftest.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)/../gralloc
LOCAL_SHARED_LIBRARIES := libdl libcutils
include $(BUILD_EXECUTABLE)

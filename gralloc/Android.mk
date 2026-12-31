LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := gralloc.hawaii
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := gralloc.cpp
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_SHARED_LIBRARIES := libuip liblog libcutils
include $(BUILD_SHARED_LIBRARY)

# Differential test against the vendor binary, see tests/run.sh
include $(CLEAR_VARS)
LOCAL_MODULE := libuip_mock
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/uip_mock.cpp
LOCAL_SHARED_LIBRARIES := liblog libcutils
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := gralloc_hawaii_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/difftest.cpp
LOCAL_SHARED_LIBRARIES := libdl libcutils
include $(BUILD_EXECUTABLE)

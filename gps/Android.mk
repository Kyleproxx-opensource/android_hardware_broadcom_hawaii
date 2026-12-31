LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := gps.hawaii
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := gps.cpp message.cpp
LOCAL_SHARED_LIBRARIES := liblog
LOCAL_CFLAGS := -O2 -Wall -Wextra -Werror -Wno-unused-parameter
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := gps_test
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/gps_test.cpp message.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)
LOCAL_SHARED_LIBRARIES := liblog libdl
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)

LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := audio.primary.hawaii
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := audio_hw.c sound.c
LOCAL_C_INCLUDES := external/tinyalsa/include
LOCAL_SHARED_LIBRARIES := liblog libcutils libtinyalsa libm
LOCAL_CFLAGS := -std=gnu99 -O2 -Wall -Wextra -Werror -Wno-unused-parameter
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := audio_loop_test
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/audio_loop_test.cpp
LOCAL_SHARED_LIBRARIES := libmedia libutils libbinder liblog
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)

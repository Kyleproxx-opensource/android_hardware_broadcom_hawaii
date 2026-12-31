LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := libcapi2
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := capi2.c formats.c
LOCAL_SHARED_LIBRARIES := librpc
LOCAL_CFLAGS := -std=gnu99 -O2 -fvisibility=hidden -Wall -Wextra -Werror -Wno-unused-parameter
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := capi2_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/capi2_difftest.c
LOCAL_SHARED_LIBRARIES := libcapi2 librpc libdl
LOCAL_CFLAGS := -std=gnu99 -Wall -Wextra -Werror -Wno-unused-parameter
LOCAL_LDFLAGS := -rdynamic
include $(BUILD_EXECUTABLE)

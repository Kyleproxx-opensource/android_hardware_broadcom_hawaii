LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := librpc
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := device.c messages.c xdr.c
LOCAL_SHARED_LIBRARIES := liblog
LOCAL_CFLAGS := -std=gnu99 -O2 -fvisibility=hidden -Wall -Wextra -Werror -Wno-unused-parameter
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := rpc_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/rpc_difftest.c
LOCAL_SHARED_LIBRARIES := librpc libdl
LOCAL_CFLAGS := -std=gnu99 -Wall -Wextra -Werror -Wno-unused-parameter
LOCAL_LDFLAGS := -rdynamic
include $(BUILD_EXECUTABLE)

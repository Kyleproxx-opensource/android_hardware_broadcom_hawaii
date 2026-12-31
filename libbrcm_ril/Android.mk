LOCAL_PATH := $(call my-dir)

ril_src := calls.c data.c device.c emergency.c gps.c hex.c imei.c mode.c modem.c network.c \
    pin.c radio.c ril.c search.c services.c sim.c sim_files.c sms.c text.c toolkit.c ussd.c
ril_cflags := -std=gnu99 -O2 -fvisibility=hidden -Wall -Wextra -Werror -Wno-unused-parameter \
    -Wno-gnu-zero-variadic-macro-arguments -DRIL_SHLIB -DANDROID_MULTI_SIM -DANDROID_SIM_COUNT_2
ril_libs := libcapi2 librpc liblog libcutils libnetutils libdl libcrypto

include $(CLEAR_VARS)
LOCAL_MODULE := libbrcm_ril
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := $(ril_src)
LOCAL_C_INCLUDES := hardware/ril/include
LOCAL_SHARED_LIBRARIES := $(ril_libs)
LOCAL_CFLAGS := $(ril_cflags)
include $(BUILD_SHARED_LIBRARY)

# For development
include $(CLEAR_VARS)
LOCAL_MODULE := libbrcm_ril_imei_test
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := tests/imei_test.c
LOCAL_C_INCLUDES := hardware/ril/include
LOCAL_SHARED_LIBRARIES := liblog libcrypto
LOCAL_CFLAGS := $(ril_cflags)
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := libbrcm_ril_request_test
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := $(filter-out data.c gps.c sim_files.c toolkit.c,$(ril_src)) tests/request_test.c
LOCAL_C_INCLUDES := hardware/ril/include
LOCAL_SHARED_LIBRARIES := $(ril_libs)
LOCAL_CFLAGS := $(ril_cflags) -DRIL_INIT=open_RIL_Init
include $(BUILD_EXECUTABLE)

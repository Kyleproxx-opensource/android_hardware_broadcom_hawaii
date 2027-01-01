LOCAL_PATH := $(call my-dir)

# Open replacement for Broadcom's libuip.so
include $(CLEAR_VARS)
LOCAL_MODULE := libuip
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_TAGS := optional
LOCAL_WHOLE_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := libuip_open
LOCAL_C_INCLUDES := system/memory/libion/kernel-headers
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := ion.cpp pool.cpp mem.cpp mm.cpp image.cpp arm.cpp isp.cpp qpu.cpp v3d.cpp generic.cpp
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter -Wno-unused-private-field
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware
include $(BUILD_STATIC_LIBRARY)

# These compare with a copy of the vendor's binary on the phone: uip_ion_difftest <path>
include $(CLEAR_VARS)
LOCAL_MODULE := uip_ion_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/ion_difftest.cpp
LOCAL_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libdl
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := uip_mem_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/mem_difftest.cpp
LOCAL_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := uip_mm_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/mm_difftest.cpp
LOCAL_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := uip_image_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/image_difftest.cpp
LOCAL_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := uip_isp_capture
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/isp_capture.cpp
LOCAL_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl
LOCAL_CFLAGS := -DWITH_OURS
LOCAL_LDFLAGS := -rdynamic
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := uip_isp_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/isp_difftest.cpp
LOCAL_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := uip_v3d_difftest
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/v3d_difftest.cpp
LOCAL_STATIC_LIBRARIES := libuip_open
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl
include $(BUILD_EXECUTABLE)

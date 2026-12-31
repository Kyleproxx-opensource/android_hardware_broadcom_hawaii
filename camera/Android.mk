LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := camera.hawaii
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := module.cpp Camera.cpp Frame.cpp Jpeg.cpp Sensor.cpp Settings.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)/../gralloc external/libjpeg-turbo external/libyuv/files/include \
    frameworks/native/include/media/hardware
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
LOCAL_STATIC_LIBRARIES := libyuv_static
LOCAL_SHARED_LIBRARIES := libuip liblog libcutils libutils libhardware libcamera_client libjpeg
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := camera_convert_test
LOCAL_MODULE_TAGS := tests
LOCAL_SRC_FILES := tests/convert_test.cpp Frame.cpp Jpeg.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH) $(LOCAL_PATH)/../gralloc external/libjpeg-turbo \
    external/libyuv/files/include
LOCAL_STATIC_LIBRARIES := libyuv_static
LOCAL_SHARED_LIBRARIES := libuip liblog libcutils libutils libhardware libjpeg
include $(BUILD_EXECUTABLE)

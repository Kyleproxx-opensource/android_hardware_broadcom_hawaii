/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Private V4L2 interface of the Broadcom/Samsung camera drivers, see
 * include/linux/videodev2_brcm.h in the kernel.
 */
#ifndef HAWAII_V4L2_BRCM_H
#define HAWAII_V4L2_BRCM_H

#include <linux/videodev2.h>

enum {
    CID_BRCM_BASE           = 0x08000000,
    CID_SCENEMODE           = CID_BRCM_BASE + 7,    /* read: scene in use */
    CID_CAPTURE             = CID_BRCM_BASE + 31,
    CID_SCENE_MODE          = CID_BRCM_BASE + 71,
    CID_FLASH_MODE          = CID_BRCM_BASE + 72,
    CID_BRIGHTNESS          = CID_BRCM_BASE + 73,
    CID_WHITE_BALANCE       = CID_BRCM_BASE + 74,
    CID_EFFECT              = CID_BRCM_BASE + 75,
    CID_ISO                 = CID_BRCM_BASE + 76,
    CID_METERING            = CID_BRCM_BASE + 77,
    CID_TOUCH_AF_AREA       = CID_BRCM_BASE + 83,   /* value: touch_area * */
    CID_SET_AUTO_FOCUS      = CID_BRCM_BASE + 95,
    CID_AEAWB_LOCK          = CID_BRCM_BASE + 97,
    CID_FOCUS_MODE          = CID_BRCM_BASE + 101,
    CID_AUTO_FOCUS_RESULT   = CID_BRCM_BASE + 105,
    CID_FRAME_RATE          = CID_BRCM_BASE + 106,
    CID_ANTI_BANDING        = CID_BRCM_BASE + 107,
    CID_SET_AF_PREFLASH     = CID_BRCM_BASE + 128,
    CID_CAPTURE_DONE        = CID_BRCM_BASE + 129,
    CID_AE_STABLE_RESULT    = CID_BRCM_BASE + 130,
    CID_EXIF_SENSOR_INFO    = CID_BRCM_BASE + 131,  /* value: exif_sensor_info * */
    CID_GET_ESD_STATUS      = CID_BRCM_BASE + 132,
    CID_ESD_RESTART         = CID_BRCM_BASE + 133,
    CID_INITIALIZE          = CID_BRCM_BASE + 134,
    CID_SET_MODE            = CID_BRCM_BASE + 136,
};

enum { SCENE_NIGHT = 3 };
enum { FLASH_MAIN_OFF = 6 };
enum { EV_DEFAULT = 5 };
enum { AF_OFF = 1, AF_ON = 2, AF_1ST_CANCEL = 4, AF_2ND_CANCEL = 5 };
enum { AF_STATUS_FOCUSED = 0, AF_STATUS_FAILED = 1, AF_STATUS_SEARCHING = 2 };
enum { FRAME_RATE_AUTO = 1 };
enum { AE_AWB_UNLOCKED = 1, AE_LOCKED = 2, AWB_LOCKED = 3, AE_AWB_LOCKED = 4 };

/* CID_SET_MODE */
enum CameraMode { MODE_PREVIEW = 1, MODE_CAMCORDER = 2, MODE_CAPTURE = 3 };

/* v4l2_input.status */
enum { INPUT_HFLIP = 0x10, INPUT_VFLIP = 0x20, INPUT_BACK = 0x40 };

/* size of the outer autofocus window of the s5k4ecgx driver */
enum { AF_WINDOW_W = 512, AF_WINDOW_H = 426 };

struct touch_area {
    int left, top, width, height, weight;
};

struct sensor_optical_info {
    struct v4l2_fract hor_angle, ver_angle;
    int focus_distance[3];          /* cm, -1: infinity */
    struct v4l2_fract focal_length; /* mm */
};
#define VIDIOC_SENSOR_G_OPTICAL_INFO \
        _IOR('V', BASE_VIDIOC_PRIVATE + 8, struct sensor_optical_info)

struct exif_sensor_info {
    char software[20], make[20], model[20];
    char exposureTime[20], fNumber[20], exposureProgram[20], isoSpeedRating[20];
    char shutterSpeed[20], aperture[20], brightness[20], exposureBias[20];
    char maxLensAperture[20], flash[20], focalLength[20], userComments[30];
    char colorSpace[20], contrast[20], saturation[20], sharpness[20];
};

static_assert(sizeof(struct sensor_optical_info) == 36, "kernel ABI");
static_assert(sizeof(struct exif_sensor_info) == 390, "kernel ABI");

#endif

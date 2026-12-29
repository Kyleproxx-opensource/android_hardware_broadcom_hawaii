/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_CAMERA_JPEG_H
#define HAWAII_CAMERA_JPEG_H

#include <stdint.h>
#include <string>
#include <vector>

#include "v4l2_brcm.h"

struct Frame;

struct JpegInfo {
    int quality;
    uint32_t thumbW, thumbH;        /* 0: no thumbnail */
    int thumbQuality;
    int rotation;                   /* degrees, clockwise */
    std::string make, model;
    struct exif_sensor_info sensor; /* empty strings: unknown */
    bool hasGps;
    double latitude, longitude, altitude;
    int64_t gpsTime;                /* seconds since the epoch */
    std::string gpsMethod;
};

/* A complete JPEG file with Exif data, empty on failure. */
std::vector<uint8_t> encodeJpeg(const Frame &frame, const JpegInfo &info);

#endif

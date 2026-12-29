/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_CAMERA_SETTINGS_H
#define HAWAII_CAMERA_SETTINGS_H

#include <map>
#include <string>

#include <camera/CameraParameters.h>

#include "Jpeg.h"
#include "Sensor.h"

/* The Camera API parameters and how they map to sensor controls. */
class Settings {
public:
    explicit Settings(const Sensor &sensor) : mSensor(sensor) {}

    void init(int orientation);
    android::String8 flatten() const { return mParams.flatten(); }
    /* false, and nothing changes, if a value isn't supported */
    bool update(const char *flat);
    /* sends what changed to the sensor, which must be streaming */
    void apply();
    /* the sensor forgets these when the stream stops */
    void streamStopped() { mApplied.erase(android::CameraParameters::KEY_FLASH_MODE); }

    Size previewSize() const;
    Size pictureSize() const;
    bool previewIsPlanar() const;       /* YV12 rather than NV21 */
    bool recordingHint() const;
    uint32_t zoomPercent() const;
    bool canFocus() const;              /* in the current focus mode */
    struct touch_area focusArea(Size sensorSize) const;
    JpegInfo jpegInfo() const;          /* without the sensor's part */

private:
    bool check(const android::CameraParameters &p) const;
    bool send(const char *key, uint32_t cid, int32_t value);
    int32_t fpsControl(const android::CameraParameters &p) const;

    const Sensor &mSensor;
    android::CameraParameters mParams;
    std::map<std::string, std::string> mApplied;
};

#endif

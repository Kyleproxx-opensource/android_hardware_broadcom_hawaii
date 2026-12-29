/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_CAMERA_SENSOR_H
#define HAWAII_CAMERA_SENSOR_H

#include <stdint.h>
#include <vector>

#include "v4l2_brcm.h"

struct Size {
    uint32_t w, h;
};

/* One /dev/videoN: the unicam receiver with an image sensor behind it. */
class Sensor {
public:
    Sensor() : mFd(-1), mId(-1) {}
    ~Sensor() { close(); }

    /* Looks at the device without powering the sensor up. */
    static bool probe(int id, int *orientation, bool *back);

    bool open(int id);
    void close();
    int fd() const { return mFd; }
    int id() const { return mId; }

    int set(uint32_t cid, int32_t value) const;
    int get(uint32_t cid, int32_t *value) const;
    /* false if the driver doesn't have the control */
    bool query(uint32_t cid, struct v4l2_queryctrl *q) const;

    uint32_t format() const { return mFormat; }     /* UYVY or YUYV */
    std::vector<Size> sizes() const;
    /* the best size the sensor can deliver to produce an image of "want" */
    Size pickSize(Size want, bool still) const;

    bool setFormat(Size *size) const;
    bool requestBuffers(uint32_t count) const;
    bool queue(uint32_t index, void *virt, uint32_t phys, uint32_t length) const;
    int dequeue() const;                            /* index or -1 */
    bool stream(bool on) const;

private:
    float frameRate(Size size) const;

    int mFd, mId;
    uint32_t mFormat;
};

#endif

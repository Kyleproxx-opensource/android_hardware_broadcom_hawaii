/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_CAMERA_FRAME_H
#define HAWAII_CAMERA_FRAME_H

#include <memory>
#include <stdint.h>
#include <utils/Timers.h>

#include "gralloc_priv.h"
#include "uip.h"

/* uip.h pixel formats */
enum { UIP_I420 = 0x12, UIP_UYVY = 0x18, UIP_YUYV = 0x1a };

const private_module_t *grallocModule();

/* What the sensor writes: 4:2:2, physically contiguous. */
struct RawImage {
    static std::unique_ptr<RawImage> create(uint32_t w, uint32_t h, uint32_t uipFormat);
    ~RawImage();

    HwImgBuf *img;
    ion_buffer *ion;
};

/* Linear, planar 4:2:0 image; what everybody but the sensor works with. */
struct Frame {
    /* "encoder" frames live in a gralloc buffer the video encoder accepts */
    static std::shared_ptr<Frame> create(uint32_t w, uint32_t h, bool encoder);
    ~Frame();
    void syncForCpu() const;        /* call before reading what hardware wrote */

    uint32_t w, h, stride, cstride;
    const uint8_t *y, *u, *v;
    HwImgBuf *img;
    buffer_handle_t handle;         /* NULL unless "encoder" */
    nsecs_t time;

private:
    Frame() : img(NULL), handle(NULL), time(0), mIon(NULL) {}
    ion_buffer *mIon;               /* NULL if "encoder" */
};

/* crops, scales and converts in hardware; false on failure */
bool convert(const RawImage &src, uint32_t srcW, uint32_t srcH, uint32_t zoomPercent,
             uint32_t transform, const Frame &dst);
/* scales the frame into an RGB buffer from the window; asynchronous */
bool drawFrame(const Frame &src, buffer_handle_t dst);
/* waits for convert() and drawFrame() */
void waitForHardware();

#endif

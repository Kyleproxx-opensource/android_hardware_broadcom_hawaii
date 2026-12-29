/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "hawaii.camera"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cutils/log.h>

#include "Sensor.h"

/* The driver ignores flags it doesn't know; the vendor HAL always sets this. */
#define BUF_FLAG_VENDOR 0x8000

static int openDevice(int id) {
    char path[16];
    snprintf(path, sizeof(path), "/dev/video%d", id);
    int fd = ::open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        ALOGE("cannot open %s: %s", path, strerror(errno));
    return fd;
}

bool Sensor::probe(int id, int *orientation, bool *back) {
    int fd = openDevice(id);
    if (fd < 0)
        return false;
    struct v4l2_input input;
    memset(&input, 0, sizeof(input));
    bool ok = ioctl(fd, VIDIOC_ENUMINPUT, &input) == 0 && input.type == V4L2_INPUT_TYPE_CAMERA;
    ::close(fd);
    if (!ok)
        return false;

    const uint32_t flip = input.status & (INPUT_HFLIP | INPUT_VFLIP);
    *orientation = flip == (INPUT_HFLIP | INPUT_VFLIP) ? 270
            : flip == INPUT_VFLIP ? 180 : flip == INPUT_HFLIP ? 90 : 0;
    *back = input.status & INPUT_BACK;
    return true;
}

bool Sensor::open(int id) {
    mFd = openDevice(id);
    if (mFd < 0)
        return false;
    mId = id;

    int input = 0;
    struct v4l2_capability cap;
    if (set(CID_INITIALIZE, 0) < 0 || ioctl(mFd, VIDIOC_QUERYCAP, &cap) < 0
            || !(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE)
            || ioctl(mFd, VIDIOC_S_INPUT, &input) < 0) {
        ALOGE("camera %d failed to initialize", id);
        close();
        return false;
    }

    mFormat = 0;
    struct v4l2_fmtdesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (; ioctl(mFd, VIDIOC_ENUM_FMT, &desc) == 0; desc.index++) {
        if (desc.pixelformat == V4L2_PIX_FMT_UYVY
                || (desc.pixelformat == V4L2_PIX_FMT_YUYV && !mFormat))
            mFormat = desc.pixelformat;
    }
    if (!mFormat) {
        ALOGE("camera %d has no usable pixel format", id);
        close();
        return false;
    }
    return true;
}

void Sensor::close() {
    if (mFd >= 0)
        ::close(mFd);
    mFd = -1;
}

int Sensor::set(uint32_t cid, int32_t value) const {
    struct v4l2_control ctrl = { cid, value };
    int err = ioctl(mFd, VIDIOC_S_CTRL, &ctrl);
    if (err < 0)
        ALOGE("control %u = %d failed: %s", cid - CID_BRCM_BASE, value, strerror(errno));
    return err;
}

int Sensor::get(uint32_t cid, int32_t *value) const {
    struct v4l2_control ctrl = { cid, 0 };
    int err = ioctl(mFd, VIDIOC_G_CTRL, &ctrl);
    if (err < 0)
        ALOGE("reading control %u failed: %s", cid - CID_BRCM_BASE, strerror(errno));
    else
        *value = ctrl.value;
    return err;
}

bool Sensor::query(uint32_t cid, struct v4l2_queryctrl *q) const {
    memset(q, 0, sizeof(*q));
    q->id = cid;
    return ioctl(mFd, VIDIOC_QUERYCTRL, q) == 0;
}

std::vector<Size> Sensor::sizes() const {
    std::vector<Size> out;
    struct v4l2_frmsizeenum e;
    memset(&e, 0, sizeof(e));
    e.pixel_format = mFormat;
    for (; ioctl(mFd, VIDIOC_ENUM_FRAMESIZES, &e) == 0; e.index++)
        out.push_back({ e.discrete.width, e.discrete.height });
    return out;
}

/* 0 if the sensor doesn't list the size */
float Sensor::frameRate(Size size) const {
    struct v4l2_frmivalenum e;
    memset(&e, 0, sizeof(e));
    e.pixel_format = mFormat;
    e.width = size.w;
    e.height = size.h;
    if (ioctl(mFd, VIDIOC_ENUM_FRAMEINTERVALS, &e) != 0 || !e.discrete.numerator)
        return 0;
    return (float)e.discrete.denominator / e.discrete.numerator;
}

Size Sensor::pickSize(Size want, bool still) const {
    const std::vector<Size> all = sizes();
    /* prefer the aspect ratio of the image, anything else gets cropped */
    for (int anyAspect = 0; anyAspect < 2; anyAspect++) {
        Size best = want;
        float bestRate = 0;
        for (const Size &s : all) {
            if (s.w < best.w || s.h < best.h || (!anyAspect && s.w * want.h != s.h * want.w))
                continue;
            float rate = frameRate(s);
            if (rate > 0 && (still || rate >= bestRate)) {
                best = s;
                bestRate = rate;
            }
        }
        if (bestRate > 0)
            return best;
    }
    ALOGE("no sensor size for %ux%u", want.w, want.h);
    return want;
}

bool Sensor::setFormat(Size *size) const {
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = size->w;
    fmt.fmt.pix.height = size->h;
    fmt.fmt.pix.pixelformat = mFormat;
    if (ioctl(mFd, VIDIOC_S_FMT, &fmt) < 0) {
        ALOGE("cannot set %ux%u: %s", size->w, size->h, strerror(errno));
        return false;
    }
    size->w = fmt.fmt.pix.width;
    size->h = fmt.fmt.pix.height;
    return true;
}

bool Sensor::requestBuffers(uint32_t count) const {
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = count;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_USERPTR;
    if (ioctl(mFd, VIDIOC_REQBUFS, &req) < 0 || req.count < count) {
        ALOGE("requesting %u buffers failed: %s", count, strerror(errno));
        return false;
    }
    return true;
}

bool Sensor::queue(uint32_t index, void *virt, uint32_t phys, uint32_t length) const {
    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.index = index;
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_USERPTR;
    buf.flags = BUF_FLAG_VENDOR;
    buf.m.userptr = (unsigned long)virt;
    buf.length = length;
    buf.reserved = phys;        /* this is what the driver uses */
    if (ioctl(mFd, VIDIOC_QBUF, &buf) < 0) {
        ALOGE("queueing buffer %u failed: %s", index, strerror(errno));
        return false;
    }
    return true;
}

int Sensor::dequeue() const {
    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_USERPTR;
    if (ioctl(mFd, VIDIOC_DQBUF, &buf) < 0) {
        ALOGE("dequeueing failed: %s", strerror(errno));
        return -1;
    }
    return buf.index;
}

bool Sensor::stream(bool on) const {
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(mFd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &type) < 0) {
        ALOGE("stream %s failed: %s", on ? "on" : "off", strerror(errno));
        return false;
    }
    return true;
}

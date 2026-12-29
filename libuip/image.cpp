/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Descriptions of images and of operations on them.
 */
#define LOG_TAG "libuip-image"

#include <cutils/log.h>

#include "formats.h"
#include "pool.h"

HwImgBuf::~HwImgBuf() {}
HwImgOp::~HwImgOp() {}
HwComposer::~HwComposer() {}

class ImgBuf : public HwImgBuf {
public:
    ImgBuf() : mMem(NULL), mFormat(0), mLayout(0), mArg(0), mWidth(0), mHeight(0), mCropSet(false),
               mLeft(0), mTop(0), mRight(0), mBottom(0) {}
    ~ImgBuf() {
        if (mMem)
            mMem->release();
    }

    int copyFrom(HwImgBuf *other) {
        HwMemHandle *mem;
        uint32_t a, b, c, d;
        other->getMemHandle(&mem);
        setMemHandle(mem);
        other->getGeometry(&a, &b);
        setGeometry(a, b);
        other->getFormat(&a, &b, &c);
        setFormat(a, b, c);
        other->getCropRect(&a, &b, &c, &d);
        setCropRect(a, b, c, d);
        return 0;
    }
    int setMemHandle(HwMemHandle *mem) {
        if (mem)
            mem->acquire();
        if (mMem)
            mMem->release();
        mMem = mem;
        return 0;
    }
    int getMemHandle(HwMemHandle **mem) { *mem = mMem; return 0; }
    int setGeometry(uint32_t width, uint32_t height) {
        mWidth = width;
        mHeight = height;
        if (!mCropSet) {
            mLeft = mTop = 0;
            mRight = width;
            mBottom = height;
        }
        return 0;
    }
    int getGeometry(uint32_t *width, uint32_t *height) {
        *width = mWidth;
        *height = mHeight;
        return 0;
    }
    int setFormat(uint32_t format, uint32_t layout, uint32_t arg) {
        if (format < 1 || format > FMT_LAST || layout < LAYOUT_LINEAR ||
                layout > LAYOUT_STRIPE256 || arg < 1 || arg > 3) {
            ALOGE("setFormat: bad format %u, layout %u, %u", format, layout, arg);
            return 1;
        }
        mFormat = format;
        mLayout = layout;
        mArg = arg;
        return 0;
    }
    int getFormat(uint32_t *format, uint32_t *layout, uint32_t *arg) {
        *format = mFormat;
        *layout = mLayout;
        *arg = mArg;
        return 0;
    }
    int setCropRect(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom) {
        mLeft = left;
        mTop = top;
        mRight = right;
        mBottom = bottom;
        mCropSet = true;
        return 0;
    }
    int setCrop(uint32_t width, uint32_t height) { return setCropRect(0, 0, width, height); }
    int getCropRect(uint32_t *left, uint32_t *top, uint32_t *right, uint32_t *bottom) {
        *left = mLeft;
        *top = mTop;
        *right = mRight;
        *bottom = mBottom;
        return 0;
    }
    int dump(uint32_t) {
        ALOGD("image %p: %ux%u format 0x%x layout %u crop %u,%u-%u,%u", this, mWidth, mHeight,
              mFormat, mLayout, mLeft, mTop, mRight, mBottom);
        return 0;
    }

    int allocate();

private:
    HwMemHandle *mMem;
    uint32_t mFormat, mLayout, mArg;
    uint32_t mWidth, mHeight;
    bool mCropSet;
    uint32_t mLeft, mTop, mRight, mBottom;
};

/* bytes needed, 0 for a combination that is not supported */
static uint32_t imageSize(uint32_t w, uint32_t h, uint32_t format, uint32_t layout)
{
    const bool linear = layout == LAYOUT_LINEAR, tiled = layout == LAYOUT_TILED;
    switch (format) {
    case 0x01: case 0x02: case 0x03: case 0x04: case FMT_RGBX:
        return linear ? w * h * 4 : tiled ? ALIGN_UP(w, 32u) * ALIGN_UP(h, 32u) * 4 : 0;
    case 0x05: case 0x06: case 0x07: case 0x08:
        return linear ? w * h * 2 : tiled ? ALIGN_UP(w, 64u) * ALIGN_UP(h, 32u) * 2 : 0;
    case 0x0c: case 0x0d:
        return linear ? w * h * 3 : 0;
    case FMT_YUV420SP: case FMT_YUV420SP + 1:
        if (layout >= LAYOUT_STRIPE32 && layout <= LAYOUT_STRIPE256) {
            uint32_t column = 32u << (layout - LAYOUT_STRIPE32);
            return (w + column - 1) / column * stripeSize(column, h);
        }
        /* fall through */
    case FMT_YUV420P: case FMT_YUV420P + 1:
        return linear ? w * h * 12 / 8 : 0;
    case FMT_YUV422: case 0x19: case 0x1a: case 0x1b:
        return linear ? w * h * 2 : 0;
    case FMT_L8:
        return linear ? w * h : tiled ? ALIGN_UP(w, 64u) * ALIGN_UP(h, 64u) : 0;
    }
    return 0;
}

int ImgBuf::allocate()
{
    uint32_t size = imageSize(mWidth, mHeight, mFormat, mLayout);
    if (!size)
        return 0;
    HwMemHandle *mem = poolAlloc(size, 12, POOL_UNCACHED | POOL_HWWR | POOL_USER_MAP | POOL_256M |
                                 POOL_FAST);
    if (!mem)
        return 2;
    setMemHandle(mem);
    mem->release();
    return 0;
}

HwImgBuf *HwImgBuf::create(unsigned width, unsigned height, unsigned format, unsigned layout,
                           unsigned arg)
{
    ImgBuf *b = new ImgBuf;
    if (width && height && format && layout && arg) {
        b->setFormat(format, layout, arg);
        b->setGeometry(width, height);
        if (b->allocate()) {
            delete b;
            return NULL;
        }
    }
    return b;
}

class ImgOp : public HwImgOp {
public:
    ImgOp() : mTransform(0), mLeft(0), mTop(0), mRight(0), mBottom(0) {}
    int setRect(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom) {
        mLeft = left;
        mTop = top;
        mRight = right;
        mBottom = bottom;
        return 0;
    }
    int getRect(uint32_t *left, uint32_t *top, uint32_t *right, uint32_t *bottom) {
        *left = mLeft;
        *top = mTop;
        *right = mRight;
        *bottom = mBottom;
        return 0;
    }
    int setTransform(uint32_t transform) { mTransform = transform; return 0; }
    int getTransform(uint32_t *transform) { *transform = mTransform; return 0; }
    int dump(uint32_t) {
        ALOGD("op %p: to %u,%u-%u,%u transform %u", this, mLeft, mTop, mRight, mBottom, mTransform);
        return 0;
    }
    int copyFrom(HwImgOp *other) {
        uint32_t a, b, c, d;
        other->getRect(&a, &b, &c, &d);
        setRect(a, b, c, d);
        other->getTransform(&a);
        setTransform(a);
        return 0;
    }

private:
    uint32_t mTransform, mLeft, mTop, mRight, mBottom;
};

HwImgOp *HwImgOp::create()
{
    return new ImgOp;
}

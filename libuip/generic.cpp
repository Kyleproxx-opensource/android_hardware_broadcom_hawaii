/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Turns YUV 4:2:2 into 4:2:0 with whatever it takes: the ISP converts and scales down, the V3D
 * scales up and rotates.
 */
#define LOG_TAG "libuip-generic"

#include <pthread.h>

#include <cutils/log.h>

#include "formats.h"
#include "../gralloc/uip.h"

#define V3D_MAX 2048u       /* largest texture */

class GenericComposer : public HwComposer {
public:
    GenericComposer() : mV3d(NULL), mIsp(NULL), mLast(NULL) { pthread_mutex_init(&mLock, NULL); }

    bool init() {
        pthread_mutex_lock(&mLock);
        if (!mV3d)
            mV3d = getV3DComposer();
        if (!mIsp)
            mIsp = getISPComposer();
        bool ok = mV3d && mIsp;
        pthread_mutex_unlock(&mLock);
        return ok;
    }

    int barrier() const {
        if (mLast)
            mm_sync(mLast);
        return 0;
    }
    int begin(HwImgBuf *, uint32_t) { return 1; }
    int draw(HwImgBuf *, HwImgOp *) { return 1; }
    int end(uint32_t) { return 1; }
    /* of the engine used last: the caller queues its fences there */
    mm_context *getInterlock() { return mLast; }

    int imgProcess(HwImgBuf *src, HwImgBuf *dst, HwImgOp *op, uint32_t sync) {
        uint32_t in, out, layout, arg;
        int ret = 1;
        pthread_mutex_lock(&mLock);
        src->getFormat(&in, &layout, &arg);
        dst->getFormat(&out, &layout, &arg);
        if (in >= FMT_YUV422 && in < FMT_YUV422 + 4 && out >= FMT_YUV420SP && out < FMT_YUV420SP + 4)
            ret = convert(src, dst, op, sync);
        pthread_mutex_unlock(&mLock);
        return ret;
    }

private:
    int run(HwComposer *engine, HwImgBuf *src, HwImgBuf *dst, HwImgOp *op) {
        mm_context *mm = engine->getInterlock();
        if (mm != mLast)
            mm_write(mm, mLast, NULL, 0, 0, 0, NULL);
        mLast = mm;
        return engine->imgProcess(src, dst, op, 0);
    }
    /* replaces what img describes; jobs in flight keep its memory (see the composers) */
    static void moveTo(HwImgBuf *img, HwImgBuf *result) {
        img->copyFrom(result);
        delete result;
    }
    int convert(HwImgBuf *src, HwImgBuf *dst, HwImgOp *op, uint32_t sync);

    HwComposer *mV3d, *mIsp;
    mm_context *mLast;
    pthread_mutex_t mLock;
};

int GenericComposer::convert(HwImgBuf *src, HwImgBuf *dst, HwImgOp *userOp, uint32_t sync)
{
    uint32_t format, layout, arg, transform;
    uint32_t srcW, srcH, dstW, dstH;
    uint32_t left, top, right, bottom, x0, y0, x1, y1;
    HwImgOp *op = HwImgOp::create();
    HwImgBuf *img = HwImgBuf::create(0, 0, 0, 0, 0);

    op->copyFrom(userOp);
    op->getRect(&x0, &y0, &x1, &y1);
    op->getTransform(&transform);
    img->copyFrom(src);
    src->getFormat(&format, &layout, &arg);
    src->getCropRect(&left, &top, &right, &bottom);
    src->getGeometry(&srcW, &srcH);
    dst->getGeometry(&dstW, &dstH);

    int ret = 0;
    if ((right - left) * (bottom - top) < (x1 - x0) * (y1 - y0) || transform) {
        HwImgBuf *tmp;
        if (srcW > V3D_MAX || srcH > V3D_MAX) {
            uint32_t w = srcW < V3D_MAX ? srcW : V3D_MAX, h = srcH < V3D_MAX ? srcH : V3D_MAX;
            uint32_t stride = ALIGN_UP(w, 32u), rows = ALIGN_UP(h, 8u);
            tmp = HwImgBuf::create(stride, rows, format, layout, arg);
            if (!tmp) {
                ret = 2;
                goto out;
            }
            op->setRect(0, 0, w, h);
            op->setTransform(0);
            img->setCropRect(0, 0, srcW, srcH);
            run(mIsp, img, tmp, op);
            moveTo(img, tmp);
            float sx = (float)stride / srcW, sy = (float)rows / srcH;
            img->setCropRect(left * sx, top * sy, right * sx, bottom * sy);
        }
        tmp = HwImgBuf::create(ALIGN_UP(dstW, 32u), ALIGN_UP(dstH, 8u), format, layout, arg);
        if (!tmp) {
            ret = 2;
            goto out;
        }
        op->setRect(0, 0, dstW, dstH);
        op->setTransform(transform);
        run(mV3d, img, tmp, op);
        moveTo(img, tmp);
        op->setTransform(0);
        op->setRect(0, 0, dstW, dstH);
    }
    if (run(mIsp, img, dst, op))
        ret = 2;
out:
    if (ret)
        ALOGE("conversion of %ux%u to %ux%u failed", srcW, srcH, dstW, dstH);
    delete img;
    delete op;
    if (sync)
        barrier();
    return ret;
}

HwComposer *getGHWComposer()
{
    static GenericComposer composer;
    return composer.init() ? &composer : NULL;
}

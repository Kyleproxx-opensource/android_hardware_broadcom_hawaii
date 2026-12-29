/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "hawaii.camera"

#include <pthread.h>

#include <cutils/log.h>

#include "Frame.h"
#include "WrapMemHandle.h"

#define ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))

const private_module_t *grallocModule() {
    static const private_module_t *module = [] {
        const hw_module_t *m = NULL;
        if (hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &m))
            ALOGE("no gralloc module");
        return reinterpret_cast<const private_module_t *>(m);
    }();
    return module;
}

static alloc_device_t *allocator() {
    static alloc_device_t *device = [] {
        alloc_device_t *d = NULL;
        if (!grallocModule() || gralloc_open(&grallocModule()->base.common, &d))
            ALOGE("cannot open gralloc");
        return d;
    }();
    return device;
}

static HwImgBuf *wrap(uint32_t phys, void *virt, uint32_t size, uint32_t stride, uint32_t vstride,
        uint32_t format) {
    HwImgBuf *img = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *mem = new WrapMemHandle(phys, virt, size);
    img->setMemHandle(mem);
    mem->release();
    img->setGeometry(stride, vstride);
    img->setFormat(format, 1 /* linear */, 3);
    return img;
}

static ion_buffer *allocate(uint32_t size, uint32_t caching) {
    ion_buffer *ion = ion_alloc_buffer(ALIGN(size, 4096), 0, 0,
            ION_FLAG_HEAP_SELECT | ION_FLAG_USER_MAP | ION_FLAG_HWWR | caching);
    if (!ion)
        ALOGE("no memory for an image of %u bytes", size);
    return ion;
}

std::unique_ptr<RawImage> RawImage::create(uint32_t w, uint32_t h, uint32_t uipFormat) {
    const uint32_t stride = ALIGN(w, 32), vstride = ALIGN(h, 8), size = stride * vstride * 2;
    ion_buffer *ion = allocate(size, ION_FLAG_WRITECOMBINE);
    if (!ion)
        return NULL;
    std::unique_ptr<RawImage> raw(new RawImage);
    raw->ion = ion;
    raw->img = wrap(ion->phys, ion->virt, size, stride, vstride, uipFormat);
    return raw;
}

RawImage::~RawImage() {
    delete img;
    ion_free_buffer(ion);
}

std::shared_ptr<Frame> Frame::create(uint32_t w, uint32_t h, bool encoder) {
    std::shared_ptr<Frame> f(new Frame);
    uint32_t phys, size, vstride;
    uint8_t *virt;
    f->w = w;
    f->h = h;

    if (encoder) {
        int stride;
        /* the ISP wants 32 pixel alignment, the encoder ignores the padding */
        if (!allocator() || allocator()->alloc(allocator(), ALIGN(w, 32), h, HAL_PIXEL_FORMAT_YV12,
                GRALLOC_USAGE_HW_VIDEO_ENCODER | GRALLOC_USAGE_HW_CAMERA_WRITE
                | GRALLOC_USAGE_SW_READ_OFTEN | USAGE_ALIGN_16, &f->handle, &stride)) {
            ALOGE("no memory for a %ux%u video frame", w, h);
            f->handle = NULL;
            return NULL;
        }
        const private_handle_t *ph = static_cast<const private_handle_t *>(f->handle);
        phys = ph->img_phys;
        virt = ph->img_virt;
        size = ph->img_size;
        f->stride = ph->img_stride;
        vstride = ph->img_vstride;
    } else {
        f->stride = ALIGN(w, 32);
        vstride = ALIGN(h, 8);
        size = f->stride * vstride * 3 / 2;
        f->mIon = allocate(size, ION_FLAG_WRITETHROUGH);
        if (!f->mIon)
            return NULL;
        phys = f->mIon->phys;
        virt = f->mIon->virt;
    }
    f->cstride = f->stride / 2;     /* a multiple of 16, as gralloc has it */
    f->y = virt;
    f->u = f->y + f->stride * vstride;
    f->v = f->u + f->cstride * (vstride / 2);
    f->img = wrap(phys, virt, size, f->stride, vstride, UIP_I420);
    f->img->setCrop(w, h);
    return f;
}

Frame::~Frame() {
    delete img;
    if (handle)
        allocator()->free(allocator(), handle);
    if (mIon)
        ion_free_buffer(mIon);
}

void Frame::syncForCpu() const {
    if (handle) {
        const private_handle_t *ph = static_cast<const private_handle_t *>(handle);
        ion_invalidate_cache(ph->ion->handle, ph->offset, ph->img_size);
    } else {
        ion_invalidate_cache(mIon->handle, 0, mIon->size);
    }
}

bool convert(const RawImage &src, uint32_t srcW, uint32_t srcH, uint32_t zoomPercent,
        uint32_t transform, const Frame &dst) {
    HwComposer *ghw = getGHWComposer();
    if (!ghw)
        return false;

    /* the largest centred part of the sensor image with the shape of the frame */
    uint32_t cropW = srcW * 100 / zoomPercent, cropH = srcH * 100 / zoomPercent;
    if (cropW * dst.h > cropH * dst.w)
        cropW = cropH * dst.w / dst.h;
    else
        cropH = cropW * dst.h / dst.w;
    cropW &= ~1u;
    cropH &= ~1u;
    const uint32_t x = ((srcW - cropW) / 2) & ~1u, y = ((srcH - cropH) / 2) & ~1u;

    HwImgBuf *in = HwImgBuf::create(0, 0, 0, 0, 0);
    in->copyFrom(src.img);
    in->setGeometry(srcW, srcH);
    in->setCropRect(x, y, x + cropW, y + cropH);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, dst.w, dst.h);
    op->setTransform(transform);
    const int err = ghw->imgProcess(in, dst.img, op, 0);
    if (err)
        ALOGE("conversion failed: %d", err);
    delete op;
    delete in;
    return !err;
}

bool drawFrame(const Frame &src, buffer_handle_t buffer) {
    const private_module_t *gralloc = grallocModule();
    HwComposer *isp = getISPComposer();
    if (!gralloc || !isp)
        return false;

    private_handle_t *h = static_cast<private_handle_t *>(const_cast<native_handle *>(buffer));
    uint32_t phys, size, width, height, stride, vstride;
    uint8_t *virt;
    int format;
    gralloc->getImgBuffer(h, &phys, &virt, &size);
    gralloc->getImgInfo(h, &format, &width, &height, &stride, &vstride);

    HwImgBuf *dst = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *mem = new WrapMemHandle(phys, virt, size);
    dst->setMemHandle(mem);
    mem->release();
    dst->setGeometry(stride, vstride);
    dst->setFormat(1 /* RGBA */, 1, 3);
    dst->setCrop(width, height);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, width, height);
    const int err = isp->imgProcess(src.img, dst, op, 0);
    if (err)
        ALOGE("drawing the preview failed: %d", err);
    else
        gralloc->bufferWritten(h, isp->getInterlock());
    delete op;
    delete dst;
    return !err;
}

void waitForHardware() {
    if (HwComposer *ghw = getGHWComposer())
        ghw->barrier();
    if (HwComposer *isp = getISPComposer())
        isp->barrier();
}

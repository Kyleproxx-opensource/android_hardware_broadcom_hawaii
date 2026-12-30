/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Open source gralloc for Broadcom hawaii (BCM21664/BCM23550).
 */
#define LOG_TAG "hawaii.gralloc"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cutils/log.h>
#include <cutils/properties.h>

#include "WrapMemHandle.h"
#include "gralloc_priv.h"

#define ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))

static private_handle_t *priv(buffer_handle_t h) {
    return static_cast<private_handle_t *>(const_cast<native_handle *>(h));
}

extern "C" { extern private_module_t HAL_MODULE_INFO_SYM; }

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;

/* gralloc never posts jobs that report back */
static void mmCallback(void *, uint32_t, uint32_t, void *) {}

struct Layout {
    uint32_t rgb_stride, rgb_vstride, rgb_size;
    uint32_t img_stride, img_vstride, img_size;
};

static bool computeLayout(uint32_t w, uint32_t h, int format, uint32_t usage, Layout *l) {
    l->rgb_stride = ALIGN(w, 32u);
    l->rgb_vstride = ALIGN(h, 32u);

    switch (format) {
    case HAL_PIXEL_FORMAT_RGB_565:
    case 6: /* RGBA_5551 */
    case 7: /* RGBA_4444 */
        l->rgb_stride = ALIGN(w, 64u);
        l->rgb_size = l->rgb_stride * l->rgb_vstride * 2;
        break;
    case HAL_PIXEL_FORMAT_RGBA_8888:
    case HAL_PIXEL_FORMAT_RGBX_8888:
    case HAL_PIXEL_FORMAT_BGRA_8888:
    case HAL_PIXEL_FORMAT_YCbCr_422_I:
    case HAL_PIXEL_FORMAT_YV12:
        l->rgb_size = l->rgb_stride * l->rgb_vstride * 4;
        break;
    default:
        ALOGE("unrecognized pixel format: %d", format);
        return false;
    }

    if (format == HAL_PIXEL_FORMAT_YCbCr_422_I) {
        l->img_stride = (usage & USAGE_ALIGN_ISP) ? ALIGN(w, 16u) : ALIGN(w, 8u);
        l->img_vstride = h;
        l->img_size = l->img_stride * h * 2;
    } else if (format == HAL_PIXEL_FORMAT_YV12) {
        if ((w | h) & 1)
            ALOGI("w or h is odd for HAL_PIXEL_FORMAT_YV12");
        uint32_t cstride, crows;
        if (usage & USAGE_ALIGN_ISP) {
            l->img_stride = l->rgb_stride;
            l->img_vstride = ALIGN(h, 8u);
            cstride = l->img_stride / 2;
            crows = l->img_vstride;
        } else if (usage & USAGE_TILED_VIDEO) {
            l->img_stride = ALIGN(w, 64u);
            l->img_vstride = ALIGN(h, 64u);
            cstride = ALIGN(l->img_stride, 128u);
            crows = l->img_vstride / 2;
        } else if (usage & USAGE_ALIGN_16) {
            l->img_stride = ALIGN(w, 16u);
            l->img_vstride = h;
            cstride = ALIGN(l->img_stride / 2, 16u);
            crows = h & ~1u;
        } else {
            l->img_stride = l->rgb_stride;
            l->img_vstride = h;
            cstride = l->img_stride / 2;
            crows = h & ~1u;
        }
        l->img_size = l->img_stride * l->img_vstride + cstride * crows;
    } else {
        l->img_stride = l->rgb_stride;
        l->img_vstride = l->rgb_vstride;
        l->img_size = l->rgb_size;
    }
    return true;
}

static bool isYuv(int format) {
    return format == HAL_PIXEL_FORMAT_YCbCr_422_I || format == HAL_PIXEL_FORMAT_YV12;
}

static int gralloc_alloc(alloc_device_t *dev, int w, int h, int format, int usage_,
        buffer_handle_t *pHandle, int *pStride) {
    if (!dev || !pHandle || !pStride)
        return -EINVAL;
    *pHandle = NULL;
    *pStride = 0;

    uint32_t usage = usage_;
    /* The encoder path doesn't use the vendor private layouts, except for camera images: the
     * ISP can neither read nor write YV12, only the I420 of USAGE_ALIGN_16. */
    if (usage & USAGE_VIDEO_ENCODER)
        usage &= ~GRALLOC_USAGE_PRIVATE_MASK
                | (usage & GRALLOC_USAGE_HW_CAMERA_WRITE ? USAGE_ALIGN_16 : 0);

    /* the owner of a window asks for a single image, but may not know that the CPU will read it */
    if ((usage & USAGE_SINGLE_IMAGE) && (usage & GRALLOC_USAGE_SW_READ_MASK) && !isYuv(format)
            && (usage & GRALLOC_USAGE_HW_RENDER))
        usage &= ~USAGE_SINGLE_IMAGE;

    Layout l;
    if (!computeLayout(w, h, format, usage, &l))
        return -EINVAL;

    const bool single = usage & USAGE_SINGLE_IMAGE;
    if (single)
        l.img_size = 0;
    if (l.rgb_size + l.img_size == 0)
        return -EINVAL;

    const uint32_t offset = single ? 0 : l.rgb_size;
    const uint32_t size = ALIGN(l.rgb_size + l.img_size, 4096u);

    uint32_t flags = ION_FLAG_HEAP_SELECT | ION_FLAG_USER_MAP | ION_FLAG_HWWR;
    flags |= single ? ION_FLAG_WRITECOMBINE : ION_FLAG_WRITETHROUGH;
    if (usage & USAGE_VIDEO_ENCODER)
        flags |= ION_FLAG_256M;

    pthread_mutex_lock(&gLock);
    int err = -1;
    ion_buffer *ion = ion_alloc_buffer(size, 0, 0, flags);
    int fd = ion ? ion_share_buffer(ion) : -1;
    if (fd <= 0) {
        if (ion)
            ion_free_buffer(ion);
        ALOGE("Failed to allocate w = %d h = %d format = %d size = %u", w, h, format, size);
    } else {
        private_handle_t *hnd = priv(native_handle_create(
                private_handle_t::kNumFds, private_handle_t::kNumInts));
        memset(hnd->reserved0, 0, sizeof(hnd->reserved0));
        memset(hnd->reserved1, 0, sizeof(hnd->reserved1));
        hnd->ion = ion;
        hnd->ion_fd = dup(fd);
        hnd->mm = mm_open(0 /* interlock */, mmCallback, NULL);
        hnd->mm_fd = dup(mm_get_fd(hnd->mm));
        hnd->usage = usage;
        hnd->rgb_size = l.rgb_size;
        hnd->img_size = l.img_size;
        hnd->total_size = size;
        hnd->offset = offset;
        hnd->rgb_phys = ion->phys;
        hnd->rgb_virt = ion->virt;
        hnd->img_phys = hnd->base_phys = hnd->base_phys2 = ion->phys + offset;
        hnd->img_virt = hnd->base = ion->virt + offset;
        hnd->update_count = 0;
        hnd->width = w;
        hnd->height = h;
        hnd->rgb_stride = l.rgb_stride;
        hnd->rgb_vstride = l.rgb_vstride;
        hnd->img_stride = l.img_stride;
        hnd->img_vstride = l.img_vstride;
        hnd->format = format;
        rtos_add_mapping(hnd->rgb_phys, hnd->rgb_virt, size, hnd, fd);

        memset(ion->virt, 0, size);
        const uint32_t luma = l.img_stride * l.img_vstride;
        if ((usage & USAGE_TILED_VIDEO) && l.img_size > luma)
            memset(ion->virt + l.rgb_size + luma, 0x80, l.img_size - luma);

        ion_unshare_buffer(fd);
        *pHandle = hnd;
        *pStride = single ? l.rgb_stride : l.img_stride;
        err = 0;
    }
    pthread_mutex_unlock(&gLock);
    return err;
}

static int gralloc_free(alloc_device_t *, buffer_handle_t handle) {
    if (!handle)
        return -EINVAL;
    private_handle_t *h = priv(handle);
    rtos_remove_mapping(h->rgb_phys, h->rgb_virt, h->total_size);
    mm_close(h->mm);
    ion_free_buffer(h->ion);
    native_handle_close(h);
    native_handle_delete(h);
    return 0;
}

static int gralloc_register(gralloc_module_t const *, buffer_handle_t handle) {
    if (!handle)
        return -1;
    private_handle_t *h = priv(handle);
    ion_buffer *ion = ion_import_buffer(h->ion_fd, h->total_size);
    if (!ion)
        return -1;
    h->ion = ion;
    h->mm = mm_create(h->mm_fd, mmCallback, NULL);
    h->rgb_virt = ion->virt;
    h->img_virt = h->base = ion->virt + h->offset;
    h->update_count = 0;
    rtos_add_mapping(h->rgb_phys, h->rgb_virt, h->total_size, h, h->ion_fd);
    return 0;
}

static int gralloc_unregister(gralloc_module_t const *, buffer_handle_t handle) {
    if (!handle)
        return -1;
    private_handle_t *h = priv(handle);
    rtos_remove_mapping(h->rgb_phys, h->rgb_virt, h->total_size);
    mm_close(h->mm);
    ion_free_buffer(h->ion);
    return 0;
}

static int gralloc_lock(gralloc_module_t const *, buffer_handle_t handle, int, int, int,
        int, int, void **vaddr) {
    if (!handle)
        return -1;
    mm_sync(priv(handle)->mm);
    if (vaddr)
        *vaddr = priv(handle)->img_virt;
    return 0;
}

static int gralloc_unlock(gralloc_module_t const *, buffer_handle_t handle) {
    if (!handle)
        return -1;
    if (priv(handle)->ion)
        ion_buffer_update(priv(handle)->ion->handle);
    return 0;
}

/* ---- entry points used by the hwcomposer, camera, GLES and OMX blobs ---- */

/* HAL pixel format to libuip image format */
static uint32_t uipFormat(int format, uint32_t usage) {
    switch (format) {
    case HAL_PIXEL_FORMAT_RGBA_8888: return 1;
    case HAL_PIXEL_FORMAT_BGRA_8888: return 2;
    case HAL_PIXEL_FORMAT_RGBX_8888: return 3;
    case HAL_PIXEL_FORMAT_RGB_565:   return 5;
    case 6:                          return 7;
    case 7:                          return 8;
    case HAL_PIXEL_FORMAT_YCbCr_422_I: return 0x1a;
    case HAL_PIXEL_FORMAT_YV12:
        if (usage & USAGE_TILED_VIDEO)
            return 0x10;
        return (usage & USAGE_ALIGN_16) ? 0x12 : 0x13;
    }
    ALOGE("get_hwcomposer_format failed for %d", format);
    return 5;
}

static int getRgbInfo(const private_handle_t *h, int *format, uint32_t *width,
        uint32_t *height, uint32_t *stride, uint32_t *vstride) {
    if (!h)
        return 0;
    if (format)
        *format = ((h->usage & GRALLOC_USAGE_HW_TEXTURE) && isYuv(h->format))
                ? HAL_PIXEL_FORMAT_RGBA_8888 : h->format;
    if (width) *width = h->width;
    if (height) *height = h->height;
    if (stride) *stride = h->rgb_stride;
    if (vstride) *vstride = h->rgb_vstride;
    return 1;
}

static void getImgInfo(const private_handle_t *h, int *format, uint32_t *width,
        uint32_t *height, uint32_t *stride, uint32_t *vstride) {
    if (format) *format = h->format;
    if (width) *width = h->width;
    if (height) *height = h->height;
    if (stride) *stride = h->img_stride;
    if (vstride) *vstride = h->img_vstride;
}

static uint32_t getImgBuffer(const private_handle_t *h, uint32_t *phys, uint8_t **virt,
        uint32_t *size) {
    if (!h)
        return 0;
    mm_sync(h->mm);
    if (phys) *phys = h->img_phys;
    if (virt) *virt = h->img_virt;
    if (size) *size = h->img_size;
    return h->usage;
}

/* Runs a composer job, serialised against everything else using the buffer. */
static int process(private_handle_t *h, HwComposer *composer, HwImgBuf *src, HwImgBuf *dst,
        HwImgOp *op) {
    mm_write(h->mm, NULL, composer->getInterlock(), 0, 0, 0, NULL);
    int err = composer->imgProcess(src, dst, op, 0);
    mm_write(h->mm, composer->getInterlock(), NULL, 0, 0, 0, NULL);
    return err;
}

static HwComposer *getComposer() {
    private_module_t *m = &HAL_MODULE_INFO_SYM;
    if (!m->composer)
        m->composer = getV3DComposer();
    if (!m->composer)
        ALOGE("getV3DComposer failed");
    return m->composer;
}

/* Converts the CPU visible image to the RGB image used by the GPU. */
static void convertToRgb(private_handle_t *h) {
    HwComposer *composer = getComposer();
    if (!composer)
        return;

    HwImgBuf *src = HwImgBuf::create(0, 0, 0, 0, 0);
    HwImgBuf *dst = HwImgBuf::create(0, 0, 0, 0, 0);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, h->rgb_stride, h->rgb_vstride);

    HwMemHandle *srcMem = new WrapMemHandle(h->img_phys, h->img_virt, h->img_size);
    HwMemHandle *dstMem = new WrapMemHandle(h->rgb_phys, h->rgb_virt, h->rgb_size);
    src->setMemHandle(srcMem);
    dst->setMemHandle(dstMem);
    src->setGeometry(h->img_stride, h->img_vstride);
    dst->setGeometry(h->rgb_stride, h->rgb_vstride);

    const bool tiled = h->usage & USAGE_TILED_VIDEO;
    src->setFormat(uipFormat(h->format, h->usage), tiled ? 2 : 1, 3);
    if (tiled) {
        src->setCrop(h->width, h->height);
        op->setRect(0, 0, h->width, h->height);
    }
    dst->setFormat(uipFormat(isYuv(h->format) ? HAL_PIXEL_FORMAT_RGBA_8888 : h->format,
            h->usage), 2, 3);

    process(h, composer, src, dst, op);
    if (tiled)
        mm_sync(h->mm);

    delete src;
    delete dst;
    delete op;
    srcMem->release();
    dstMem->release();
}

static void dumpRgb(private_handle_t *h) {
    char value[PROPERTY_VALUE_MAX];
    property_get("debug.brcm.gralloc_dump", value, "0");
    if (atoi(value) <= 0)
        return;

    char path[256];
    snprintf(path, sizeof(path), "/data/gralloc_%d_%p_(%dx%d)_(%dx%d)_%d_0x%x.rgb", getpid(),
            h, h->width, h->height, h->rgb_stride, h->rgb_vstride, h->format, h->usage);
    mm_sync(h->mm);
    FILE *f = fopen(path, "ab");
    if (f) {
        fwrite(h->rgb_virt, 1, h->rgb_size, f);
        fclose(f);
    }
}

static void getRgbBuffer(private_handle_t *h, mm_context *waiter, uint32_t *phys,
        uint8_t **virt, uint32_t *size) {
    if (!h)
        return;
    if (phys) *phys = h->rgb_phys;
    if (virt) *virt = h->rgb_virt;
    if (size) *size = h->rgb_size;

    if (h->ion && !(h->usage & USAGE_SINGLE_IMAGE)) {
        /* Linear YV12 is written by hardware without notice: always convert.
         * Otherwise only when the image changed since the last conversion. */
        bool dirty = h->format == HAL_PIXEL_FORMAT_YV12
                && !(h->usage & (USAGE_ALIGN_ISP | USAGE_TILED_VIDEO));
        if (!dirty) {
            uint32_t last = h->update_count;
            ion_get_buffer_update(h->ion->handle, &h->update_count);
            dirty = last != h->update_count;
        }
        if (dirty)
            convertToRgb(h);
    }
    if (waiter)
        mm_write(waiter, h->mm, NULL, 0, 0, 0, NULL);
    dumpRgb(h);
}

/* After the GPU drew: gives the same to the CPU and the encoder, whose image is in rows and not in
 * tiles. */
static void convertToImg(private_handle_t *h) {
    HwComposer *composer = getComposer();
    if (!composer)
        return;
    HwImgBuf *src = HwImgBuf::create(0, 0, 0, 0, 0);
    HwImgBuf *dst = HwImgBuf::create(0, 0, 0, 0, 0);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, h->rgb_stride, h->rgb_vstride);
    HwMemHandle *srcMem = new WrapMemHandle(h->rgb_phys, h->rgb_virt, h->rgb_size);
    HwMemHandle *dstMem = new WrapMemHandle(h->img_phys, h->img_virt, h->img_size);
    src->setMemHandle(srcMem);
    dst->setMemHandle(dstMem);
    src->setGeometry(h->rgb_stride, h->rgb_vstride);
    dst->setGeometry(h->img_stride, h->img_vstride);
    src->setFormat(uipFormat(h->format, h->usage), 2, 3);
    dst->setFormat(uipFormat(h->format, h->usage), 1, 3);
    if (process(h, composer, src, dst, op))
        ALOGE("cannot convert the image for the CPU");
    delete src;
    delete dst;
    delete op;
    srcMem->release();
    dstMem->release();
}

static void bufferWritten(private_handle_t *h, mm_context *writer) {
    if (writer)
        mm_write(h->mm, writer, NULL, 0, 0, 0, NULL);
    if (h->ion)
        ion_buffer_update(h->ion->handle);
}

/* The same, by the GPU and thus in the RGB image */
static void rgbWritten(private_handle_t *h, mm_context *writer) {
    const bool twoImages = (h->usage & (GRALLOC_USAGE_SW_READ_MASK | USAGE_VIDEO_ENCODER))
            && !isYuv(h->format)
            && !(h->usage & USAGE_SINGLE_IMAGE);
    if (!twoImages) {
        bufferWritten(h, writer);
        return;
    }
    if (writer)
        mm_write(h->mm, writer, NULL, 0, 0, 0, NULL);
    convertToImg(h);
    if (h->ion) {       /* others may convert it back, but not we: both images are the same now */
        ion_buffer_update(h->ion->handle);
        ion_get_buffer_update(h->ion->handle, &h->update_count);
    }
}

static void getDisplaySize(uint32_t *xres, uint32_t *yres) {
    static const char *const paths[] = { "/dev/graphics/fb0", "/dev/fb0" };
    struct fb_var_screeninfo info;
    memset(&info, 0, sizeof(info));
    int fd = -1;
    for (size_t i = 0; fd < 0 && i < sizeof(paths) / sizeof(paths[0]); i++)
        fd = open(paths[i], O_RDONLY);
    if (fd >= 0) {
        if (ioctl(fd, FBIOGET_VSCREENINFO, &info) != 0)
            info.xres = info.yres = 0;
        close(fd);
    }
    if (xres) *xres = info.xres;
    if (yres) *yres = info.yres;
}

/* Describes the buffer in *img, for use as a composition source. */
static void setupImgBuf(private_handle_t *h, mm_context *waiter, HwImgBuf **img,
        uint32_t *single_image) {
    if (!h || !img || !*img)
        return;
    uint32_t phys, size, width, height, stride, vstride;
    uint8_t *virt;
    int format;
    if (h->usage & USAGE_TILED_VIDEO) {
        getImgInfo(h, &format, &width, &height, &stride, &vstride);
        getImgBuffer(h, &phys, &virt, &size);
        if (waiter)
            mm_write(waiter, h->mm, NULL, 0, 0, 0, NULL);
    } else {
        getRgbBuffer(h, waiter, &phys, &virt, &size);
        getRgbInfo(h, &format, &width, &height, &stride, &vstride);
    }
    HwMemHandle *mem = new WrapMemHandle(phys, virt, size);
    (*img)->setMemHandle(mem);
    mem->release();
    (*img)->setFormat(uipFormat(format, h->usage), 2, 3);
    (*img)->setGeometry(stride, vstride);
    (*img)->setCrop(width, height);
    *single_image = h->usage & USAGE_SINGLE_IMAGE;
}

/* The ISP can't read BGRA, which is what EGL renders by default. Holds an RGBA
 * copy made by the GPU. Not done in place: the encoder may ask for the same
 * frame again. */
static struct {
    pthread_mutex_t lock;
    ion_buffer *ion;
} gScratch = { PTHREAD_MUTEX_INITIALIZER, NULL };

/* call with gScratch.lock held */
static ion_buffer *getScratch(uint32_t size) {
    size = ALIGN(size, 4096u);
    if (gScratch.ion && gScratch.ion->size < size) {
        rtos_remove_mapping(gScratch.ion->phys, gScratch.ion->virt, gScratch.ion->size);
        ion_free_buffer(gScratch.ion);
        gScratch.ion = NULL;
    }
    if (!gScratch.ion) {
        gScratch.ion = ion_alloc_buffer(size, 0, 0, ION_FLAG_HEAP_SELECT | ION_FLAG_256M
                | ION_FLAG_USER_MAP | ION_FLAG_WRITECOMBINE);
        if (gScratch.ion)
            rtos_add_mapping(gScratch.ion->phys, gScratch.ion->virt, gScratch.ion->size, NULL, -1);
    }
    return gScratch.ion;
}

/* Converts the image to YUV 4:2:0 for the video encoder, in place of the RGB
 * area, and describes that in *img. */
static void renderRgb(private_handle_t *h, mm_context *waiter, HwImgBuf **img) {
    if (!h || !img || !*img)
        return;
    HwMemHandle *dstMem = new WrapMemHandle(h->rgb_phys, h->rgb_virt, h->rgb_size);
    (*img)->setMemHandle(dstMem);
    (*img)->setGeometry(h->width, h->height);
    (*img)->setFormat(0x10, 5, 3);

    HwImgBuf *src = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *srcMem = new WrapMemHandle(h->img_phys, h->img_virt, h->img_size);
    src->setMemHandle(srcMem);
    src->setGeometry(h->img_stride, h->img_vstride);
    /* the ISP does not know RGBX, but neither does it look at alpha */
    src->setFormat(uipFormat(h->format == HAL_PIXEL_FORMAT_RGBX_8888 ? HAL_PIXEL_FORMAT_RGBA_8888
            : h->format, h->usage), 1, 3);
    src->setCrop(h->width, h->height);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, h->width, h->height);

    const bool swizzle = h->format == HAL_PIXEL_FORMAT_BGRA_8888;
    if (swizzle) {
        pthread_mutex_lock(&gScratch.lock);
        HwComposer *v3d = getV3DComposer();
        ion_buffer *ion = getScratch(h->img_size);
        if (v3d && ion) {
            HwImgBuf *rgba = HwImgBuf::create(0, 0, 0, 0, 0);
            HwMemHandle *mem = new WrapMemHandle(ion->phys, ion->virt, h->img_size);
            rgba->setMemHandle(mem);
            rgba->setGeometry(h->img_stride, h->img_vstride);
            rgba->setFormat(uipFormat(HAL_PIXEL_FORMAT_RGBA_8888, h->usage), 1, 3);
            rgba->setCrop(h->width, h->height);
            if (process(h, v3d, src, rgba, op))
                ALOGE("BGRA to RGBA failed");
            delete src;
            srcMem->release();
            src = rgba;
            srcMem = mem;
        } else {
            ALOGE("no %s for BGRA to RGBA", v3d ? "memory" : "composer");
        }
    }

    HwComposer *composer = getISPComposer();
    if (!composer)
        ALOGE("getISPComposer failed");
    else if (process(h, composer, src, *img, op))
        ALOGE("imgProcess failed");

    if (swizzle) {
        /* the next buffer reuses the scratch memory */
        mm_sync(h->mm);
        pthread_mutex_unlock(&gScratch.lock);
    }
    delete src;
    delete op;
    srcMem->release();
    dstMem->release();
    if (waiter)
        mm_write(waiter, h->mm, NULL, 0, 0, 0, NULL);
}

/* ---- module ---- */

/* The device is shared by all users and lives as long as the module. */
static int gralloc_close(struct hw_device_t *) {
    return 0;
}

static int gralloc_open(const hw_module_t *module, const char *name, hw_device_t **device) {
    if (strcmp(name, GRALLOC_HARDWARE_GPU0))
        return -EINVAL;
    private_module_t *m = &HAL_MODULE_INFO_SYM;
    pthread_mutex_lock(&gLock);
    if (!m->device) {
        alloc_device_t *dev = (alloc_device_t *)calloc(1, sizeof(*dev));
        if (dev) {
            dev->common.tag = HARDWARE_DEVICE_TAG;
            dev->common.module = const_cast<hw_module_t *>(module);
            dev->common.close = gralloc_close;
            dev->alloc = gralloc_alloc;
            dev->free = gralloc_free;
            m->device = dev;
        }
    }
    *device = m->device ? &m->device->common : NULL;
    pthread_mutex_unlock(&gLock);
    return *device ? 0 : -ENOMEM;
}

static struct hw_module_methods_t gralloc_methods = {
    .open = gralloc_open,
};

private_module_t HAL_MODULE_INFO_SYM = {
    .base = {
        .common = {
            .tag = HARDWARE_MODULE_TAG,
            .version_major = 1,
            .version_minor = 0,
            .id = GRALLOC_HARDWARE_MODULE_ID,
            .name = "Graphics Memory Allocator Module",
            .author = "The LineageOS Project",
            .methods = &gralloc_methods,
        },
        .registerBuffer = gralloc_register,
        .unregisterBuffer = gralloc_unregister,
        .lock = gralloc_lock,
        .unlock = gralloc_unlock,
    },
    .getRgbInfo = getRgbInfo,
    .getRgbBuffer = getRgbBuffer,
    .getImgBuffer = getImgBuffer,
    .getImgInfo = getImgInfo,
    .bufferWritten = bufferWritten,
    .getDisplaySize = getDisplaySize,
    .setupImgBuf = setupImgBuf,
    .renderRgb = renderRgb,
    .device = NULL,
    .composer = NULL,
    .rgbWritten = rgbWritten,
};

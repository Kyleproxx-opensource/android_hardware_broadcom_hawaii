/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Buffer handle and private module entry points of the Broadcom hawaii
 * gralloc. hwcomposer, camera, GLES and OMX blobs rely on both: do not change.
 */
#ifndef HAWAII_GRALLOC_PRIV_H
#define HAWAII_GRALLOC_PRIV_H

#include <stddef.h>
#include <hardware/gralloc.h>
#include "uip.h"

/* A buffer normally holds two images: an RGB one at offset 0, for the GPU and
 * display, and the one the CPU (or camera/codec) sees, at "offset". */
enum {
    USAGE_VIDEO_ENCODER  = GRALLOC_USAGE_HW_VIDEO_ENCODER,
    USAGE_SINGLE_IMAGE   = GRALLOC_USAGE_PRIVATE_0,
    USAGE_ALIGN_ISP      = GRALLOC_USAGE_PRIVATE_1,
    USAGE_TILED_VIDEO    = GRALLOC_USAGE_PRIVATE_2,
    USAGE_ALIGN_16       = GRALLOC_USAGE_PRIVATE_3,
};

struct private_handle_t : public native_handle {
    enum { kNumFds = 2, kNumInts = 26 };

    int ion_fd;             /* 0x0c */
    int mm_fd;              /* 0x10 */

    ion_buffer *ion;        /* 0x14, process local */
    mm_context *mm;         /* 0x18, process local */
    uint32_t reserved0[2];
    uint8_t *base;          /* 0x24, == img_virt */
    uint32_t reserved1[2];
    uint32_t base_phys;     /* 0x30, == img_phys */
    uint32_t base_phys2;    /* 0x34, == img_phys */
    uint32_t usage;         /* 0x38 */
    uint32_t rgb_size;      /* 0x3c */
    uint32_t img_size;      /* 0x40 */
    uint32_t total_size;    /* 0x44 */
    uint32_t offset;        /* 0x48 */
    uint32_t img_phys;      /* 0x4c */
    uint8_t *img_virt;      /* 0x50 */
    uint32_t rgb_phys;      /* 0x54 */
    uint8_t *rgb_virt;      /* 0x58 */
    uint32_t update_count;  /* 0x5c */
    uint32_t width;         /* 0x60 */
    uint32_t rgb_stride;    /* 0x64 */
    uint32_t img_stride;    /* 0x68 */
    uint32_t height;        /* 0x6c */
    uint32_t rgb_vstride;   /* 0x70 */
    uint32_t img_vstride;   /* 0x74 */
    int format;             /* 0x78 */
};

struct private_module_t {
    gralloc_module_t base;

    int (*getRgbInfo)(const private_handle_t *h, int *format, uint32_t *width,
            uint32_t *height, uint32_t *stride, uint32_t *vstride);
    void (*getRgbBuffer)(private_handle_t *h, mm_context *waiter, uint32_t *phys,
            uint8_t **virt, uint32_t *size);
    uint32_t (*getImgBuffer)(const private_handle_t *h, uint32_t *phys,
            uint8_t **virt, uint32_t *size);
    void (*getImgInfo)(const private_handle_t *h, int *format, uint32_t *width,
            uint32_t *height, uint32_t *stride, uint32_t *vstride);
    void (*bufferWritten)(private_handle_t *h, mm_context *writer);
    void (*getDisplaySize)(uint32_t *xres, uint32_t *yres);
    void (*setupImgBuf)(private_handle_t *h, mm_context *waiter, HwImgBuf **img,
            uint32_t *single_image);
    void (*renderRgb)(private_handle_t *h, mm_context *waiter, HwImgBuf **img);

    alloc_device_t *device;
    HwComposer *composer;

    /* like bufferWritten, after the GPU drew to the RGB image */
    void (*rgbWritten)(private_handle_t *h, mm_context *writer);
};

static_assert(offsetof(private_handle_t, usage) == 0x38, "handle ABI");
static_assert(sizeof(private_handle_t) == 0x7c, "handle ABI");
static_assert(offsetof(private_module_t, getRgbInfo) == 0xb0, "module ABI");
static_assert(offsetof(private_module_t, rgbWritten) == 0xd8, "module ABI");

#endif

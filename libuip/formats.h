/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Formats and layouts of HwImgBuf.
 */
#ifndef LIBUIP_FORMATS_H
#define LIBUIP_FORMATS_H

#include <stdint.h>

enum {
    /* 0x01 - 0x04, 0x1c: 32 bits per pixel; 0x05 - 0x08: 16; 0x0c, 0x0d: 24 */
    FMT_YUV420SP = 0x10,    /* 0x11: chroma the other way round */
    FMT_YUV420P = 0x12,     /* 0x13: likewise */
    FMT_YUV422 = 0x18,      /* to 0x1b, one per byte order */
    FMT_RGBX = 0x1c,
    FMT_L8 = 0x1d,
    FMT_LAST = 0x20,
};

enum {
    LAYOUT_LINEAR = 1,
    LAYOUT_TILED,
    LAYOUT_STRIPE32,        /* columns of 32, 64, 128 or 256 bytes, luma then chroma in each */
    LAYOUT_STRIPE64,
    LAYOUT_STRIPE128,
    LAYOUT_STRIPE256,
};

#define ALIGN_UP(x, a) (((x) + (a) - 1) & ~((a) - 1))

/* where the chroma of a stripe starts, and the distance between stripes */
static inline uint32_t stripeLuma(uint32_t width, uint32_t height)
{
    return ALIGN_UP(width * height, 4096u);
}

/* always an odd number of pages, to spread neighbouring stripes over the SDRAM banks */
static inline uint32_t stripeSize(uint32_t width, uint32_t height)
{
    return ALIGN_UP(stripeLuma(width, height) * 3 / 2, 4096u) | 4096u;
}

#endif

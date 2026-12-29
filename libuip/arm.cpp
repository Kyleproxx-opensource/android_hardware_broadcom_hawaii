/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The composer for the CPU. It only knows what the video codecs need: YUV 4:2:0 copies between
 * planes and the 128 byte wide stripes of the VideoCore, and halving the size of stripes.
 */
#include <string.h>

#include "formats.h"
#include "../gralloc/uip.h"

struct Image {
    uint32_t format, layout, arg;
    uint32_t width, height;
    uint32_t cropWidth, cropHeight;
    uint8_t *data;

    explicit Image(HwImgBuf *b) {
        uint32_t left, top, right, bottom, phys, size;
        void *virt = NULL;
        HwMemHandle *mem = NULL;
        b->getFormat(&format, &layout, &arg);
        b->getGeometry(&width, &height);
        b->getCropRect(&left, &top, &right, &bottom);
        cropWidth = right - left;
        cropHeight = bottom - top;
        b->getMemHandle(&mem);
        if (mem) {
            mem->lock(&phys, &virt, &size);
            mem->unlock();
        }
        data = (uint8_t *)virt;
    }
    bool is(uint32_t f, uint32_t l) const { return format == f && layout == l; }
};

/* The rectangles only give sizes here, copies start at the top left corner. The vendor's
 * composer does the same, and its callers count on it. */

static void planarToStripes(const Image &src, const Image &dst)
{
    const uint32_t w = src.width, h = src.height;
    const uint8_t *u = src.data + w * h, *v = u + w * h / 4;
    for (uint32_t x = 0; x < w; x += 128) {
        uint32_t n = w - x < 128 ? w - x : 128;
        uint8_t *out = dst.data + x / 128 * stripeSize(128, h);
        for (uint32_t y = 0; y < h; y++)
            memcpy(out + y * 128, src.data + y * w + x, n);
        out += stripeLuma(128, h);
        for (uint32_t y = 0; y < h / 2; y++) {
            uint32_t at = y * (w / 2) + x / 2;
            for (uint32_t i = 0; i < n / 2; i++) {
                out[y * 128 + i * 2] = u[at + i];
                out[y * 128 + i * 2 + 1] = v[at + i];
            }
        }
    }
}

static void stripesToPlanar(const Image &src, const Image &dst, uint32_t stride, uint32_t rows)
{
    const uint32_t w = src.cropWidth, h = src.cropHeight;
    uint8_t *u = dst.data + stride * rows, *v = u + stride * rows / 4;
    for (uint32_t x = 0; x < w; x += 128) {
        uint32_t n = w - x < 128 ? w - x : 128;
        const uint8_t *in = src.data + x / 128 * stripeSize(128, h);
        for (uint32_t y = 0; y < h; y++)
            memcpy(dst.data + y * stride + x, in + y * 128, n);
        in += stripeLuma(128, h);
        for (uint32_t y = 0; y < h / 2; y++) {
            uint32_t at = y * (stride / 2) + x / 2;
            for (uint32_t i = 0; i < n / 2; i++) {
                u[at + i] = in[y * 128 + i * 2];
                v[at + i] = in[y * 128 + i * 2 + 1];
            }
        }
    }
}

static void copyPlane(uint8_t *dst, const uint8_t *src, uint32_t stride, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; y++)
        memcpy(dst + y * w, src + y * stride, w);
}

static void planarToPlanar(const Image &src, const Image &dst, uint32_t w, uint32_t h)
{
    uint32_t in = src.width * src.height, out = dst.width * dst.height;
    copyPlane(dst.data, src.data, src.width, w, h);
    copyPlane(dst.data + out, src.data + in, src.width / 2, w / 2, h / 2);
    copyPlane(dst.data + out + out / 4, src.data + in + in / 4, src.width / 2, w / 2, h / 2);
}

/* 64x16 blocks of 128 byte stripes to 32x8 blocks of 32 byte stripes, each the mean of four */
static void halveStripes(const Image &src, const Image &dst, uint32_t height)
{
    const uint32_t inLuma = stripeLuma(128, src.cropHeight), outLuma = stripeLuma(32, height);
    const uint32_t inSize = stripeSize(128, src.cropHeight), outSize = stripeSize(32, height);
    const uint32_t rows = ALIGN_UP(src.cropHeight, 16u) / 2;
    for (uint32_t c = 0; c < (src.cropWidth + 63) / 64; c++) {
        const uint8_t *in = src.data + c / 2 * inSize + (c & 1) * 64;
        uint8_t *out = dst.data + c * outSize;
        for (uint32_t y = 0; y < rows; y++) {
            const uint8_t *a = in + y * 256, *b = a + 128;
            for (uint32_t x = 0; x < 32; x++)
                out[y * 32 + x] = (a[x * 2] + a[x * 2 + 1] + b[x * 2] + b[x * 2 + 1] + 2) >> 2;
        }
        in += inLuma;
        out += outLuma * 2;     /* sic, the vendor's composer puts it there */
        for (uint32_t y = 0; y < rows / 2; y++) {
            const uint8_t *a = in + y * 256, *b = a + 128;
            for (uint32_t x = 0; x < 32; x++) {
                uint32_t i = x / 2 * 4 + (x & 1);
                out[y * 32 + x] = (a[i] + a[i + 2] + b[i] + b[i + 2] + 2) >> 2;
            }
        }
    }
}

class ArmComposer : public HwComposer {
public:
    int barrier() const { return 0; }
    int begin(HwImgBuf *, uint32_t) { return 2; }
    int draw(HwImgBuf *, HwImgOp *) { return 2; }
    int end(uint32_t) { return 2; }
    mm_context *getInterlock() { return NULL; }
    int imgProcess(HwImgBuf *srcBuf, HwImgBuf *dstBuf, HwImgOp *op, uint32_t) {
        if (!srcBuf || !dstBuf || !op)
            return 1;
        Image src(srcBuf), dst(dstBuf);
        uint32_t left, top, right, bottom;
        op->getRect(&left, &top, &right, &bottom);
        if (!src.data || !dst.data)
            return 1;
        if (src.is(FMT_YUV420P, LAYOUT_LINEAR) && dst.is(FMT_YUV420SP, LAYOUT_STRIPE128))
            planarToStripes(src, dst);
        else if (src.is(FMT_YUV420P, LAYOUT_LINEAR) && dst.is(FMT_YUV420P, LAYOUT_LINEAR))
            planarToPlanar(src, dst, right - left, bottom - top);
        else if (src.is(FMT_YUV420SP, LAYOUT_STRIPE128) && dst.is(FMT_YUV420P, LAYOUT_LINEAR))
            stripesToPlanar(src, dst, right - left, bottom - top);
        else if (src.is(FMT_YUV420SP, LAYOUT_STRIPE128) && dst.is(FMT_YUV420SP, LAYOUT_STRIPE32))
            halveStripes(src, dst, bottom - top);
        return 0;
    }
};

HwComposer *getARMComposer()
{
    static ArmComposer composer;
    return &composer;
}

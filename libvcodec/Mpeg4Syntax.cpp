/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "mpeg4dec"

#include "Mpeg4Syntax.h"

#include <string.h>

#include <algorithm>

#include <cutils/log.h>

static const uint8_t kZigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static const uint8_t kIntraMatrix[64] = {
    8, 17, 18, 19, 21, 23, 25, 27, 17, 18, 19, 21, 23, 25, 27, 28,
    20, 21, 22, 23, 24, 26, 28, 30, 21, 22, 23, 24, 26, 28, 30, 32,
    22, 23, 24, 26, 28, 30, 32, 35, 23, 24, 26, 28, 30, 32, 35, 38,
    25, 26, 28, 30, 32, 35, 38, 41, 27, 28, 30, 32, 35, 38, 41, 45,
};

static const uint8_t kInterMatrix[64] = {
    16, 17, 18, 19, 20, 21, 22, 23, 17, 18, 19, 20, 21, 22, 23, 24,
    18, 19, 20, 21, 22, 23, 24, 25, 19, 20, 21, 22, 23, 24, 26, 27,
    20, 21, 22, 23, 25, 26, 27, 28, 21, 22, 23, 24, 26, 27, 28, 30,
    22, 23, 24, 26, 27, 28, 30, 31, 23, 24, 25, 27, 28, 30, 31, 33,
};

namespace {

class Reader {
public:
    Reader(const uint8_t *data, size_t size) : mData(data), mBits(size * 8), mAt(0), mGood(true) {}

    uint32_t get(unsigned count) {
        uint32_t v = 0;
        while (count--) {
            const bool there = mAt < mBits;
            mGood &= there;
            v = v << 1 | (there ? mData[mAt / 8] >> (~mAt & 7) & 1 : 0);
            ++mAt;
        }
        return v;
    }
    void marker() { mGood &= get(1); }
    size_t position() const { return mAt; }
    /* everything was there, and the bits that must be 1 were 1 */
    bool good() const { return mGood; }

private:
    const uint8_t *mData;
    size_t mBits, mAt;
    bool mGood;
};

}  // namespace

static void readMatrix(Reader *r, const uint8_t *standard, uint8_t *matrix)
{
    if (!r->get(1)) {
        memcpy(matrix, standard, 64);
        return;
    }
    uint8_t last = 8;
    bool more = true;
    for (uint8_t at : kZigzag) {
        const uint8_t v = more ? r->get(8) : 0;
        more &= v != 0;             /* the last value is repeated */
        if (more)
            last = v;
        matrix[at] = last;
    }
}

bool parseVol(const uint8_t *data, size_t size, uint8_t version, Vol *vol)
{
    Reader r(data, size);
    Vol v;
    memset(&v, 0, sizeof(v));
    r.get(1);                       /* random_accessible_vol */
    r.get(8);                       /* video_object_type_indication */
    v.version = version;
    if (r.get(1)) {
        v.version = r.get(4);
        r.get(3);                   /* priority */
    }
    if (r.get(4) == 15)             /* aspect_ratio_info */
        r.get(16);
    if (r.get(1)) {                 /* vol_control_parameters */
        r.get(2);                   /* chroma_format */
        v.lowDelay = r.get(1);
        if (r.get(1)) {             /* vbv_parameters */
            for (int i = 0; i < 3; ++i) {
                r.get(15);
                r.marker();
            }
            r.get(3);
            r.get(11);
            r.marker();
            r.get(15);
            r.marker();
        }
    }
    if (r.get(2) != 0) {            /* video_object_layer_shape */
        ALOGE("only rectangular pictures are supported");
        return false;
    }
    r.marker();
    v.timeResolution = std::max(r.get(16), 1u);
    r.marker();
    v.timeBits = v.timeResolution > 1 ? 32 - __builtin_clz(v.timeResolution - 1) : 1;
    if (r.get(1))                   /* fixed_vop_rate */
        r.get(v.timeBits);
    r.marker();
    v.width = r.get(13);
    r.marker();
    v.height = r.get(13);
    r.marker();
    v.interlaced = r.get(1);
    v.obmcDisable = r.get(1);
    v.spriteEnable = r.get(v.version == 1 ? 1 : 2);
    if (v.spriteEnable == 1 || v.spriteEnable == 3) {
        ALOGE("static sprites are not supported");
        return false;
    }
    if (v.spriteEnable) {
        v.warpingPoints = r.get(6);
        v.warpingAccuracy = r.get(2);
        v.brightnessChange = r.get(1);
    }
    v.quantBits = 5;
    if (r.get(1)) {                 /* not_8_bit */
        v.quantBits = r.get(4);
        if (r.get(4) != 8 || v.quantBits < 3 || v.quantBits > 9) {
            ALOGE("only 8 bits per pixel are supported");
            return false;
        }
    }
    v.mpegQuant = r.get(1);
    memset(v.intraMatrix, 1, sizeof(v.intraMatrix));
    memset(v.interMatrix, 1, sizeof(v.interMatrix));
    if (v.mpegQuant) {
        readMatrix(&r, kIntraMatrix, v.intraMatrix);
        readMatrix(&r, kInterMatrix, v.interMatrix);
    }
    if (v.version != 1)
        v.quarterPel = r.get(1);
    if (!r.get(1)) {                /* complexity_estimation_disable */
        ALOGE("complexity estimation is not supported");
        return false;
    }
    v.resyncDisable = r.get(1);
    v.dataPartitioned = r.get(1);
    if (v.dataPartitioned)
        v.reversible = r.get(1);
    if (v.version != 1) {
        v.newPred = r.get(1);
        if (v.newPred)
            r.get(3);
        v.reducedResolution = r.get(1);
    }
    v.scalable = r.get(1);
    if (!r.good() || !v.width || !v.height) {
        ALOGE("damaged video object layer");
        return false;
    }
    if (v.newPred || v.reducedResolution || v.scalable || v.brightnessChange) {
        ALOGE("the stream uses tools that are not supported");
        return false;
    }
    v.valid = true;
    *vol = v;
    return true;
}

/* dmv_length and dmv_code (6.2.5.4) */
static int16_t warpingCode(Reader *r)
{
    unsigned length = 0;
    switch (r->get(2)) {
    case 0:
        break;
    case 1:
        length = 1 + r->get(1);
        break;
    case 2:
        length = 3 + r->get(1);
        break;
    default:
        length = 5;
        while (r->get(1) && length < 14)
            ++length;
        break;
    }
    int32_t v = r->get(length);
    if (length && !(v >> (length - 1)))
        v -= (1 << length) - 1;
    r->marker();
    return v;
}

bool parseVop(const uint8_t *data, size_t size, const Vol &vol, Vop *vop)
{
    Reader r(data, size);
    memset(vop, 0, sizeof(*vop));
    vop->type = (VopType)r.get(2);
    while (r.get(1) && r.good())
        ++vop->moduloTime;
    r.marker();
    vop->timeIncrement = r.get(vol.timeBits);
    r.marker();
    vop->coded = r.get(1);
    if (!vop->coded)
        return r.good();
    if (vop->type == VOP_P || (vop->type == VOP_S && vol.spriteEnable == 2))
        vop->rounding = r.get(1);
    vop->intraDcThreshold = r.get(3);
    if (vol.interlaced) {
        vop->topFieldFirst = r.get(1);
        vop->alternateScan = r.get(1);
    }
    if (vop->type == VOP_S) {
        if (vol.spriteEnable != 2)
            return false;
        for (unsigned i = 0; i < std::min<unsigned>(vol.warpingPoints, 4); ++i) {
            const int16_t x = warpingCode(&r), y = warpingCode(&r);
            if (!i) {
                vop->warp[0] = x;
                vop->warp[1] = y;
            }
        }
    }
    vop->quant = std::max(r.get(vol.quantBits), 1u);
    if (vop->type != VOP_I)
        vop->forwardCode = r.get(3);
    if (vop->type == VOP_B)
        vop->backwardCode = r.get(3);
    if ((vop->type != VOP_I && !vop->forwardCode) || (vop->type == VOP_B && !vop->backwardCode))
        return false;
    vop->headerBits = r.position();
    return r.good();
}

/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Global motion of MPEG-4 (ISO/IEC 14496-2, 7.8): the whole picture is shifted, turned or scaled.
 */
#ifndef HAWAII_MPEG4_WARP_H
#define HAWAII_MPEG4_WARP_H

#include "Mpeg4Syntax.h"

struct MotionVector {
    int x, y;
};

class GlobalMotion {
public:
    GlobalMotion(const Vol &vol, const Vop &vop);

    /* false: too far from the usual to be calculated here */
    bool valid() const { return mValid; }

    /* what takes the place of the vector of a macroblock */
    MotionVector average(unsigned mbX, unsigned mbY) const;

    /* Predict a macroblock from a picture of whole macroblocks, without gaps between the lines.
     * The chroma has both components, and so has the output: 16 x 16 and 16 x 8 bytes. */
    void luma(const uint8_t *ref, unsigned mbX, unsigned mbY, uint8_t *out) const;
    void chroma(const uint8_t *ref, unsigned mbX, unsigned mbY, uint8_t *out) const;

private:
    /* A place in the reference is (start + right * x + down * y) >> shift, in steps of
     * 1 / (1 << mStepBits) pixel */
    struct Axis {
        int64_t start, right, down;
    };
    struct Plane {
        Axis x, y;
        unsigned shift;
    };

    struct Walk {
        int32_t whole, part, right, down;
    };

    static Walk walk(const Axis &a, unsigned shift, int x, int y);
    template <unsigned COMPONENTS>
    void predict(const uint8_t *ref, const Plane &p, int width, int height, int left, int top,
                 int size, uint8_t *out) const;

    int mWidth, mHeight;            /* whole macroblocks */
    unsigned mStepBits;
    bool mRounding, mQuarterPel, mValid;
    int mRange;
    Plane mLuma, mChroma;
};

#endif

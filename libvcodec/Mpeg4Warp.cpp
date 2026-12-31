/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Mpeg4Warp.h"

#include <algorithm>

/* rounds halves away from zero */
static int64_t divide(int64_t a, int64_t b)
{
    return (a > 0 ? a + b / 2 : a - b / 2) / b;
}

/* of the smallest power of two that is not less */
static unsigned bitsOf(unsigned v)
{
    unsigned bits = 0;
    while (1u << bits < v)
        ++bits;
    return bits;
}

GlobalMotion::GlobalMotion(const Vol &vol, const Vop &vop) :
    mWidth((vol.width + 15) & ~15), mHeight((vol.height + 15) & ~15),
    mStepBits(1 + vol.warpingAccuracy), mRounding(vop.rounding), mQuarterPel(vol.quarterPel),
    mRange(32 << (vop.forwardCode - 1))
{
    const int64_t w = vol.width, h = vol.height;
    const int64_t step = 1 << mStepBits, r = 16 / step;
    const unsigned rBits = 4 - mStepBits;
    const unsigned wBits = bitsOf(w), hBits = bitsOf(h);
    const int64_t w2 = 1 << wBits, h2 = 1 << hBits;

    /* where the corners at the top left, top right and bottom left come from, in steps */
    int64_t corner[3][2];
    for (int i = 0; i < 2; ++i) {
        corner[0][i] = step / 2 * vop.warp[0][i];
        corner[1][i] = step / 2 * ((i ? 0 : 2 * w) + vop.warp[0][i] + vop.warp[1][i]);
        corner[2][i] = step / 2 * ((i ? 2 * h : 0) + vop.warp[0][i] + vop.warp[2][i]);
    }
    /* The same for a picture with sides that are powers of two, in 1/16 pixel. From here on
     * relative to the first corner. */
    int64_t right[2], down[2];
    for (int i = 0; i < 2; ++i) {
        const int64_t first = r * corner[0][i];
        right[i] = (i ? 0 : 16 * w2) - first +
                   divide((w - w2) * first + w2 * (r * corner[1][i] - (i ? 0 : 16 * w)), w);
        down[i] = (i ? 16 * h2 : 0) - first +
                  divide((h - h2) * first + h2 * (r * corner[2][i] - (i ? 16 * h : 0)), h);
    }

    Plane &p = mLuma;
    if (vol.warpingPoints < 2) {
        p.shift = 0;
        p.x.right = p.y.down = step;
        p.x.down = p.y.right = 0;
    } else if (vol.warpingPoints == 2) {
        p.shift = wBits + rBits;
        p.x.right = p.y.down = right[0];
        p.y.right = right[1];
        p.x.down = -right[1];
    } else {
        const unsigned common = std::min(wBits, hBits);
        p.shift = wBits + hBits - common + rBits;
        p.x.right = right[0] * (1 << (hBits - common));
        p.y.right = right[1] * (1 << (hBits - common));
        p.x.down = down[0] * (1 << (wBits - common));
        p.y.down = down[1] * (1 << (wBits - common));
    }
    /* 32 bits have to be enough for the steps in a macroblock. No sane picture comes near it. */
    mValid = true;
    for (int64_t v : { p.x.right, p.x.down, p.y.right, p.y.down })
        mValid = mValid && v > -(1 << 23) && v < 1 << 23;
    const int64_t one = (int64_t)1 << p.shift;
    mChroma.shift = p.shift + 2;
    for (int i = 0; i < 2; ++i) {
        Axis &l = i ? p.y : p.x, &c = i ? mChroma.y : mChroma.x;
        l.start = corner[0][i] * one + one / 2;
        c.right = 4 * l.right;
        c.down = 4 * l.down;
        c.start = l.right + l.down + (2 * corner[0][i] - step + 2) * one;
    }
}

/* the place that belongs to a pixel in 32 bits: whole steps, and a part for what follows */
GlobalMotion::Walk GlobalMotion::walk(const Axis &a, unsigned shift, int x, int y)
{
    const int64_t at = a.start + a.right * x + a.down * y, whole = at >> shift;
    const Walk w = { (int32_t)whole, (int32_t)(at - whole * ((int64_t)1 << shift)),
                     (int32_t)a.right, (int32_t)a.down };
    return w;
}

MotionVector GlobalMotion::average(unsigned mbX, unsigned mbY) const
{
    MotionVector v;
    for (int i = 0; i < 2; ++i) {
        const Walk w = walk(i ? mLuma.y : mLuma.x, mLuma.shift, mbX * 16, mbY * 16);
        int32_t sum = 0;
        for (int y = 0; y < 16; ++y) {
            int32_t at = w.part + w.down * y;
            for (int x = 0; x < 16; ++x, at += w.right)
                sum += at >> mLuma.shift;
        }
        /* less the place of the pixels themselves */
        const int64_t all = sum + ((int64_t)w.whole - ((i ? mbY : mbX) * 16 << mStepBits)) * 256 -
                            (120 * 16 << mStepBits);
        const int to = (int)divide(all, 1 << (mStepBits + 7 - mQuarterPel));
        (i ? v.y : v.x) = std::max(-mRange, std::min(to, mRange - 1));
    }
    return v;
}

/* size: pixels in a line and lines */
template <unsigned COMPONENTS>
void GlobalMotion::predict(const uint8_t *ref, const Plane &p, int width, int height, int left,
                           int top, int size, uint8_t *out) const
{
    const int stride = width * COMPONENTS, bits = mStepBits, step = 1 << bits;
    const int round = (1 << (2 * bits - 1)) - mRounding;
    const unsigned shift = p.shift;
    const Walk wx = walk(p.x, shift, left, top), wy = walk(p.y, shift, left, top);

    /* the extremes are in the corners */
    bool inside = true;
    for (int i = 0; i < 4; ++i) {
        const int x = i & 1 ? size - 1 : 0, y = i & 2 ? size - 1 : 0;
        const int toX = (wx.whole + ((wx.part + wx.right * x + wx.down * y) >> shift)) >> bits;
        const int toY = (wy.whole + ((wy.part + wy.right * x + wy.down * y) >> shift)) >> bits;
        inside = inside && toX >= 0 && toX < width - 1 && toY >= 0 && toY < height - 1;
    }

    for (int y = 0; y < size; ++y) {
        int32_t atX = wx.part + wx.down * y, atY = wy.part + wy.down * y;
        for (int x = 0; x < size; ++x, atX += wx.right, atY += wy.right) {
            const int toX = wx.whole + (atX >> shift), toY = wy.whole + (atY >> shift);
            const int partX = toX & (step - 1), partY = toY & (step - 1);
            int x0 = toX >> bits, y0 = toY >> bits, nextX = COMPONENTS, nextY = stride;
            if (!inside) {
                if (x0 < 0 || x0 >= width - 1)
                    nextX = 0;
                if (y0 < 0 || y0 >= height - 1)
                    nextY = 0;
                x0 = std::max(0, std::min(x0, width - 1));
                y0 = std::max(0, std::min(y0, height - 1));
            }
            const uint8_t *s = ref + y0 * stride + x0 * COMPONENTS;
            for (unsigned c = 0; c < COMPONENTS; ++c, ++s) {
                const int upper = (s[0] << bits) + (s[nextX] - s[0]) * partX;
                const int lower = (s[nextY] << bits) + (s[nextY + nextX] - s[nextY]) * partX;
                *out++ = ((upper << bits) + (lower - upper) * partY + round) >> (2 * bits);
            }
        }
    }
}

void GlobalMotion::luma(const uint8_t *ref, unsigned mbX, unsigned mbY, uint8_t *out) const
{
    predict<1>(ref, mLuma, mWidth, mHeight, mbX * 16, mbY * 16, 16, out);
}

void GlobalMotion::chroma(const uint8_t *ref, unsigned mbX, unsigned mbY, uint8_t *out) const
{
    predict<2>(ref, mChroma, mWidth / 2, mHeight / 2, mbX * 8, mbY * 8, 8, out);
}

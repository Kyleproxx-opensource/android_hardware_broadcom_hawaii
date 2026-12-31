/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The model: the size of a picture is its cost divided by the step size of the quantiser, and it
 * costs about as much as the one before it of the same type.
 */
#include "RateControl.h"

#include <math.h>

#include <algorithm>

#define MIN_QP          10
#define MAX_QP          51
/* within this time, too many or too few bits are made up for */
#define WINDOW          0.7
/* an I picture may have so many times the bits of an average one */
#define KEY_WEIGHT      5.0
/* and P pictures, when a lot changes */
#define MAX_WEIGHT      3.0
#define FIRST_KEY_COST  1.6     /* per pixel */

static double step(double qp)
{
    return 0.625 * pow(2, qp / 6);
}

template <class T> static T within(T value, T low, T high)
{
    return std::max(low, std::min(value, high));
}

void RateControl::start(unsigned bitrate, double frameRate, unsigned blocks)
{
    mBitrate = std::max(bitrate, 1000u);
    mInterval = 1 / within(frameRate, 1.0, 120.0);
    mDebt = 0;
    mCost[1] = FIRST_KEY_COST * blocks * 256;
    mCost[0] = mCost[1] / KEY_WEIGHT;
    mTarget = 0;
    mAverageQp = 0;
    mTime = -1;
    mLastQp = 0;
    mPictures = 0;
    mTries = 0;
}

unsigned RateControl::quantiser(bool key, double bits) const
{
    const double qp = 6 * log2(mCost[key] / bits / 0.625);
    return within((int)lrint(within(qp, 0.0, 60.0)), MIN_QP, MAX_QP);
}

unsigned RateControl::pick(bool key, int64_t time)
{
    if (mTime >= 0 && time > mTime) {
        const double passed = within((time - mTime) / 1e6, 1 / 240.0, 1.0);
        mInterval += (std::min(passed, 0.25) - mInterval) / 8;
        /* what was not used is not saved up for long */
        mDebt = std::max(mDebt - mBitrate * passed, -0.15 * mBitrate);
    }
    mTime = time;
    mTries = 0;

    const double average = mBitrate * mInterval;
    mTarget = average - mDebt / std::max(WINDOW / mInterval, 4.0);
    unsigned qp;
    if (key) {
        mTarget = within(mTarget * KEY_WEIGHT, average, mBitrate * 0.4);
        qp = quantiser(true, mTarget);
        if (mPictures > 1)      /* it should not look different from its neighbours */
            qp = within((int)qp, (int)lrint(mAverageQp) - 4, (int)lrint(mAverageQp) + 2);
    } else {
        mTarget = within(mTarget, average / 5, average * MAX_WEIGHT);
        qp = quantiser(false, mTarget);
        if (mPictures > 1)
            qp = within((int)qp, (int)mLastQp - 2, (int)mLastQp + 4);
    }
    return within((int)qp, MIN_QP, MAX_QP);
}

bool RateControl::again(bool key, unsigned bits, unsigned *qp)
{
    const bool first = !mPictures;
    if (++mTries > 2)
        return false;
    const double much = first ? 1.5 : key ? 2.0 : 2.5;
    const double limit = std::max(mTarget, mBitrate * mInterval) * much;
    if (bits <= limit && !(first && bits < mTarget / 1.6))
        return false;
    mCost[key] = bits * step(*qp);
    unsigned better = quantiser(key, first ? mTarget : limit / 1.4);
    if (!first)
        better = std::max(better, *qp + 1);
    better = within((int)better, MIN_QP, MAX_QP);
    if (better == *qp)
        return false;
    *qp = better;
    return true;
}

void RateControl::done(bool key, unsigned bits, unsigned qp)
{
    mCost[key] += (bits * step(qp) - mCost[key]) * (mPictures > 1 ? 0.5 : 1);
    /* a picture without any news says nothing about the next one */
    mCost[key] = std::max(mCost[key], 2000.0);
    if (!mPictures)
        mCost[0] = mCost[1] / KEY_WEIGHT;
    mDebt += bits;
    if (!key || !mPictures)
        mLastQp = qp;
    if (mPictures < 2)
        mAverageQp = qp;
    else if (!key)
        mAverageQp += (qp - mAverageQp) / 8;
    ++mPictures;
}

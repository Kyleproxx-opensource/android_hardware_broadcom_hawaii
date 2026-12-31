/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Picks a quantiser for each picture, so that the stream has the bit rate that was asked for.
 */
#ifndef HAWAII_RATE_CONTROL_H
#define HAWAII_RATE_CONTROL_H

#include <stdint.h>

class RateControl {
public:
    void start(unsigned bitrate, double frameRate, unsigned blocks);
    void setBitrate(unsigned bitrate) { mBitrate = bitrate; }

    /* time stamps in microseconds; pictures may come irregularly */
    unsigned pick(bool key, int64_t time);
    /* far off with the picture just coded: use this quantiser instead. False if it is fine. */
    bool again(bool key, unsigned bits, unsigned *qp);
    void done(bool key, unsigned bits, unsigned qp);

private:
    unsigned quantiser(bool key, double bits) const;

    double mBitrate;
    double mInterval;           /* between pictures, in seconds */
    double mDebt;               /* bits that were too many so far */
    double mCost[2];            /* bits times step size: of P and of I pictures */
    double mTarget;
    double mAverageQp;          /* of the P pictures */
    int64_t mTime;
    unsigned mLastQp;
    unsigned mPictures;
    unsigned mTries;
};

#endif

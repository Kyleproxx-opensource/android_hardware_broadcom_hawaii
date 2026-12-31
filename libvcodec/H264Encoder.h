/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * H.264 encoder on the VideoCore IV video codec block. For each picture:
 *   - the ISP converts it to NV12 in columns, and to another one of half the size;
 *   - the motion estimator (CME) compares the small ones of this and the previous picture;
 *   - a program on the vector processor of the block (VCE) codes all macroblocks: CAVLC, one
 *     reference picture.
 * The program comes from a firmware file: its data, then its code.
 */
#ifndef HAWAII_H264_ENCODER_H
#define HAWAII_H264_ENCODER_H

#include <atomic>
#include <vector>

#include "../gralloc/uip.h"

class H264Encoder {
public:
    H264Encoder();
    ~H264Encoder();

    bool init(const char *firmware);
    /* frees what was prepared; the next picture is an I picture */
    bool configure(unsigned width, unsigned height);

    /* sequence and picture parameter set, with start codes */
    std::vector<uint8_t> headers() const;

    /*
     * Converts a picture and looks for motion in it. The work that src waits for must be queued
     * before the ISP's interlock. Afterwards src is no longer in use. While this goes on, another
     * thread may code the picture before.
     */
    enum { kPrepared = 2 };     /* so many may wait to be coded */
    bool prepare(HwImgBuf *src);

    /*
     * Codes the oldest prepared picture, which may be repeated with another QP until finish().
     * qp is 4 to 51. The result has a start code.
     */
    bool code(bool key, unsigned qp, std::vector<uint8_t> *out);
    void finish();
    /* it has to be an I picture */
    bool needsKey() const { return !mHaveRef; }

private:
    class Bits;

    static void jobDone(void *cookie, uint32_t type, uint32_t id, void *data);
    HwImgBuf *describe(ion_buffer *mem, unsigned scale) const;
    bool convert(HwImgBuf *src, ion_buffer *mem, unsigned scale);
    bool searchMotion(unsigned number);
    bool codePicture(bool key, unsigned qp);
    void sliceHeader(Bits *bits, bool key, unsigned qp) const;

    HwComposer *mIsp;
    mm_context *mMotion, *mCodec;
    std::vector<uint32_t> mFirmware;
    std::vector<uint8_t> mRaw;
    ion_buffer *mProgram, *mStream;
    ion_buffer *mSource[kPrepared], *mVectors[kPrepared];
    ion_buffer *mSmall[kPrepared + 1], *mCoded[2];

    unsigned mWidth, mHeight, mMbWidth, mMbHeight;
    unsigned mStripe, mLuma, mSmallStripe, mSmallLuma, mVectorStride;

    /* numbers of the pictures, which also choose their memory */
    std::atomic<unsigned> mPrepared, mDone;
    bool mHaveRef, mCodedOk, mCodedKey;
    unsigned mFrameNum, mIdrId;

    std::atomic<unsigned> mFailed;
    std::atomic<uint32_t> mBitsWritten;
};

#endif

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
    bool configure(unsigned width, unsigned height);

    /* sequence and picture parameter set, with start codes */
    std::vector<uint8_t> headers() const;

    /*
     * Codes one picture. The work that src waits for must be queued before the ISP's interlock.
     * qp is 4 to 51. The result has a start code.
     */
    bool encode(HwImgBuf *src, bool key, unsigned qp, std::vector<uint8_t> *out);

private:
    class Bits;

    static void jobDone(void *cookie, uint32_t type, uint32_t id, void *data);
    HwImgBuf *describe(ion_buffer *mem, unsigned scale) const;
    bool convert(HwImgBuf *src, unsigned cur);
    bool searchMotion(unsigned cur, unsigned ref);
    bool codePicture(unsigned cur, unsigned ref, bool key, unsigned qp);
    void sliceHeader(Bits *bits, bool key, unsigned qp) const;

    HwComposer *mIsp;
    mm_context *mCodec;
    std::vector<uint32_t> mFirmware;
    ion_buffer *mProgram, *mVectors, *mStream;
    ion_buffer *mSource;
    ion_buffer *mSmall[2], *mCoded[2];

    unsigned mWidth, mHeight, mMbWidth, mMbHeight;
    unsigned mStripe, mLuma, mSmallStripe, mSmallLuma, mVectorStride;

    unsigned mCur;                  /* which one of the two pictures is next */
    bool mHaveRef;
    unsigned mFrameNum, mIdrId;

    std::atomic<unsigned> mFailed;
    std::atomic<uint32_t> mBitsWritten;
};

#endif

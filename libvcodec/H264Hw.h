/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The H.264 decoder of the VideoCore IV video codec block. Three parts work on a picture:
 *   - the CABAC unit turns arithmetic coded slices into plain bins, in memory;
 *   - the slice parser reads those (or a CAVLC slice as it is) and does the prediction,
 *     residual and deblocking work;
 *   - a small vector processor, the VCE, runs a program that drives the slice parser through
 *     the macroblocks of one slice.
 * The program comes from a firmware file: its data, then its code.
 */
#ifndef HAWAII_H264_HW_H
#define HAWAII_H264_HW_H

#include <atomic>
#include <vector>

#include "../gralloc/uip.h"
#include "H264Syntax.h"

/* reference pictures live in 16 slots, the picture being decoded may need one more */
#define H264_SLOTS 16
#define H264_NO_REF 0xff
#define H264_REF_BOTTOM 0x80

/* memory of one picture: NV12 in columns of 128 bytes (LAYOUT_STRIPE128 of libuip), and
 * its motion vectors */
struct HwPicture {
    ion_buffer *yuv;
    ion_buffer *motion;
};

/* where a reference picture is in time */
struct HwRef {
    const HwPicture *pic;           /* NULL: empty slot */
    bool longTerm;
    bool mbaff;
    int32_t poc[2];                 /* of the top and the bottom field */

    int32_t framePoc() const { return poc[0] < poc[1] ? poc[0] : poc[1]; }
};

struct HwSlice {
    const SliceHeader *header;
    const Pps *pps;
    const Sps *sps;
    const std::vector<uint8_t> *nal;
    uint32_t endMb;                 /* where the next slice starts, or their number */
    bool last;
    /* slot, | H264_REF_BOTTOM for bottom fields */
    uint8_t refs[2][32];
};

class H264Hw {
public:
    H264Hw();
    ~H264Hw();

    bool init(const char *firmware);
    bool configure(const Sps &sps);
    HwPicture *allocPicture();
    static void freePicture(HwPicture *pic);

    /* cur is a frame or one field of it, which its slices tell */
    void beginPicture(const HwPicture *cur, const int32_t poc[2], bool reference,
                      const HwRef refs[H264_SLOTS]);
    bool decode(const HwSlice &slice);
    void endPicture();
    void wait();
    /* jobs that the kernel reported as failed */
    unsigned failed() const { return mFailed; }

    /* for others to wait for */
    mm_context *context() const { return mVce; }

    unsigned stride() const { return mStripe / 128; }       /* lines per column */
    unsigned lumaSize() const { return mLuma; }             /* from luma to chroma */

private:
    /* what a slice in flight needs */
    struct Job {
        ion_buffer *program;
        ion_buffer *stream;
        ion_buffer *bins;
    };

    static void jobDone(void *cookie, uint32_t status, uint32_t id, void *data);
    void write(uint32_t reg, uint32_t value);
    void read(uint32_t reg);
    void resetStream();
    void openPicture(const HwSlice &s);
    void setRefs(const HwSlice &s);
    void setWeights(const HwSlice &s, uint32_t ctl);
    bool unpackCabac(const HwSlice &s, uint32_t ctl, Job *job, uint32_t *length);
    void fillProgramData(const HwSlice &s, uint32_t ctl, uint32_t length, uint32_t *data);
    void fillDirectIndex(const HwSlice &s, uint8_t *index);
    void fillDirectScale(const HwSlice &s, const HwRef &col, int16_t *scale);
    int32_t curPoc(const SliceHeader &h) const;
    Job *nextJob();

    mm_context *mVce, *mCabac;
    std::vector<uint32_t> mFirmware;
    ion_buffer *mTopContext, *mCabacMem;
    Job mJobs[8];
    unsigned mJob;

    unsigned mMbWidth, mMbHeight, mLuma, mStripe, mColumns, mPictureSize, mMotionSize;

    const HwPicture *mCur;
    int32_t mCurPoc[2];
    bool mCurReference;
    HwRef mRefs[H264_SLOTS];
    unsigned mSlices;               /* of this picture so far */
    uint32_t mConcealRef;
    bool mFlushFirst;               /* the previous slice left data behind */
    std::vector<uint32_t> mRegs;
    std::atomic<unsigned> mFailed;
};

#endif

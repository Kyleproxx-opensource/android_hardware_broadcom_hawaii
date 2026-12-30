/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * H.264 decoder: takes NAL units, gives pictures in display order.
 */
#ifndef HAWAII_H264_DECODER_H
#define HAWAII_H264_DECODER_H

#include <deque>
#include <memory>
#include <vector>

#include "H264Hw.h"

struct H264Frame {
    std::shared_ptr<HwPicture> pic;     /* free for reuse once nobody has it any more */
    unsigned stride, lumaSize;          /* of a column: lines, luma bytes */
    unsigned width, height;             /* whole macroblocks */
    unsigned cropLeft, cropTop, cropWidth, cropHeight;
    bool monochrome;
    int64_t time;
};

class H264Decoder {
public:
    H264Decoder();
    ~H264Decoder();

    bool init(const char *firmware);

    /* one NAL unit, without start code */
    void nal(const uint8_t *data, size_t size, int64_t time);
    /* all of a picture was given */
    void endPicture();
    /* gives out all pictures that are left */
    void drain();
    /* forgets everything but the parameter sets */
    void flush();

    bool getFrame(H264Frame *frame);
    /* before a frame is used */
    void wait() { mHw.wait(); }
    unsigned errors() const { return mErrors; }

private:
    struct Slice {
        SliceHeader header;
        std::vector<uint8_t> nal;
    };

    struct Picture {
        std::shared_ptr<HwPicture> hw;
        int slot;                       /* -1: not a reference */
        int32_t poc[2];
        int32_t frameNum, picNum;
        int longIndex;                  /* -1: short term */
        bool reference;
        bool waiting;                   /* to be shown */
        int64_t time;

        int32_t order() const { return poc[0] < poc[1] ? poc[0] : poc[1]; }
    };
    typedef std::shared_ptr<Picture> PictureRef;

    bool activate(const Sps &sps);
    std::shared_ptr<HwPicture> newMemory();
    void computePoc(const SliceHeader &h, int32_t poc[2]);
    void fillFrameNumGap(const SliceHeader &h);
    void buildLists(const Slice &s, int32_t poc, uint8_t refs[2][32]);
    void modifyList(const SliceHeader &h, int list, std::vector<PictureRef> *refs);
    void slideWindow();
    void mark(const SliceHeader &h, Picture *cur);
    void store(const PictureRef &pic);
    void removeUnused();
    PictureRef nextToShow();
    void show(const PictureRef &pic);
    void showAll();

    H264Hw mHw;
    Sps mSpss[32];
    std::vector<Pps> mPpss;
    Sps mSps;                           /* the one in use */
    unsigned mDpbSize, mReorder;
    unsigned mErrors;

    std::vector<Slice> mSlices;         /* of the picture that is being collected */
    int64_t mTime;

    std::vector<PictureRef> mDpb;
    std::deque<H264Frame> mOutput;
    std::shared_ptr<std::vector<HwPicture *>> mFree;

    /* the reference picture before, for the picture order count */
    int32_t mPrevPocMsb, mPrevPocLsb;
    int32_t mPrevFrameNum, mPrevRefFrameNum, mFrameNumOffset;
    bool mPrevReset;                    /* the picture before had a marking command 5 */
    bool mStarted;                      /* there was a picture to start from */
};

#endif

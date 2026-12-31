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
#include <mutex>
#include <vector>

#include "H264Hw.h"

struct H264Frame {
    std::shared_ptr<HwPicture> pic;     /* free for reuse once nobody has it any more */
    unsigned stride;                    /* lines from one column to the next */
    unsigned lumaSize;                  /* bytes from luma to chroma */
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
    mm_context *context() const { return mHw.context(); }
    unsigned errors() const { return mErrors; }
    /* the stream needs something that the hardware or this code can't do */
    bool unsupported() const { return mUnsupported; }

private:
    struct Slice {
        SliceHeader header;
        std::vector<uint8_t> nal;
    };

    /* a frame, or the fields of one */
    enum { TOP = 1, BOTTOM = 2, FRAME = 3 };

    struct Picture {
        std::shared_ptr<HwPicture> hw;
        int slot;                       /* -1: not a reference */
        int32_t poc[2];
        int32_t frameNum;
        int32_t wrap;                   /* the same, seen from the current picture */
        int longIndex;
        uint8_t fields;                 /* those decoded so far */
        uint8_t shortRef, longRef;      /* fields that are references */
        bool mbaff;
        bool open;                      /* its second field may still come */
        bool waiting;                   /* to be shown */
        int64_t time;

        int32_t order() const
        {
            if (fields != FRAME)
                return poc[fields == BOTTOM];
            return poc[0] < poc[1] ? poc[0] : poc[1];
        }
        bool reference() const { return shortRef | longRef; }
    };
    typedef std::shared_ptr<Picture> PictureRef;

    /* a reference list entry: a frame or a field */
    struct Ref {
        PictureRef pic;
        uint8_t fields;

        bool operator==(const Ref &o) const { return pic == o.pic && fields == o.fields; }
    };
    typedef std::vector<Ref> RefList;

    /* unused memory; frames come back from the threads that used them */
    struct Pool {
        std::mutex lock;
        std::vector<HwPicture *> pics;

        ~Pool();
    };

    bool activate(const Sps &sps);
    std::shared_ptr<HwPicture> newMemory();
    void computePoc(const SliceHeader &h, Picture *pic);
    void fillFrameNumGap(const SliceHeader &h);
    void buildLists(const Slice &s, int32_t poc, uint8_t refs[2][32]);
    static void addFields(const std::vector<PictureRef> &frames, bool isLong, uint8_t parity,
                          RefList *list);
    void modifyList(const SliceHeader &h, int l, RefList *list);
    void slideWindow();
    void mark(const SliceHeader &h, Picture *cur);
    void makeRoom(const PictureRef &pic);
    void store(const PictureRef &pic);
    void closeField();
    void limitDelay();
    void updateWraps(int32_t frameNum);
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
    bool mUnsupported;

    std::vector<Slice> mSlices;         /* of the picture that is being collected */
    int64_t mTime;

    std::vector<PictureRef> mDpb;
    PictureRef mField;                  /* a first field that waits for the second */
    std::deque<H264Frame> mOutput;
    std::shared_ptr<Pool> mFree;

    /* the reference picture before, for the picture order count */
    int32_t mPrevPocMsb, mPrevPocLsb;
    int32_t mPrevFrameNum, mPrevRefFrameNum, mFrameNumOffset;
    bool mPrevReset;                    /* the picture before had a marking command 5 */
    bool mStarted;                      /* there was a picture to start from */
    bool mOpenStart;                    /* and it was not an IDR picture */
    int32_t mStartPoc;
};

#endif

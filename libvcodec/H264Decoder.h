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

class H264Decoder : public VideoDecoder {
public:
    H264Decoder();
    virtual ~H264Decoder();

    virtual bool init(const char *firmware);
    virtual void data(const uint8_t *data, size_t size, int64_t time);
    virtual void endPicture();
    virtual void drain();
    virtual void flush();
    virtual bool getFrame(VideoFrame *frame);
    virtual void wait() { mHw.wait(); }
    virtual mm_context *context() const { return mHw.context(); }
    virtual unsigned errors() const { return mErrors; }
    virtual bool unsupported() const { return mUnsupported; }

    /* one NAL unit, without start code */
    void nal(const uint8_t *data, size_t size, int64_t time);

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

    bool activate(const Sps &sps);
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
    std::deque<VideoFrame> mOutput;

    /* the reference picture before, for the picture order count */
    int32_t mPrevPocMsb, mPrevPocLsb;
    int32_t mPrevFrameNum, mPrevRefFrameNum, mFrameNumOffset;
    bool mPrevReset;                    /* the picture before had a marking command 5 */
    bool mStarted;                      /* there was a picture to start from */
    bool mOpenStart;                    /* and it was not an IDR picture */
    int32_t mStartPoc;
};

#endif

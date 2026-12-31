/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Decoder for MPEG-4 part 2, simple and advanced simple profile (DivX, Xvid). One job of the
 * video hardware decodes a whole picture; a program on the VCE reads all but its header.
 */
#ifndef HAWAII_MPEG4_DECODER_H
#define HAWAII_MPEG4_DECODER_H

#include <atomic>
#include <deque>
#include <set>
#include <vector>

#include "Mpeg4Rewriter.h"
#include "VceHw.h"

class Mpeg4Decoder : public VideoDecoder {
public:
    Mpeg4Decoder();
    virtual ~Mpeg4Decoder();

    virtual bool init(const char *firmware);
    virtual void data(const uint8_t *data, size_t size, int64_t time);
    virtual void endPicture();
    virtual void drain();
    virtual void flush();
    virtual bool getFrame(VideoFrame *frame);
    virtual void wait();
    virtual mm_context *context() const { return mVce; }
    virtual unsigned errors() const { return mErrors + mFailed; }
    virtual bool unsupported() const { return mUnsupported; }

private:
    /* what a picture in flight needs */
    struct Job {
        ion_buffer *program;
        ion_buffer *stream;
    };

    /* a picture that others refer to */
    struct Reference {
        std::shared_ptr<HwPicture> pic;
        int64_t ticks;
    };

    static void jobDone(void *cookie, uint32_t status, uint32_t id, void *data);
    void layer(const uint8_t *data, size_t size);
    void group(const uint8_t *data, size_t size);
    /* data has the last byte of the start code */
    void picture(const uint8_t *data, size_t size, int64_t time);
    int64_t updateTime(const Vop &vop);
    bool decode(const Vop &vop, int64_t ticks, const uint8_t *data, size_t size,
                const HwPicture &cur, const HwPicture &past);
    bool decodeGlobal(Vop vop, int64_t ticks, const uint8_t *data, size_t size);
    uint8_t *address(const HwPicture &pic, unsigned x, unsigned y, bool chroma) const;
    void copyMacroblock(const HwPicture &from, const HwPicture &to, unsigned number) const;
    void warp(const GlobalMotion &motion, const HwPicture &from, const HwPicture &to);
    int fieldsFromPast(int64_t ticks);
    void setTimes(int64_t ticks);
    void fillState(const Vop &vop, size_t size, uint8_t *state) const;
    void show(const std::shared_ptr<HwPicture> &pic);
    void showWaiting();

    mm_context *mVce;
    std::vector<uint32_t> mFirmware;
    ion_buffer *mTopContext;
    ion_buffer *mMotion;            /* vectors of the last picture that is not a B picture */
    Job mJobs[8];
    unsigned mJob;
    VceJob mRegs;
    PictureMemory mMemory;

    Vol mVol;
    std::vector<uint8_t> mRewritten;    /* a picture the program would not decode right */
    std::vector<MbMotion> mMotions;     /* of the future picture */
    bool mFieldMotion;                  /* it may have some for fields */
    std::vector<uint8_t> mReference;    /* a copy for global motion */
    uint8_t mVersion;               /* of the visual object */
    unsigned mMbWidth, mMbHeight;
    bool mUnsupported;
    unsigned mErrors;
    std::atomic<unsigned> mFailed;

    int64_t mTimeBase, mLastTimeBase;   /* in seconds */
    int64_t mFieldDistance;         /* ticks from a picture to the next, for interlaced ones */
    Reference mPast, mFuture;       /* the last one decoded is the future one */
    bool mReorder;                  /* there may be B pictures */
    bool mWaiting;                  /* the future picture was not shown yet */

    unsigned mInBuffer;             /* pictures in this buffer */
    bool mSkipEmpty;                /* and there were two in the one before */

    /* times of the pictures not yet shown: some files have them in the order of the display,
     * others in that of the stream */
    std::multiset<int64_t> mTimes;
    int64_t mLastTime;
    std::deque<VideoFrame> mOutput;
};

#endif

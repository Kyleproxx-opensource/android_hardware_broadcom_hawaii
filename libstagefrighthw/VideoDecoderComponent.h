/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The video decoders as OMX components. Android's own base class does the buffer and state
 * handling; here compressed data goes in, and pictures are converted to what the client wants.
 */
#ifndef HAWAII_VIDEO_DECODER_COMPONENT_H
#define HAWAII_VIDEO_DECODER_COMPONENT_H

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include <media/stagefright/omx/SoftVideoDecoderOMXComponent.h>

#include "../libvcodec/VideoDecoder.h"

class HwComposer;
class HwImgBuf;

namespace android {

class VideoDecoderComponent : public SoftVideoDecoderOMXComponent {
public:
    struct Codec {
        const char *role, *mime;
        OMX_VIDEO_CODINGTYPE coding;
        const CodecProfileLevel *profiles;
        size_t profileCount;
        const char *firmware;
    };

    virtual OMX_ERRORTYPE initCheck() const override;
    virtual void prepareForDestruction() override;

protected:
    /* takes over the decoder */
    VideoDecoderComponent(const char *name, const Codec &codec, VideoDecoder *decoder,
                          const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
                          OMX_COMPONENTTYPE **component);
    virtual ~VideoDecoderComponent();

    virtual void onQueueFilled(OMX_U32 portIndex) override;
    virtual void onPortFlushCompleted(OMX_U32 portIndex) override;
    virtual void onReset() override;

    virtual OMX_ERRORTYPE internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params) override;
    virtual OMX_ERRORTYPE internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params) override;
    virtual OMX_ERRORTYPE getExtensionIndex(const char *name, OMX_INDEXTYPE *index) override;

private:
    void restart();
    void fail(OMX_ERRORTYPE error);
    /* false: nothing to give out, or it has to wait */
    bool output();
    bool fetch();
    void waitLoop();
    bool prepareOutput(const VideoFrame &f);
    HwImgBuf *describe(const VideoFrame &f, uint32_t width, uint32_t height);
    bool toScreen(const VideoFrame &f, const native_handle_t *handle);
    bool toMemory(const VideoFrame &f, uint8_t *out);

    /* a picture in rows, for clients that don't use buffers of gralloc */
    struct Rows {
        ion_buffer *mem;
        mm_context *done;       /* comes after the conversion */
        uint32_t stride, height;
        uint32_t rows;              /* there may be more than height */
        bool ok;                /* conversion was started */
        uint32_t serial;
    };
    void toRows(const VideoFrame &f, Rows *rows);

    const std::unique_ptr<VideoDecoder> mDecoder;
    HwComposer *mV3d, *mIsp;
    bool mReady;
    bool mNative;               /* the output buffers are of gralloc */
    bool mFailed;
    bool mInputEnded, mOutputEnded;
    std::deque<VideoFrame> mFrames;      /* the next ones to give out */
    enum { kAhead = 3 };
    Rows mRows[kAhead];         /* of mFrames, from mFirst on */
    unsigned mFirst;
    uint32_t mSerial;           /* the last one started */
    uint32_t mRowsReady;        /* the one that the hardware is done with */

    /* A thread that waits for the hardware, for this one has to look after the input meanwhile.
     * It continues by asking for the parameter kRowsReady, which takes the component's lock. */
    std::thread mWaiter;
    std::mutex mWaitLock;
    std::condition_variable mWaitCond;
    mm_context *mWaitWork;
    uint32_t mWaitSerial;
    bool mStop;
    OMX_COMPONENTTYPE *mSelf;
};

class H264DecoderComponent : public VideoDecoderComponent {
public:
    static const char *const kName;
    static const char *const kRole;

    H264DecoderComponent(const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
                         OMX_COMPONENTTYPE **component);
};

class Mpeg4DecoderComponent : public VideoDecoderComponent {
public:
    static const char *const kName;
    static const char *const kRole;

    Mpeg4DecoderComponent(const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
                          OMX_COMPONENTTYPE **component);
};

}  // namespace android

#endif

/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The H.264 encoder as an OMX component. Android's own base class does the buffer and state
 * handling; here pictures from memory, the camera or a surface go in, and a stream comes out.
 */
#ifndef HAWAII_H264_ENCODER_COMPONENT_H
#define HAWAII_H264_ENCODER_COMPONENT_H

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include <cutils/native_handle.h>
#include <media/stagefright/omx/SoftVideoEncoderOMXComponent.h>

#include "../libvcodec/H264Encoder.h"
#include "../libvcodec/RateControl.h"

namespace android {

class H264EncoderComponent : public SoftVideoEncoderOMXComponent {
public:
    static const char *const kName;
    static const char *const kRole;

    H264EncoderComponent(const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
                         OMX_COMPONENTTYPE **component);
    virtual OMX_ERRORTYPE initCheck() const override;
    virtual void prepareForDestruction() override;

protected:
    virtual ~H264EncoderComponent();

    virtual void onQueueFilled(OMX_U32 portIndex) override;
    virtual void onPortFlushCompleted(OMX_U32 portIndex) override;
    virtual void onReset() override;

    virtual OMX_ERRORTYPE internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params) override;
    virtual OMX_ERRORTYPE internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params) override;
    virtual OMX_ERRORTYPE internalSetConfig(OMX_INDEXTYPE index, const OMX_PTR params,
            bool *frameConfig) override;
    virtual OMX_ERRORTYPE getExtensionIndex(const char *name, OMX_INDEXTYPE *index) override;

private:
    struct Picture {
        int64_t time;
        bool done, ok, key;
        std::vector<uint8_t> data;
    };

    bool start();
    void stop();
    void fail(OMX_ERRORTYPE error);
    bool prepare(const OMX_BUFFERHEADERTYPE *header);
    bool prepareFromMemory(const uint8_t *data);
    bool prepareFromBuffer(const uint8_t *data, size_t size);
    buffer_handle_t import(buffer_handle_t handle);
    void dropImported();
    HwImgBuf *wrap(uint32_t phys, uint8_t *virt, uint32_t size, uint32_t stride, uint32_t rows,
                   uint32_t format, uint32_t layout) const;
    bool output();
    void codeLoop();
    void tellLoop();
    void code(Picture *p);

    H264Encoder mEncoder;
    RateControl mControl;           /* only for the thread */
    ion_buffer *mInput;             /* pictures from memory are copied to here */
    /* buffers of the camera by their address, which stays theirs as long as we have them */
    std::map<uint32_t, native_handle_t *> mImported;
    bool mReady, mStarted, mFailed;
    bool mSentHeaders, mPrependHeaders;
    bool mInputEnded, mOutputEnded;
    uint32_t mInterval;             /* of I pictures; 0: only the first */
    int64_t mLastTime;

    std::mutex mCodeLock;           /* for all below */
    std::condition_variable mCodeCond, mNewsCond;
    std::deque<Picture> mPictures;
    uint32_t mSinceKey;
    bool mWantKey, mNewBitrate, mBusy, mNews, mStop;
    std::thread mCoder, mTeller;
    OMX_COMPONENTTYPE *mSelf;
};

}  // namespace android

#endif

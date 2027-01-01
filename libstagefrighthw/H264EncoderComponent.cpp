/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "H264EncoderComponent"

#include <string.h>

#include <cutils/log.h>
#include <media/hardware/HardwareAPI.h>
#include <media/openmax/OMX_IndexExt.h>
#include <nativebase/nativebase.h>
#include <ui/Fence.h>

#include "../gralloc/WrapMemHandle.h"
#include "../gralloc/gralloc_priv.h"
#include "../libuip/formats.h"
#include "H264EncoderComponent.h"

namespace android {

static const char kFirmware[] = "/vendor/firmware/h264enc_vce.bin";

const char *const H264EncoderComponent::kName = "OMX.hawaii.video.h264.encoder";
const char *const H264EncoderComponent::kRole = "video_encoder.avc";

enum {
    kPrependHeaders = 0x7f000011,
    kPictureCoded,
};

enum { kFenceTimeoutMs = 1000 };
enum { kInputBuffers = 4, kOutputBuffers = 4, kOutputSize = 256 * 1024 };

/* more than the camera has */
enum { kMaxImported = 24 };

static const private_module_t *grallocModule()
{
    static const hw_module_t *module;
    if (!module && hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &module))
        module = NULL;
    return reinterpret_cast<const private_module_t *>(module);
}

static const CodecProfileLevel kProfiles[] = {
    { OMX_VIDEO_AVCProfileBaseline, OMX_VIDEO_AVCLevel4 },
};

template <class T> static bool isFor(const OMX_PTR params, OMX_U32 port)
{
    const T *p = (const T *)params;
    return p->nSize >= sizeof(T) && p->nPortIndex == port;
}

H264EncoderComponent::H264EncoderComponent(const char *name, const OMX_CALLBACKTYPE *callbacks,
                                           OMX_PTR appData, OMX_COMPONENTTYPE **component) :
    SoftVideoEncoderOMXComponent(name, kRole, OMX_VIDEO_CodingAVC, kProfiles,
                                 sizeof(kProfiles) / sizeof(kProfiles[0]), 176, 144, callbacks,
                                 appData, component),
    mInput(NULL), mReady(false), mStarted(false), mFailed(false), mSentHeaders(false),
    mPrependHeaders(false), mInputEnded(false), mOutputEnded(false), mInterval(30), mLastTime(0),
    mSinceKey(0), mWantKey(false), mNewBitrate(false), mBusy(false), mNews(false), mStop(false),
    mSelf(*component)
{
    initPorts(kInputBuffers, kOutputBuffers, kOutputSize, "video/avc", 2u);
    mReady = mEncoder.init(kFirmware);
    mCoder = std::thread([this] { codeLoop(); });
    mTeller = std::thread([this] { tellLoop(); });
}

H264EncoderComponent::~H264EncoderComponent()
{
    dropImported();
    if (mInput)
        ion_free_buffer(mInput);
}

void H264EncoderComponent::prepareForDestruction()
{
    {
        std::lock_guard<std::mutex> l(mCodeLock);
        mStop = true;
        mCodeCond.notify_all();
        mNewsCond.notify_all();
    }
    mCoder.join();
    mTeller.join();
    SoftVideoEncoderOMXComponent::prepareForDestruction();
}

OMX_ERRORTYPE H264EncoderComponent::initCheck() const
{
    return mReady ? OMX_ErrorNone : OMX_ErrorInsufficientResources;
}

/* ---- parameters ---- */

OMX_ERRORTYPE H264EncoderComponent::getExtensionIndex(const char *name, OMX_INDEXTYPE *index)
{
    if (!strcmp(name, "OMX.google.android.index.prependSPSPPSToIDRFrames")) {
        *(int32_t *)index = kPrependHeaders;
        return OMX_ErrorNone;
    }
    return SoftVideoEncoderOMXComponent::getExtensionIndex(name, index);
}

OMX_ERRORTYPE H264EncoderComponent::internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params)
{
    switch ((int32_t)index) {
    case OMX_IndexParamVideoBitrate: {
        if (!isFor<OMX_VIDEO_PARAM_BITRATETYPE>(params, kOutputPortIndex))
            return OMX_ErrorBadParameter;
        OMX_VIDEO_PARAM_BITRATETYPE *p = (OMX_VIDEO_PARAM_BITRATETYPE *)params;
        p->eControlRate = OMX_Video_ControlRateVariable;
        p->nTargetBitrate = mBitrate;
        return OMX_ErrorNone;
    }
    case OMX_IndexParamVideoAvc: {
        if (!isFor<OMX_VIDEO_PARAM_AVCTYPE>(params, kOutputPortIndex))
            return OMX_ErrorBadParameter;
        OMX_VIDEO_PARAM_AVCTYPE *p = (OMX_VIDEO_PARAM_AVCTYPE *)params;
        const OMX_U32 size = p->nSize;
        const OMX_VERSIONTYPE version = p->nVersion;
        memset(p, 0, sizeof(*p));
        p->nSize = size;
        p->nVersion = version;
        p->nPortIndex = kOutputPortIndex;
        p->nPFrames = mInterval - 1;
        p->nRefFrames = 1;
        p->bUseHadamard = OMX_TRUE;
        p->eProfile = OMX_VIDEO_AVCProfileBaseline;
        p->eLevel = OMX_VIDEO_AVCLevel4;
        p->nAllowedPictureTypes = OMX_VIDEO_PictureTypeI | OMX_VIDEO_PictureTypeP;
        p->bFrameMBsOnly = OMX_TRUE;
        return OMX_ErrorNone;
    }
    case OMX_IndexParamConsumerUsageBits:
        /* gralloc gives such buffers an image for the converter */
        *(OMX_U32 *)params = GRALLOC_USAGE_HW_VIDEO_ENCODER;
        return OMX_ErrorNone;
    case kPictureCoded:
        onQueueFilled(kOutputPortIndex);
        return OMX_ErrorNone;
    }
    return SoftVideoEncoderOMXComponent::internalGetParameter(index, params);
}

OMX_ERRORTYPE H264EncoderComponent::internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params)
{
    switch ((int32_t)index) {
    case OMX_IndexParamVideoBitrate: {
        if (!isFor<OMX_VIDEO_PARAM_BITRATETYPE>(params, kOutputPortIndex))
            return OMX_ErrorBadParameter;
        const OMX_VIDEO_PARAM_BITRATETYPE *p = (const OMX_VIDEO_PARAM_BITRATETYPE *)params;
        if (p->eControlRate != OMX_Video_ControlRateVariable &&
                p->eControlRate != OMX_Video_ControlRateConstant)
            return OMX_ErrorUnsupportedSetting;
        mBitrate = p->nTargetBitrate;
        return OMX_ErrorNone;
    }
    case OMX_IndexParamVideoAvc: {
        if (!isFor<OMX_VIDEO_PARAM_AVCTYPE>(params, kOutputPortIndex))
            return OMX_ErrorBadParameter;
        const OMX_VIDEO_PARAM_AVCTYPE *p = (const OMX_VIDEO_PARAM_AVCTYPE *)params;
        if (p->eProfile != OMX_VIDEO_AVCProfileBaseline)
            return OMX_ErrorUnsupportedSetting;
        /* 0xffffffff P pictures: all but the first */
        mInterval = p->nPFrames + 1;
        return OMX_ErrorNone;
    }
    case OMX_IndexParamPortDefinition: {
        const OMX_PARAM_PORTDEFINITIONTYPE *p = (const OMX_PARAM_PORTDEFINITIONTYPE *)params;
        if (p->nSize >= sizeof(*p) && p->nPortIndex == kInputPortIndex) {
            const OMX_VIDEO_PORTDEFINITIONTYPE &v = p->format.video;
            if (v.nFrameWidth < 64 || v.nFrameHeight < 64 || v.nFrameWidth > 1920 ||
                    v.nFrameHeight > 1920 || v.nFrameWidth & 1 || v.nFrameHeight & 1 ||
                    v.nFrameWidth * v.nFrameHeight > 1920 * 1088)
                return OMX_ErrorUnsupportedSetting;
        }
        break;
    }
    case kPrependHeaders:
        mPrependHeaders = ((const PrependSPSPPSToIDRFramesParams *)params)->bEnable;
        return OMX_ErrorNone;
    }
    const OMX_ERRORTYPE err = SoftVideoEncoderOMXComponent::internalSetParameter(index, params);
    /* the handles of the camera take less than the buffers of a surface */
    OMX_PARAM_PORTDEFINITIONTYPE *in = &editPortInfo(kInputPortIndex)->mDef;
    if (mInputDataIsMeta || in->format.video.eColorFormat == OMX_COLOR_FormatAndroidOpaque)
        in->nBufferSize = sizeof(VideoNativeHandleMetadata);
    return err;
}

OMX_ERRORTYPE H264EncoderComponent::internalSetConfig(OMX_INDEXTYPE index, const OMX_PTR params,
        bool *frameConfig)
{
    switch ((int32_t)index) {
    case OMX_IndexConfigVideoIntraVOPRefresh: {
        if (!isFor<OMX_CONFIG_INTRAREFRESHVOPTYPE>(params, kOutputPortIndex))
            return OMX_ErrorBadParameter;
        std::lock_guard<std::mutex> l(mCodeLock);
        mWantKey |= ((const OMX_CONFIG_INTRAREFRESHVOPTYPE *)params)->IntraRefreshVOP;
        return OMX_ErrorNone;
    }
    case OMX_IndexConfigVideoBitrate: {
        if (!isFor<OMX_VIDEO_CONFIG_BITRATETYPE>(params, kOutputPortIndex))
            return OMX_ErrorBadParameter;
        std::lock_guard<std::mutex> l(mCodeLock);
        mBitrate = ((const OMX_VIDEO_CONFIG_BITRATETYPE *)params)->nEncodeBitrate;
        mNewBitrate = true;
        return OMX_ErrorNone;
    }
    case OMX_IndexConfigPriority:
    case OMX_IndexConfigOperatingRate:
        return OMX_ErrorNone;       /* only hints */
    }
    return SoftVideoEncoderOMXComponent::internalSetConfig(index, params, frameConfig);
}

/* ---- the thread that codes ---- */

/* with the lock, which it gives up meanwhile */
void H264EncoderComponent::code(Picture *p)
{
    const bool key = mWantKey || mEncoder.needsKey() || (mInterval && mSinceKey >= mInterval);
    if (mNewBitrate)
        mControl.setBitrate(mBitrate);
    mWantKey = mNewBitrate = false;
    const int64_t time = p->time;
    std::vector<uint8_t> data;
    mCodeLock.unlock();

    unsigned qp = mControl.pick(key, time);
    bool ok = mEncoder.code(key, qp, &data);
    while (ok && mControl.again(key, data.size() * 8, &qp))
        ok = mEncoder.code(key, qp, &data);
    mEncoder.finish();
    if (ok)
        mControl.done(key, data.size() * 8, qp);

    mCodeLock.lock();
    mSinceKey = key ? 1 : mSinceKey + 1;
    p->ok = ok;
    p->key = key;
    p->data.swap(data);
    p->done = true;
}

void H264EncoderComponent::codeLoop()
{
    std::unique_lock<std::mutex> l(mCodeLock);
    while (!mStop) {
        Picture *next = NULL;
        for (Picture &p : mPictures) {
            if (!p.done) {
                next = &p;
                break;
            }
        }
        if (!next) {
            mCodeCond.wait(l);
            continue;
        }
        /* nobody removes it before it is done, and a deque does not move it */
        mBusy = true;
        code(next);
        mBusy = false;
        mCodeCond.notify_all();
        mNews = true;
        mNewsCond.notify_all();
    }
}

/*
 * Goes on with the buffers after each coded picture. The thread that codes must not do this: it
 * would prepare the next picture instead of coding the one that waits.
 */
void H264EncoderComponent::tellLoop()
{
    std::unique_lock<std::mutex> l(mCodeLock);
    while (!mStop) {
        if (!mNews) {
            mNewsCond.wait(l);
            continue;
        }
        mNews = false;
        l.unlock();
        uint32_t dummy;
        mSelf->GetParameter(mSelf, (OMX_INDEXTYPE)kPictureCoded, &dummy);
        l.lock();
    }
}

/* ---- buffers ---- */

bool H264EncoderComponent::start()
{
    if (!mEncoder.configure(mWidth, mHeight)) {
        ALOGE("cannot encode %dx%d", mWidth, mHeight);
        return false;
    }
    const double rate = mFramerate ? mFramerate / 65536.0 : 30;
    mControl.start(mBitrate, rate, (mWidth + 15) / 16 * ((mHeight + 15) / 16));
    mSinceKey = 0;
    mWantKey = mNewBitrate = false;
    mLastTime = 0;
    mStarted = true;
    return true;
}

/* Forgets all pictures. The next one is an I picture. */
void H264EncoderComponent::stop()
{
    std::unique_lock<std::mutex> l(mCodeLock);
    /* those that wait are not worth the time */
    while (mBusy)
        mCodeCond.wait(l);
    mPictures.clear();
    dropImported();
    mStarted = false;
    mInputEnded = mOutputEnded = false;
}

void H264EncoderComponent::fail(OMX_ERRORTYPE error)
{
    if (!mFailed)
        notify(OMX_EventError, error, 0, NULL);
    mFailed = true;
}

HwImgBuf *H264EncoderComponent::wrap(uint32_t phys, uint8_t *virt, uint32_t size, uint32_t stride,
                                     uint32_t rows, uint32_t format, uint32_t layout) const
{
    HwImgBuf *img = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *mem = new WrapMemHandle(phys, virt, size);
    img->setMemHandle(mem);
    mem->release();
    img->setGeometry(stride, rows);
    img->setFormat(format, layout, 3);
    img->setCrop(mWidth, mHeight);
    return img;
}

bool H264EncoderComponent::prepareFromMemory(const uint8_t *in)
{
    /* the converter wants all planes and rows to start at a multiple of 32 */
    const uint32_t stride = ALIGN_UP(mWidth, 32), rows = ALIGN_UP(mHeight, 4);
    const uint32_t size = ALIGN_UP(stride * rows * 3 / 2, 4096u);
    if (mInput && mInput->size < size) {
        ion_free_buffer(mInput);
        mInput = NULL;
    }
    if (!mInput)
        mInput = ion_alloc_buffer(size, 0, 0, ION_FLAG_HEAP_SELECT | ION_FLAG_USER_MAP |
                                  ION_FLAG_WRITECOMBINE);
    if (!mInput)
        return false;
    const bool planar = mColorFormat == OMX_COLOR_FormatYUV420Planar;
    uint8_t *out = mInput->virt;
    for (int plane = 0; plane < (planar ? 3 : 2); ++plane) {
        const uint32_t dx = plane && planar ? 2 : 1, dy = plane ? 2 : 1;
        for (uint32_t y = 0; y < mHeight / dy; ++y, in += mWidth / dx)
            memcpy(out + y * (stride / dx), in, mWidth / dx);
        out += stride / dx * (rows / dy);
    }
    HwImgBuf *img = wrap(mInput->phys, mInput->virt, mInput->size, stride, rows,
                         planar ? FMT_YUV420P : FMT_YUV420SP, LAYOUT_LINEAR);
    const bool ok = mEncoder.prepare(img);
    delete img;
    return ok;
}

/* The camera runs in another process, so its buffers must be opened here first. */
buffer_handle_t H264EncoderComponent::import(buffer_handle_t handle)
{
    const private_module_t *gralloc = grallocModule();
    if (!gralloc || !handle || handle->numFds != private_handle_t::kNumFds ||
            handle->numInts != private_handle_t::kNumInts)
        return NULL;
    const uint32_t phys = static_cast<const private_handle_t *>(handle)->img_phys;
    auto it = mImported.find(phys);
    if (it != mImported.end())
        return it->second;
    if (mImported.size() >= kMaxImported)
        dropImported();
    native_handle_t *copy = native_handle_clone(handle);
    if (!copy)
        return NULL;
    if (gralloc->base.registerBuffer(&gralloc->base, copy)) {
        ALOGE("cannot open a buffer of the camera");
        native_handle_close(copy);
        native_handle_delete(copy);
        return NULL;
    }
    mImported[phys] = copy;
    return copy;
}

void H264EncoderComponent::dropImported()
{
    const private_module_t *gralloc = grallocModule();
    for (auto &i : mImported) {
        gralloc->base.unregisterBuffer(&gralloc->base, i.second);
        native_handle_close(i.second);
        native_handle_delete(i.second);
    }
    mImported.clear();
}

/* what the camera or a surface has, without a copy */
bool H264EncoderComponent::prepareFromBuffer(const uint8_t *data, size_t size)
{
    MetadataBufferType type = kMetadataBufferTypeInvalid;
    if (size >= sizeof(type))
        memcpy(&type, data, sizeof(type));
    buffer_handle_t handle = NULL;
    if (type == kMetadataBufferTypeANWBuffer && size >= sizeof(VideoNativeMetadata)) {
        VideoNativeMetadata *m = (VideoNativeMetadata *)data;
        if (m->nFenceFd >= 0) {
            sp<Fence> fence = new Fence(m->nFenceFd);
            m->nFenceFd = -1;
            if (fence->wait(kFenceTimeoutMs) != OK) {
                ALOGE("nobody finished the picture");
                return false;
            }
        }
        handle = m->pBuffer ? m->pBuffer->handle : NULL;
    } else if (type == kMetadataBufferTypeGrallocSource && size >= sizeof(VideoGrallocMetadata)) {
        handle = ((const VideoGrallocMetadata *)data)->pHandle;
    } else if (type == kMetadataBufferTypeNativeHandleSource &&
            size >= sizeof(VideoNativeHandleMetadata)) {
        handle = import(((const VideoNativeHandleMetadata *)data)->pHandle);
    }
    private_handle_t *h = static_cast<private_handle_t *>(const_cast<native_handle_t *>(handle));
    if (!h || h->numInts != private_handle_t::kNumInts || !h->mm || !h->img_size ||
            h->width < (uint32_t)mWidth || h->height < (uint32_t)mHeight) {
        ALOGE("not a buffer for this encoder: type %d, handle %p", type, handle);
        return false;
    }

    uint32_t format;
    switch (h->format) {
    case HAL_PIXEL_FORMAT_YV12:
        /* the converter knows no planes of YV12 order, but the camera uses I420 */
        if (!(h->usage & (USAGE_ALIGN_16 | USAGE_TILED_VIDEO))) {
            ALOGE("YV12 is not supported");
            return false;
        }
        format = h->usage & USAGE_TILED_VIDEO ? FMT_YUV420SP : FMT_YUV420P;
        break;
    case HAL_PIXEL_FORMAT_RGBA_8888:
    case HAL_PIXEL_FORMAT_RGBX_8888:
        format = 0x01;
        break;
    case HAL_PIXEL_FORMAT_RGB_565:
        format = 0x05;
        break;
    default:
        ALOGE("format 0x%x is not supported", h->format);
        return false;
    }
    if (h->usage & (USAGE_TILED_VIDEO | USAGE_SINGLE_IMAGE)) {
        ALOGE("tiles are not supported, usage 0x%x", h->usage);
        return false;
    }
    HwComposer *isp = getISPComposer();
    HwImgBuf *img = wrap(h->img_phys, h->img_virt, h->img_size, h->img_stride, h->img_vstride,
                         format, LAYOUT_LINEAR);
    mm_write(h->mm, NULL, isp->getInterlock(), 0, 0, 0, NULL);
    const bool ok = mEncoder.prepare(img);
    delete img;
    return ok;
}

bool H264EncoderComponent::prepare(const OMX_BUFFERHEADERTYPE *header)
{
    const uint8_t *data = header->pBuffer + header->nOffset;
    if (mInputDataIsMeta)
        return prepareFromBuffer(data, header->nFilledLen);
    if (header->nFilledLen < (uint32_t)mWidth * mHeight * 3 / 2) {
        ALOGE("only %u bytes", (unsigned)header->nFilledLen);
        return false;
    }
    return prepareFromMemory(data);
}

/* gives a coded picture out, if there is one and a buffer for it */
bool H264EncoderComponent::output()
{
    List<BufferInfo *> &out = getPortQueue(kOutputPortIndex);
    if (out.empty() || mOutputEnded || !mStarted)
        return false;
    BufferInfo *info = *out.begin();
    OMX_BUFFERHEADERTYPE *header = info->mHeader;
    std::vector<uint8_t> data;
    header->nFlags = 0;
    header->nTimeStamp = 0;
    if (!mSentHeaders) {
        data = mEncoder.headers();
        header->nFlags = OMX_BUFFERFLAG_CODECCONFIG;
        mSentHeaders = true;
    } else {
        std::lock_guard<std::mutex> l(mCodeLock);
        if (mPictures.empty()) {
            if (!mInputEnded)
                return false;
            header->nFlags = OMX_BUFFERFLAG_EOS;
            header->nTimeStamp = mLastTime;
            mOutputEnded = true;
        } else {
            Picture &p = mPictures.front();
            if (!p.done)
                return false;
            const bool ok = p.ok;
            if (ok) {
                if (p.key && mPrependHeaders)
                    data = mEncoder.headers();
                data.insert(data.end(), p.data.begin(), p.data.end());
                header->nFlags = OMX_BUFFERFLAG_ENDOFFRAME |
                                 (p.key ? OMX_BUFFERFLAG_SYNCFRAME : 0);
                header->nTimeStamp = p.time;
            }
            mPictures.pop_front();
            if (!ok || data.size() > header->nAllocLen) {
                ALOGE("a picture is lost, %zu bytes", data.size());
                mWantKey = true;        /* the others would refer to it */
                return true;
            }
        }
    }
    header->nOffset = 0;
    header->nFilledLen = data.size();
    if (!data.empty())
        memcpy(header->pBuffer, &data[0], data.size());
    out.erase(out.begin());
    info->mOwnedByUs = false;
    notifyFillBufferDone(header);
    return true;
}

void H264EncoderComponent::onQueueFilled(OMX_U32)
{
    if (mFailed)
        return;
    List<BufferInfo *> &in = getPortQueue(kInputPortIndex);
    for (;;) {
        while (output())
            ;
        if (in.empty() || mInputEnded)
            return;
        {
            std::lock_guard<std::mutex> l(mCodeLock);
            if (mPictures.size() >= H264Encoder::kPrepared)
                return;
        }
        BufferInfo *info = *in.begin();
        OMX_BUFFERHEADERTYPE *header = info->mHeader;
        if (!mStarted && !start()) {
            fail(OMX_ErrorUnsupportedSetting);
            return;
        }
        if (header->nFilledLen) {
            mLastTime = header->nTimeStamp;
            if (prepare(header)) {
                Picture p = { header->nTimeStamp, false, false, false, std::vector<uint8_t>() };
                std::lock_guard<std::mutex> l(mCodeLock);
                mPictures.push_back(p);
                mCodeCond.notify_all();
            } else {
                ALOGE("a picture is left out");
            }
        }
        if (header->nFlags & OMX_BUFFERFLAG_EOS)
            mInputEnded = true;
        in.erase(in.begin());
        info->mOwnedByUs = false;
        notifyEmptyBufferDone(header);
    }
}

/* ---- commands ---- */

void H264EncoderComponent::onPortFlushCompleted(OMX_U32 portIndex)
{
    if (portIndex == kInputPortIndex)
        stop();
}

void H264EncoderComponent::onReset()
{
    SoftVideoEncoderOMXComponent::onReset();
    stop();
    mFailed = mSentHeaders = false;
}

}  // namespace android

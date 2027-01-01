/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "VideoDecoderComponent"

#include <string.h>

#include <cutils/log.h>
#include <media/hardware/HardwareAPI.h>

#include "../gralloc/WrapMemHandle.h"
#include "../gralloc/gralloc_priv.h"
#include "../libuip/formats.h"
#include "../libvcodec/H264Decoder.h"
#include "../libvcodec/Mpeg4Decoder.h"
#include "VideoDecoderComponent.h"

namespace android {

enum {
    kEnableNativeBuffers = 0x7f000001,
    kNativeBufferUsage,
    kUseNativeBuffer2,
    kRowsReady,
};

enum { kInputBuffers = 4, kInputSize = 768 * 1024, kOutputBuffers = 4 };

/* keeps a picture until the hardware has read it */
class FrameMemory : public WrapMemHandle {
public:
    FrameMemory(const std::shared_ptr<HwPicture> &pic) :
        WrapMemHandle(pic->yuv->phys, pic->yuv->virt, pic->yuv->size), mPic(pic) {}

private:
    std::shared_ptr<HwPicture> mPic;
};

static void mmCallback(void *, uint32_t, uint32_t, void *) {}

static const private_module_t *grallocModule()
{
    static const hw_module_t *module;
    if (!module && hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &module))
        module = NULL;
    return reinterpret_cast<const private_module_t *>(module);
}

VideoDecoderComponent::VideoDecoderComponent(const char *name, const Codec &codec,
                                             VideoDecoder *decoder,
                                             const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
                                             OMX_COMPONENTTYPE **component) :
    SoftVideoDecoderOMXComponent(name, codec.role, codec.coding, codec.profiles,
                                 codec.profileCount, 320, 240, callbacks, appData, component),
    mDecoder(decoder),
    mV3d(getV3DComposer()), mIsp(getISPComposer()), mReady(false), mNative(false), mRows(),
    mFirst(0), mSerial(0), mRowsReady(0), mWaitWork(NULL), mWaitSerial(0), mStop(false),
    mSelf(*component)
{
    restart();
    initPorts(kInputBuffers, kInputSize, kOutputBuffers, codec.mime, 2u);
    mWaiter = std::thread([this] { waitLoop(); });
    mReady = mV3d && mIsp && grallocModule() && mDecoder->init(codec.firmware);
}

VideoDecoderComponent::~VideoDecoderComponent()
{
    /* the converters may still be reading, and run code of this library when they are done */
    mDecoder->wait();
    if (mV3d)
        mV3d->barrier();
    if (mIsp)
        mIsp->barrier();
    for (Rows &r : mRows) {
        if (r.done)
            mm_close(r.done);
        if (r.mem)
            ion_free_buffer(r.mem);
    }
}

void VideoDecoderComponent::prepareForDestruction()
{
    {
        std::lock_guard<std::mutex> l(mWaitLock);
        mStop = true;
        mWaitCond.notify_one();
    }
    mWaiter.join();
    SoftVideoDecoderOMXComponent::prepareForDestruction();
}

OMX_ERRORTYPE VideoDecoderComponent::initCheck() const
{
    return mReady ? OMX_ErrorNone : OMX_ErrorInsufficientResources;
}

void VideoDecoderComponent::restart()
{
    mFailed = mInputEnded = mOutputEnded = false;
    mFrames.clear();
}

void VideoDecoderComponent::fail(OMX_ERRORTYPE error)
{
    if (!mFailed)
        notify(OMX_EventError, error, 0, NULL);
    mFailed = true;
}

/* ---- parameters ---- */

OMX_ERRORTYPE VideoDecoderComponent::getExtensionIndex(const char *name, OMX_INDEXTYPE *index)
{
    static const struct { const char *name; int32_t index; } kExtensions[] = {
        { "OMX.google.android.index.enableAndroidNativeBuffers", kEnableNativeBuffers },
        { "OMX.google.android.index.getAndroidNativeBufferUsage", kNativeBufferUsage },
        { "OMX.google.android.index.useAndroidNativeBuffer2", kUseNativeBuffer2 },
    };
    for (const auto &e : kExtensions) {
        if (!strcmp(name, e.name)) {
            *(int32_t *)index = e.index;
            return OMX_ErrorNone;
        }
    }
    return SoftVideoDecoderOMXComponent::getExtensionIndex(name, index);
}

OMX_ERRORTYPE VideoDecoderComponent::internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params)
{
    if ((int32_t)index == kEnableNativeBuffers) {
        const EnableAndroidNativeBuffersParams *p = (EnableAndroidNativeBuffersParams *)params;
        if (p->nSize < sizeof(*p) || p->nPortIndex != kOutputPortIndex)
            return OMX_ErrorBadParameter;
        const PortInfo *port = editPortInfo(kOutputPortIndex);
        if (mNative != !!p->enable && !port->mBuffers.empty())
            return OMX_ErrorIncorrectStateOperation;
        mNative = p->enable;
        return OMX_ErrorNone;
    }
    if (index == OMX_IndexParamVideoPortFormat) {
        /* they give back what they got */
        OMX_VIDEO_PARAM_PORTFORMATTYPE *p = (OMX_VIDEO_PARAM_PORTFORMATTYPE *)params;
        if (p->nSize >= sizeof(*p) && p->nPortIndex == kOutputPortIndex &&
                (int)p->eColorFormat == HAL_PIXEL_FORMAT_YV12)
            return OMX_ErrorNone;
    }
    return SoftVideoDecoderOMXComponent::internalSetParameter(index, params);
}

OMX_ERRORTYPE VideoDecoderComponent::internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params)
{
    if ((int32_t)index == kNativeBufferUsage) {
        GetAndroidNativeBufferUsageParams *p = (GetAndroidNativeBufferUsageParams *)params;
        if (p->nSize < sizeof(*p) || p->nPortIndex != kOutputPortIndex)
            return OMX_ErrorBadParameter;
        p->nUsage = USAGE_TILED_VIDEO | GRALLOC_USAGE_HW_TEXTURE;
        return OMX_ErrorNone;
    }
    if ((int32_t)index == kRowsReady) {
        mRowsReady = *(const uint32_t *)params;
        onQueueFilled(kOutputPortIndex);
        return OMX_ErrorNone;
    }
    OMX_ERRORTYPE err = SoftVideoDecoderOMXComponent::internalGetParameter(index, params);
    if (err == OMX_ErrorNone && index == OMX_IndexParamPortDefinition && mNative) {
        /* a window wants to know the format of gralloc */
        OMX_PARAM_PORTDEFINITIONTYPE *def = (OMX_PARAM_PORTDEFINITIONTYPE *)params;
        if (def->nPortIndex == kOutputPortIndex)
            def->format.video.eColorFormat = (OMX_COLOR_FORMATTYPE)HAL_PIXEL_FORMAT_YV12;
    }
    return err;
}

/* ---- decoding ---- */

void VideoDecoderComponent::onQueueFilled(OMX_U32)
{
    if (mFailed || mOutputPortSettingsChange != NONE)
        return;
    List<BufferInfo *> &in = getPortQueue(kInputPortIndex);
    for (;;) {
        while (fetch() || output())
            ;
        if (mFailed || mOutputPortSettingsChange != NONE || mInputEnded || in.empty() ||
                mFrames.size() >= (mNative ? 1 : kAhead))
            return;

        BufferInfo *info = *in.begin();
        OMX_BUFFERHEADERTYPE *header = info->mHeader;
        if (header->nOffset <= header->nAllocLen &&
                header->nFilledLen <= header->nAllocLen - header->nOffset && header->nFilledLen) {
            mDecoder->data(header->pBuffer + header->nOffset, header->nFilledLen,
                           header->nTimeStamp);
            /* a buffer has a whole picture */
            if (!(header->nFlags & OMX_BUFFERFLAG_CODECCONFIG))
                mDecoder->endPicture();
        }
        if (header->nFlags & OMX_BUFFERFLAG_EOS) {
            mDecoder->drain();
            mInputEnded = true;
        }
        in.erase(in.begin());
        info->mOwnedByUs = false;
        notifyEmptyBufferDone(header);
        if (mDecoder->unsupported())
            fail(OMX_ErrorUnsupportedSetting);
    }
}

/* gets a picture from the decoder and starts its conversion */
bool VideoDecoderComponent::fetch()
{
    VideoFrame f;
    if (mFrames.size() >= (mNative ? 1 : kAhead) || !mDecoder->getFrame(&f))
        return false;
    if (!mNative)
        toRows(f, &mRows[(mFirst + mFrames.size()) % kAhead]);
    mFrames.push_back(f);
    return true;
}

void VideoDecoderComponent::waitLoop()
{
    std::unique_lock<std::mutex> l(mWaitLock);
    while (!mStop) {
        mm_context *work = mWaitWork;
        if (!work) {
            mWaitCond.wait(l);
            continue;
        }
        uint32_t serial = mWaitSerial;
        mWaitWork = NULL;
        l.unlock();
        mm_sync(work);
        mSelf->GetParameter(mSelf, (OMX_INDEXTYPE)kRowsReady, &serial);
        l.lock();
    }
}

bool VideoDecoderComponent::output()
{
    if (mFailed || mOutputEnded || mOutputPortSettingsChange != NONE)
        return false;
    if (mFrames.empty() && !mInputEnded)
        return false;
    if (!mFrames.empty() && !prepareOutput(mFrames.front()))
        return false;
    List<BufferInfo *> &out = getPortQueue(kOutputPortIndex);
    if (out.empty())
        return false;
    const Rows &rows = mRows[mFirst];
    if (!mFrames.empty() && !mNative && rows.ok && rows.serial != mRowsReady) {
        std::lock_guard<std::mutex> l(mWaitLock);
        mWaitWork = rows.done;
        mWaitSerial = rows.serial;
        mWaitCond.notify_one();
        return false;
    }

    BufferInfo *info = *out.begin();
    OMX_BUFFERHEADERTYPE *header = info->mHeader;
    header->nOffset = 0;
    header->nFilledLen = 0;
    header->nFlags = 0;
    header->nTimeStamp = 0;
    if (!mFrames.empty()) {
        const VideoFrame &f = mFrames.front();
        bool ok = mNative ? toScreen(f, (const native_handle_t *)header->pBuffer) :
                            toMemory(f, header->pBuffer);
        header->nFilledLen = outputBufferWidth() * outputBufferHeight() * 3 / 2;
        header->nTimeStamp = f.time;
        mFrames.pop_front();
        if (!mNative)
            mFirst = (mFirst + 1) % kAhead;
        if (!ok) {
            ALOGE("a picture is lost");
            return true;        /* the buffer is for the next one */
        }
    } else {
        header->nFlags = OMX_BUFFERFLAG_EOS;
        mOutputEnded = true;
    }
    out.erase(out.begin());
    info->mOwnedByUs = false;
    notifyFillBufferDone(header);
    return true;
}

/* tells the client about another size; false if it needs new buffers first */
bool VideoDecoderComponent::prepareOutput(const VideoFrame &f)
{
    uint32_t width = ALIGN_UP(f.cropLeft + f.cropWidth, 2u);
    uint32_t height = ALIGN_UP(f.cropTop + f.cropHeight, 2u);
    CropSettingsMode mode = kCropSet;
    if (mCropLeft != f.cropLeft || mCropTop != f.cropTop || mCropWidth != f.cropWidth ||
            mCropHeight != f.cropHeight) {
        mCropLeft = f.cropLeft;
        mCropTop = f.cropTop;
        mCropWidth = f.cropWidth;
        mCropHeight = f.cropHeight;
        mode = kCropChanged;
    }
    bool wait;
    handlePortSettingsChange(&wait, width, height, OMX_COLOR_FormatYUV420Planar, mode);
    return !wait;
}

HwImgBuf *VideoDecoderComponent::describe(const VideoFrame &f, uint32_t width, uint32_t height)
{
    HwImgBuf *img = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *mem = new FrameMemory(f.pic);
    img->setMemHandle(mem);
    mem->release();
    img->setGeometry(f.width, f.height);
    img->setFormat(FMT_YUV420SP, LAYOUT_STRIPE128, 3);
    img->setCrop(width, height);
    return img;
}

/* Everything is queued only. The kernel keeps the order, also for who shows the buffer. */
bool VideoDecoderComponent::toScreen(const VideoFrame &f, const native_handle_t *handle)
{
    private_handle_t *h = static_cast<private_handle_t *>(const_cast<native_handle_t *>(handle));
    const private_module_t *gralloc = grallocModule();
    if (!h || h->format != HAL_PIXEL_FORMAT_YV12 || !(h->usage & USAGE_TILED_VIDEO) ||
            h->img_stride < f.cropLeft + f.cropWidth || h->img_vstride < f.cropTop + f.cropHeight) {
        ALOGE("not a buffer for this video");
        return false;
    }
    HwImgBuf *src = describe(f, f.width, f.height);
    HwImgBuf *dst = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *mem = new WrapMemHandle(h->img_phys, h->img_virt, h->img_size);
    dst->setMemHandle(mem);
    mem->release();
    dst->setGeometry(h->img_stride, h->img_vstride);
    dst->setFormat(FMT_YUV420SP, LAYOUT_TILED, 3);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, f.width, f.height);

    mm_context *v3d = mV3d->getInterlock();
    mm_write(mDecoder->context(), NULL, v3d, 0, 0, 0, NULL);
    mm_write(h->mm, NULL, v3d, 0, 0, 0, NULL);
    bool ok = !mV3d->imgProcess(src, dst, op, 0);
    gralloc->bufferWritten(h, v3d);
    delete op;
    delete dst;
    delete src;
    return ok;
}

void VideoDecoderComponent::toRows(const VideoFrame &f, Rows *r)
{
    /* the converter wants all planes and rows to start at a multiple of 32 */
    const uint32_t width = ALIGN_UP(f.cropLeft + f.cropWidth, 2u);
    r->height = ALIGN_UP(f.cropTop + f.cropHeight, 2u);
    r->rows = ALIGN_UP(r->height, 4u);
    r->stride = ALIGN_UP(width, 32u);
    r->ok = false;
    r->serial = ++mSerial;
    const uint32_t size = ALIGN_UP(r->stride * r->rows * 3 / 2, 4096u);
    if (!r->done)
        r->done = mm_open(0 /* only to wait for others */, mmCallback, NULL);
    if (!r->done)
        return;
    if (r->mem && r->mem->size < size) {
        mm_sync(r->done);
        ion_free_buffer(r->mem);
        r->mem = NULL;
    }
    if (!r->mem) {
        /* uncached: that is faster than to throw out the cache for each picture */
        r->mem = ion_alloc_buffer(size, 0, 0, ION_FLAG_HEAP_SELECT | ION_FLAG_USER_MAP |
                                  ION_FLAG_HWWR | ION_FLAG_WRITECOMBINE);
        if (!r->mem)
            return;
        /* but the kernel cleared it through the cache */
        ion_clean_cache(r->mem->handle, 0, r->mem->size);
        ion_invalidate_cache(r->mem->handle, 0, r->mem->size);
    }

    HwImgBuf *src = describe(f, width, r->height);
    HwImgBuf *dst = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *mem = new WrapMemHandle(r->mem->phys, r->mem->virt, r->mem->size);
    dst->setMemHandle(mem);
    mem->release();
    dst->setGeometry(r->stride, r->rows);
    dst->setFormat(FMT_YUV420P, LAYOUT_LINEAR, 3);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, width, r->height);
    mm_write(mDecoder->context(), NULL, mIsp->getInterlock(), 0, 0, 0, NULL);
    r->ok = !mIsp->imgProcess(src, dst, op, 0);
    delete op;
    delete dst;
    delete src;
    mm_write(r->done, mIsp->getInterlock(), NULL, 0, 0, 0, NULL);
}

bool VideoDecoderComponent::toMemory(const VideoFrame &f, uint8_t *out)
{
    const Rows &r = mRows[mFirst];
    if (!r.ok)
        return false;
    const uint32_t width = ALIGN_UP(f.cropLeft + f.cropWidth, 2u);
    const uint8_t *in = r.mem->virt;
    const uint32_t outStride = outputBufferWidth(), outHeight = outputBufferHeight();
    for (int plane = 0; plane < 3; ++plane) {
        const uint32_t d = plane ? 2 : 1;
        if (r.stride == outStride) {
            memcpy(out, in, r.stride / d * (r.height / d));
        } else {
            for (uint32_t y = 0; y < r.height / d; ++y)
                memcpy(out + y * (outStride / d), in + y * (r.stride / d), width / d);
        }
        in += r.stride / d * (r.rows / d);
        out += outStride / d * (outHeight / d);
    }
    return true;
}

/* ---- commands ---- */

void VideoDecoderComponent::onPortFlushCompleted(OMX_U32 portIndex)
{
    if (portIndex != kInputPortIndex)
        return;
    mDecoder->flush();
    restart();
}

void VideoDecoderComponent::onReset()
{
    SoftVideoDecoderOMXComponent::onReset();
    mDecoder->flush();
    restart();
}

/* ---- the codecs ---- */

const char *const H264DecoderComponent::kName = "OMX.hawaii.video.h264.decoder";
const char *const H264DecoderComponent::kRole = "video_decoder.avc";

static const CodecProfileLevel kH264Profiles[] = {
    { OMX_VIDEO_AVCProfileBaseline, OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileMain,     OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileHigh,     OMX_VIDEO_AVCLevel41 },
};

static const VideoDecoderComponent::Codec kH264 = {
    H264DecoderComponent::kRole, "video/avc", OMX_VIDEO_CodingAVC, kH264Profiles,
    sizeof(kH264Profiles) / sizeof(kH264Profiles[0]), "/vendor/firmware/h264dec_vce.bin",
};

H264DecoderComponent::H264DecoderComponent(const char *name, const OMX_CALLBACKTYPE *callbacks,
                                           OMX_PTR appData, OMX_COMPONENTTYPE **component) :
    VideoDecoderComponent(name, kH264, new H264Decoder, callbacks, appData, component)
{
}

const char *const Mpeg4DecoderComponent::kName = "OMX.hawaii.video.mpeg4.decoder";
const char *const Mpeg4DecoderComponent::kRole = "video_decoder.mpeg4";

static const CodecProfileLevel kMpeg4Profiles[] = {
    { OMX_VIDEO_MPEG4ProfileSimple,         OMX_VIDEO_MPEG4Level5 },
    { OMX_VIDEO_MPEG4ProfileAdvancedSimple, OMX_VIDEO_MPEG4Level5 },
};

static const VideoDecoderComponent::Codec kMpeg4 = {
    Mpeg4DecoderComponent::kRole, "video/mp4v-es", OMX_VIDEO_CodingMPEG4, kMpeg4Profiles,
    sizeof(kMpeg4Profiles) / sizeof(kMpeg4Profiles[0]), "/vendor/firmware/mpeg4dec_vce.bin",
};

Mpeg4DecoderComponent::Mpeg4DecoderComponent(const char *name, const OMX_CALLBACKTYPE *callbacks,
                                             OMX_PTR appData, OMX_COMPONENTTYPE **component) :
    VideoDecoderComponent(name, kMpeg4, new Mpeg4Decoder, callbacks, appData, component)
{
}

}  // namespace android

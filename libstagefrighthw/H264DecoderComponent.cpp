/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "H264DecoderComponent"

#include <string.h>

#include <cutils/log.h>
#include <media/hardware/HardwareAPI.h>

#include "../gralloc/WrapMemHandle.h"
#include "../gralloc/gralloc_priv.h"
#include "../libuip/formats.h"
#include "H264DecoderComponent.h"

namespace android {

static const char kFirmware[] = "/system/vendor/firmware/h264dec_vce.bin";

const char *const H264DecoderComponent::kName = "OMX.hawaii.video.h264.decoder";
const char *const H264DecoderComponent::kRole = "video_decoder.avc";

enum {
    kEnableNativeBuffers = 0x7f000001,
    kNativeBufferUsage,
    kUseNativeBuffer2,
    kRowsReady,
};

enum { kInputBuffers = 4, kInputSize = 768 * 1024, kOutputBuffers = 4 };

static const CodecProfileLevel kProfiles[] = {
    { OMX_VIDEO_AVCProfileBaseline, OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileMain,     OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileHigh,     OMX_VIDEO_AVCLevel41 },
};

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

H264DecoderComponent::H264DecoderComponent(const char *name, const OMX_CALLBACKTYPE *callbacks,
                                           OMX_PTR appData, OMX_COMPONENTTYPE **component) :
    SoftVideoDecoderOMXComponent(name, kRole, OMX_VIDEO_CodingAVC, kProfiles,
                                 sizeof(kProfiles) / sizeof(kProfiles[0]), 320, 240, callbacks,
                                 appData, component),
    mV3d(getV3DComposer()), mIsp(getISPComposer()), mReady(false), mNative(false), mRows(),
    mFirst(0), mSerial(0), mRowsReady(0), mWaitWork(NULL), mWaitSerial(0), mStop(false),
    mSelf(*component)
{
    restart();
    initPorts(kInputBuffers, kInputSize, kOutputBuffers, "video/avc", 2u);
    mWaiter = std::thread([this] { waitLoop(); });
    mReady = mV3d && mIsp && grallocModule() && mDecoder.init(kFirmware);
}

H264DecoderComponent::~H264DecoderComponent()
{
    /* the converters may still be reading, and run code of this library when they are done */
    mDecoder.wait();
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

void H264DecoderComponent::prepareForDestruction()
{
    {
        std::lock_guard<std::mutex> l(mWaitLock);
        mStop = true;
        mWaitCond.notify_one();
    }
    mWaiter.join();
    SoftVideoDecoderOMXComponent::prepareForDestruction();
}

OMX_ERRORTYPE H264DecoderComponent::initCheck() const
{
    return mReady ? OMX_ErrorNone : OMX_ErrorInsufficientResources;
}

void H264DecoderComponent::restart()
{
    mFailed = mInputEnded = mOutputEnded = false;
    mFrames.clear();
}

void H264DecoderComponent::fail(OMX_ERRORTYPE error)
{
    if (!mFailed)
        notify(OMX_EventError, error, 0, NULL);
    mFailed = true;
}

/* ---- parameters ---- */

OMX_ERRORTYPE H264DecoderComponent::getExtensionIndex(const char *name, OMX_INDEXTYPE *index)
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

OMX_ERRORTYPE H264DecoderComponent::internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params)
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

OMX_ERRORTYPE H264DecoderComponent::internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params)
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

void H264DecoderComponent::decode(const uint8_t *data, size_t size, int64_t time)
{
    size_t from = 0;
    for (size_t i = 0; i <= size;) {
        bool code = i + 3 <= size && !data[i] && !data[i + 1] && data[i + 2] == 1;
        if (!code && i < size) {
            ++i;
            continue;
        }
        if (from)
            mDecoder.nal(data + from, i - from, time);
        i = code ? i + 3 : i + 1;
        from = i;
    }
}

void H264DecoderComponent::onQueueFilled(OMX_U32)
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
            decode(header->pBuffer + header->nOffset, header->nFilledLen, header->nTimeStamp);
            /* a buffer has a whole picture */
            if (!(header->nFlags & OMX_BUFFERFLAG_CODECCONFIG))
                mDecoder.endPicture();
        }
        if (header->nFlags & OMX_BUFFERFLAG_EOS) {
            mDecoder.drain();
            mInputEnded = true;
        }
        in.erase(in.begin());
        info->mOwnedByUs = false;
        notifyEmptyBufferDone(header);
        if (mDecoder.unsupported())
            fail(OMX_ErrorUnsupportedSetting);
    }
}

/* gets a picture from the decoder and starts its conversion */
bool H264DecoderComponent::fetch()
{
    H264Frame f;
    if (mFrames.size() >= (mNative ? 1 : kAhead) || !mDecoder.getFrame(&f))
        return false;
    if (!mNative)
        toRows(f, &mRows[(mFirst + mFrames.size()) % kAhead]);
    mFrames.push_back(f);
    return true;
}

void H264DecoderComponent::waitLoop()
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

bool H264DecoderComponent::output()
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
        const H264Frame &f = mFrames.front();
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
bool H264DecoderComponent::prepareOutput(const H264Frame &f)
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
    handlePortSettingsChange(&wait, width, height, mode);
    return !wait;
}

HwImgBuf *H264DecoderComponent::describe(const H264Frame &f, uint32_t width, uint32_t height)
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
bool H264DecoderComponent::toScreen(const H264Frame &f, const native_handle_t *handle)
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
    mm_write(mDecoder.context(), NULL, v3d, 0, 0, 0, NULL);
    mm_write(h->mm, NULL, v3d, 0, 0, 0, NULL);
    bool ok = !mV3d->imgProcess(src, dst, op, 0);
    gralloc->bufferWritten(h, v3d);
    delete op;
    delete dst;
    delete src;
    return ok;
}

void H264DecoderComponent::toRows(const H264Frame &f, Rows *r)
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
    mm_write(mDecoder.context(), NULL, mIsp->getInterlock(), 0, 0, 0, NULL);
    r->ok = !mIsp->imgProcess(src, dst, op, 0);
    delete op;
    delete dst;
    delete src;
    mm_write(r->done, mIsp->getInterlock(), NULL, 0, 0, 0, NULL);
}

bool H264DecoderComponent::toMemory(const H264Frame &f, uint8_t *out)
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

void H264DecoderComponent::onPortFlushCompleted(OMX_U32 portIndex)
{
    if (portIndex != kInputPortIndex)
        return;
    mDecoder.flush();
    restart();
}

void H264DecoderComponent::onReset()
{
    SoftVideoDecoderOMXComponent::onReset();
    mDecoder.flush();
    restart();
}

}  // namespace android

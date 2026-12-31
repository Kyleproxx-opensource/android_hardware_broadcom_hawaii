/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "hawaii.camera"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <utility>

#include <cutils/log.h>
#include <cutils/native_handle.h>
#include <media/hardware/MetadataBufferType.h>

#include "Camera.h"

static const int IMAGE_TIMEOUT_MS = 3000;
static const int MAX_TIMEOUTS = 7;
static const nsecs_t SENSOR_CHECK_INTERVAL = 2000000000LL;
static const int MAX_SENSOR_ERRORS = 5;
static const unsigned PREVIEW_SLOTS = 4;

/* Samsung's own command: arg1 is 1 for a vertical, 2 for a horizontal flip */
static const int CMD_FLIP = 1510;

struct VideoMetadata {
    uint32_t type;
    buffer_handle_t handle;
};

static bool sameBuffer(buffer_handle_t a, buffer_handle_t b) {
    if (!a || !b || a->numInts != private_handle_t::kNumInts || b->numInts != a->numInts)
        return false;
    return static_cast<const private_handle_t *>(a)->img_phys
            == static_cast<const private_handle_t *>(b)->img_phys;
}

Camera::Camera()
    : mSettings(mSensor), mPreviewing(false), mRecording(false), mMessages(0), mNotifyCb(NULL),
      mDataCb(NULL), mTimestampCb(NULL), mGetMemory(NULL), mUser(NULL),
      mStopFd(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), mMode(MODE_PREVIEW), mSensorSize{ 0, 0 },
      mFrameSize{ 0, 0 }, mStreaming(false), mLastSensorCheck(0), mSensorErrors(0),
      mZoomPercent(100), mFlip(0), mPlanar(false), mPictureRequested(false), mWindow(NULL),
      mWindowSize{ 0, 0 }, mRecordHeap(NULL), mCallbackExit(false), mPreviewHeap(NULL),
      mPreviewSlot(0), mFocusState(FOCUS_IDLE), mFocusExit(false), mFocusCancel(false) {
}

bool Camera::open(int id, int orientation) {
    if (mStopFd < 0 || !mSensor.open(id))
        return false;
    mSettings.init(orientation);
    updateCaptureSettings();
    mCallbackThread = std::thread(&Camera::callbackLoop, this);
    mFocusThread = std::thread(&Camera::focusLoop, this);
    return true;
}

Camera::~Camera() {
    release();
    if (mFocusThread.joinable()) {
        {
            std::lock_guard<std::mutex> l(mFocusLock);
            mFocusExit = mFocusCancel = true;
        }
        mFocusCond.notify_all();
        mFocusThread.join();
    }
    if (mCallbackThread.joinable()) {
        {
            std::lock_guard<std::mutex> l(mCallbackLock);
            mCallbackExit = true;
        }
        mCallbackCond.notify_all();
        mCallbackThread.join();
    }
    if (mPreviewHeap)
        mPreviewHeap->release(mPreviewHeap);
    if (mRecordHeap)
        mRecordHeap->release(mRecordHeap);
    if (mStopFd >= 0)
        close(mStopFd);
}

void Camera::release() {
    std::lock_guard<std::mutex> l(mLock);
    mMessages = 0;
    mRecording = false;
    stopPreviewLocked();
}

void Camera::setCallbacks(camera_notify_callback notify, camera_data_callback data,
        camera_data_timestamp_callback timestamp, camera_request_memory memory, void *user) {
    mNotifyCb = notify;
    mDataCb = data;
    mTimestampCb = timestamp;
    mGetMemory = memory;
    mUser = user;
}

void Camera::notify(int32_t type, int32_t arg1, int32_t arg2) {
    if (mNotifyCb && messageEnabled(type))
        mNotifyCb(type, arg1, arg2, mUser);
}

/* ---- stream ---- */

int Camera::startStream(CameraMode mode, Size size) {
    stopStream();

    const bool still = mode == MODE_CAPTURE;
    mMode = mode;
    mFrameSize = size;
    mSensorSize = mSensor.pickSize(size, still);
    if (!mSensor.setFormat(&mSensorSize))
        return -EINVAL;
    ALOGI("camera %d: mode %d, %ux%u from %ux%u", mSensor.id(), mode, size.w, size.h,
            mSensorSize.w, mSensorSize.h);
    if (mSensorSize.w % 32 || mSensorSize.h % 8)
        ALOGW("the ISP may not like %ux%u", mSensorSize.w, mSensorSize.h);

    const unsigned rawCount = still ? 1 : 2, frameCount = still ? 1 : 8;
    const uint32_t format = mSensor.format() == V4L2_PIX_FMT_UYVY ? UIP_UYVY : UIP_YUYV;
    while (mRaw.size() < rawCount) {
        auto raw = RawImage::create(mSensorSize.w, mSensorSize.h, format);
        if (!raw)
            break;
        mRaw.push_back(std::move(raw));
    }
    while (mFrames.size() < frameCount) {
        FramePtr frame = Frame::create(size.w, size.h, mode == MODE_CAMCORDER);
        if (!frame)
            break;
        mFrames.push_back(frame);
    }
    if (mRaw.size() < rawCount || mFrames.size() < frameCount) {
        mRaw.clear();
        mFrames.clear();
        return -ENOMEM;
    }

    bool ok = mSensor.requestBuffers(rawCount);
    for (unsigned i = 0; ok && i < rawCount; i++)
        ok = mSensor.queue(i, mRaw[i]->ion->virt, mRaw[i]->ion->phys, mRaw[i]->ion->size);
    if (ok) {
        /* not all sensors have or need these */
        if (still)
            mSensor.set(CID_CAPTURE, 1);
        mSensor.set(CID_SET_MODE, mode);
        ok = mSensor.stream(true);
    }
    mStreaming = ok;
    if (!ok) {
        mSensor.requestBuffers(0);
        mRaw.clear();
        mFrames.clear();
        return -EIO;
    }

    uint64_t dummy;
    while (read(mStopFd, &dummy, sizeof(dummy)) > 0) {}
    mLastSensorCheck = systemTime(SYSTEM_TIME_MONOTONIC);
    mSensorErrors = 0;
    mCaptureThread = std::thread(&Camera::captureLoop, this);
    return 0;
}

void Camera::stopStream() {
    abortFocus();
    if (mCaptureThread.joinable()) {
        const uint64_t one = 1;
        if (write(mStopFd, &one, sizeof(one)) < 0)
            ALOGE("cannot stop the capture thread: %s", strerror(errno));
        mCaptureThread.join();
        mSettings.streamStopped();
    }
}

/* on the capture thread, always the last thing it does with the sensor */
void Camera::endStream() {
    if (mMode == MODE_CAPTURE)
        mSensor.set(CID_CAPTURE_DONE, 1);
    mSensor.stream(false);
    mSensor.requestBuffers(0);
    waitForHardware();
    mRaw.clear();
    mFrames.clear();            /* the recorder may still hold some */
    mStreaming = false;
}

/* ---- capture thread ---- */

int Camera::waitForImage() {
    struct pollfd fds[2] = { { mSensor.fd(), POLLIN, 0 }, { mStopFd, POLLIN, 0 } };
    int n;
    do {
        n = poll(fds, 2, IMAGE_TIMEOUT_MS);
    } while (n < 0 && errno == EINTR);
    if (n < 0 || (fds[1].revents & POLLIN))
        return -1;
    return n ? 1 : 0;
}

void Camera::captureLoop() {
    pthread_setname_np(pthread_self(), "CameraCapture");
    int timeouts = 0;
    bool failed = false;
    for (;;) {
        const int ready = waitForImage();
        if (ready < 0)
            break;
        const int index = ready ? mSensor.dequeue() : -1;
        if (index >= 0 && index < (int)mRaw.size()) {
            timeouts = 0;
            processImage(index);
            if (mMode == MODE_CAPTURE)
                break;
            const ion_buffer *ion = mRaw[index]->ion;
            if (!mSensor.queue(index, ion->virt, ion->phys, ion->size)) {
                failed = true;
                break;
            }
            checkSensor();
            if (mSensorErrors > MAX_SENSOR_ERRORS) {
                failed = true;
                break;
            }
            continue;
        }
        if (++timeouts > MAX_TIMEOUTS) {
            failed = true;
            break;
        }
        ALOGW("no image from the sensor, restarting the stream");
        bool ok = mSensor.stream(false) && mSensor.requestBuffers(0)
                && mSensor.requestBuffers(mRaw.size());
        for (unsigned i = 0; ok && i < mRaw.size(); i++)
            ok = mSensor.queue(i, mRaw[i]->ion->virt, mRaw[i]->ion->phys, mRaw[i]->ion->size);
        if (!ok || !mSensor.stream(true)) {
            failed = true;
            break;
        }
    }
    endStream();
    if (failed) {
        ALOGE("camera %d stopped working", mSensor.id());
        notify(CAMERA_MSG_ERROR, CAMERA_ERROR_UNKNOWN, 0);
    }
}

Camera::FramePtr Camera::freeFrame() {
    /* nobody else can take a new reference while we look */
    for (const FramePtr &f : mFrames)
        if (f.use_count() == 1)
            return f;
    return NULL;
}

void Camera::processImage(int index) {
    FramePtr frame = freeFrame();
    if (!frame) {
        ALOGV("frame dropped, all are in use");
        return;
    }
    uint32_t zoom, flip;
    bool picture;
    {
        std::lock_guard<std::mutex> l(mCaptureLock);
        zoom = mZoomPercent;
        flip = mFlip;
        picture = mMode == MODE_CAPTURE || mPictureRequested;
        mPictureRequested = false;
    }
    frame->time = systemTime(SYSTEM_TIME_MONOTONIC);

    if (mMode == MODE_CAPTURE)
        mSensor.set(CID_FLASH_MODE, FLASH_MAIN_OFF);
    const bool ok = convert(*mRaw[index], mSensorSize.w, mSensorSize.h, zoom, flip, *frame);
    if (ok && mMode != MODE_CAPTURE)
        draw(*frame);
    waitForHardware();
    if (!ok) {
        if (picture)
            notify(CAMERA_MSG_ERROR, CAMERA_ERROR_UNKNOWN, 0);
        return;
    }

    if (picture)
        queuePicture(frame);
    if (mMode == MODE_CAPTURE)
        return;
    record(frame);
    if (messageEnabled(CAMERA_MSG_PREVIEW_FRAME)) {
        {
            std::lock_guard<std::mutex> l(mCallbackLock);
            mPreviewJob = frame;
        }
        mCallbackCond.notify_all();
    }
}

void Camera::queuePicture(const FramePtr &frame) {
    Picture picture;
    picture.frame = frame;
    {
        std::lock_guard<std::mutex> l(mCaptureLock);
        picture.info = mJpegInfo;
        picture.planar = mPlanar;
    }
    struct exif_sensor_info exif;
    memset(&exif, 0, sizeof(exif));
    if (mSensor.set(CID_EXIF_SENSOR_INFO, reinterpret_cast<int32_t>(&exif)) == 0)
        picture.info.sensor = exif;
    {
        std::lock_guard<std::mutex> l(mCallbackLock);
        mPictureJobs.push_back(picture);
    }
    mCallbackCond.notify_all();
}

/* Recovers the sensor after an electrostatic discharge. */
void Camera::checkSensor() {
    const nsecs_t now = systemTime(SYSTEM_TIME_MONOTONIC);
    if (now - mLastSensorCheck < SENSOR_CHECK_INTERVAL)
        return;
    mLastSensorCheck = now;
    int32_t shocked = 0;
    if (mSensor.get(CID_GET_ESD_STATUS, &shocked) == 0 && shocked) {
        ALOGW("sensor lost its state, restarting it");
        mSensor.set(CID_ESD_RESTART, mSensor.id());
        mSensorErrors++;
    } else {
        mSensorErrors = 0;
    }
}

/* ---- preview ---- */

int Camera::setWindow(preview_stream_ops *window) {
    std::lock_guard<std::mutex> l(mWindowLock);
    mWindow = window;
    mWindowSize = { 0, 0 };
    if (window && window->set_usage(window,
            GRALLOC_USAGE_HW_CAMERA_WRITE | GRALLOC_USAGE_HW_RENDER))
        ALOGW("cannot set the usage of the preview window");
    return 0;
}

void Camera::draw(const Frame &frame) {
    std::lock_guard<std::mutex> l(mWindowLock);
    if (!mWindow)
        return;
    if (mWindowSize.w != frame.w || mWindowSize.h != frame.h) {
        /* more pixels than the display has would only cost memory bandwidth */
        uint32_t w = frame.w, h = frame.h, xres = 0, yres = 0;
        if (grallocModule())
            grallocModule()->getDisplaySize(&xres, &yres);
        if (xres && yres) {
            const float ratio = std::min((float)std::max(w, h) / std::max(xres, yres),
                    (float)std::min(w, h) / std::min(xres, yres));
            if (ratio > 1) {
                w = (uint32_t)(w / ratio) & ~1u;
                h = (uint32_t)(h / ratio) & ~1u;
            }
        }
        if (mWindow->set_buffers_geometry(mWindow, w, h, HAL_PIXEL_FORMAT_RGBA_8888)) {
            ALOGE("cannot set the preview window to %ux%u", w, h);
            return;
        }
        mWindowSize = { frame.w, frame.h };
    }

    buffer_handle_t *buffer = NULL;
    int stride;
    if (mWindow->dequeue_buffer(mWindow, &buffer, &stride) || !buffer) {
        ALOGE("no buffer from the preview window");
        return;
    }
    if (mWindow->lock_buffer(mWindow, buffer) || !drawFrame(frame, *buffer)) {
        mWindow->cancel_buffer(mWindow, buffer);
        return;
    }
    mWindow->set_timestamp(mWindow, frame.time);
    mWindow->enqueue_buffer(mWindow, buffer);
}

int Camera::startPreviewLocked(bool forRecording) {
    const Size size = mSettings.previewSize();
    updateCaptureSettings();
    const int err = startStream(forRecording ? MODE_CAMCORDER : MODE_PREVIEW, size);
    mPreviewing = !err;
    if (!err)
        mSettings.apply();
    return err;
}

int Camera::startPreview() {
    std::lock_guard<std::mutex> l(mLock);
    if (mRecording)
        return 0;
    return startPreviewLocked(mSettings.recordingHint());
}

void Camera::stopPreviewLocked() {
    stopStream();
    mPreviewing = false;
    std::lock_guard<std::mutex> l(mCallbackLock);
    mPreviewJob = NULL;
}

void Camera::stopPreview() {
    std::lock_guard<std::mutex> l(mLock);
    stopPreviewLocked();
}

/* ---- recording ---- */

int Camera::startRecording() {
    std::lock_guard<std::mutex> l(mLock);
    if (mRecording)
        return 0;
    const Size size = mSettings.previewSize();
    if (!mPreviewing || mMode != MODE_CAMCORDER || size.w != mFrameSize.w
            || size.h != mFrameSize.h) {
        const int err = startPreviewLocked(true);
        if (err)
            return err;
    }
    std::lock_guard<std::mutex> r(mRecordLock);
    mRecordSlots.resize(8);
    if (!mRecordHeap && mGetMemory)
        mRecordHeap = mGetMemory(-1, sizeof(VideoMetadata), mRecordSlots.size(), mUser);
    if (!mRecordHeap || !mRecordHeap->data) {
        ALOGE("no memory for recording");
        return -ENOMEM;
    }
    mRecording = true;
    return 0;
}

/* The recorder gives back what it still has afterwards. */
void Camera::stopRecording() {
    std::lock_guard<std::mutex> l(mLock);
    mRecording = false;
}

void Camera::record(const FramePtr &frame) {
    if (!mRecording || !frame->handle || !mTimestampCb || !messageEnabled(CAMERA_MSG_VIDEO_FRAME))
        return;
    unsigned slot = 0;
    {
        std::lock_guard<std::mutex> l(mRecordLock);
        while (slot < mRecordSlots.size() && mRecordSlots[slot])
            slot++;
        if (slot == mRecordSlots.size())
            return;
        mRecordSlots[slot] = frame;
        VideoMetadata *m = static_cast<VideoMetadata *>(mRecordHeap->data) + slot;
        m->type = android::kMetadataBufferTypeNativeHandleSource;
        m->handle = frame->handle;
    }
    mTimestampCb(frame->time, CAMERA_MSG_VIDEO_FRAME, mRecordHeap, slot, mUser);
}

/*
 * The frame comes back as a copy of its handle, which is ours to close. It may be in the slot of
 * another frame that the recorder still has: that one moves to the slot this frame had.
 */
void Camera::releaseRecordingFrame(const void *opaque) {
    std::lock_guard<std::mutex> l(mRecordLock);
    if (!mRecordHeap)
        return;
    const size_t offset = static_cast<const uint8_t *>(opaque)
            - static_cast<const uint8_t *>(mRecordHeap->data);
    const size_t slot = offset / sizeof(VideoMetadata);
    if (slot >= mRecordSlots.size()) {
        ALOGE("unknown recording frame %p", opaque);
        return;
    }
    VideoMetadata *m = static_cast<VideoMetadata *>(mRecordHeap->data) + slot;
    if (m->type == android::kMetadataBufferTypeNativeHandleSource && m->handle) {
        native_handle_t *copy = const_cast<native_handle_t *>(m->handle);
        m->handle = NULL;
        for (FramePtr &f : mRecordSlots) {
            if (f && sameBuffer(f->handle, copy)) {
                std::swap(f, mRecordSlots[slot]);
                break;
            }
        }
        native_handle_close(copy);
        native_handle_delete(copy);
    }
    mRecordSlots[slot] = NULL;
}

/* ---- pictures and preview images for the application ---- */

int Camera::takePicture() {
    std::lock_guard<std::mutex> l(mLock);
    updateCaptureSettings();
    if (mRecording) {
        std::lock_guard<std::mutex> c(mCaptureLock);
        mPictureRequested = true;
        return 0;
    }
    stopPreviewLocked();
    return startStream(MODE_CAPTURE, mSettings.pictureSize());
}

int Camera::cancelPicture() {
    std::lock_guard<std::mutex> l(mLock);
    if (!mPreviewing)
        stopStream();
    std::lock_guard<std::mutex> c(mCallbackLock);
    mPictureJobs.clear();
    return 0;
}

void Camera::callbackLoop() {
    pthread_setname_np(pthread_self(), "CameraCallback");
    std::unique_lock<std::mutex> l(mCallbackLock);
    for (;;) {
        mCallbackCond.wait(l, [this] {
            return mCallbackExit || mPreviewJob || !mPictureJobs.empty();
        });
        if (mCallbackExit)
            return;
        if (!mPictureJobs.empty()) {
            const Picture picture = mPictureJobs.front();
            mPictureJobs.pop_front();
            l.unlock();
            sendPicture(picture);
            l.lock();
        } else {
            FramePtr frame;
            frame.swap(mPreviewJob);
            l.unlock();
            sendPreview(frame);
            frame = NULL;
            l.lock();
        }
    }
}

/* Android's NV21, or YV12 if "planar" */
camera_memory_t *Camera::convertForApp(const Frame &f, bool planar, unsigned slots, unsigned slot,
        camera_memory_t *heap) {
    const uint32_t cw = f.w / 2, ch = f.h / 2;
    const uint32_t stride = planar ? (f.w + 15) & ~15u : f.w;
    const uint32_t cstride = planar ? (stride / 2 + 15) & ~15u : f.w;
    const size_t size = stride * f.h + cstride * ch * (planar ? 2 : 1);

    if (heap && heap->size != size * slots) {
        heap->release(heap);
        heap = NULL;
    }
    if (!heap)
        heap = mGetMemory ? mGetMemory(-1, size, slots, mUser) : NULL;
    if (!heap || !heap->data) {
        ALOGE("no memory for a %ux%u image", f.w, f.h);
        if (heap)
            heap->release(heap);
        return NULL;
    }

    uint8_t *out = static_cast<uint8_t *>(heap->data) + slot * size;
    for (uint32_t i = 0; i < f.h; i++)
        memcpy(out + i * stride, f.y + i * f.stride, f.w);
    out += stride * f.h;
    if (planar) {
        for (const uint8_t *plane : { f.v, f.u }) {
            for (uint32_t i = 0; i < ch; i++)
                memcpy(out + i * cstride, plane + i * f.cstride, cw);
            out += cstride * ch;
        }
    } else {
        for (uint32_t i = 0; i < ch; i++) {
            const uint8_t *u = f.u + i * f.cstride, *v = f.v + i * f.cstride;
            uint8_t *vu = out + i * cstride;
            for (uint32_t x = 0; x < cw; x++) {
                vu[2 * x] = v[x];
                vu[2 * x + 1] = u[x];
            }
        }
    }
    return heap;
}

void Camera::sendPreview(const FramePtr &frame) {
    if (!mDataCb || !messageEnabled(CAMERA_MSG_PREVIEW_FRAME))
        return;
    bool planar;
    {
        std::lock_guard<std::mutex> l(mCaptureLock);
        planar = mPlanar;
    }
    frame->syncForCpu();
    mPreviewSlot = (mPreviewSlot + 1) % PREVIEW_SLOTS;
    mPreviewHeap = convertForApp(*frame, planar, PREVIEW_SLOTS, mPreviewSlot, mPreviewHeap);
    if (mPreviewHeap)
        mDataCb(CAMERA_MSG_PREVIEW_FRAME, mPreviewHeap, mPreviewSlot, NULL, mUser);
}

void Camera::sendPicture(const Picture &picture) {
    const Frame &frame = *picture.frame;
    notify(CAMERA_MSG_SHUTTER, 0, 0);
    notify(CAMERA_MSG_RAW_IMAGE_NOTIFY, 0, 0);
    frame.syncForCpu();
    if (mDataCb && messageEnabled(CAMERA_MSG_POSTVIEW_FRAME)) {
        if (camera_memory_t *heap = convertForApp(frame, picture.planar, 1, 0, NULL)) {
            mDataCb(CAMERA_MSG_POSTVIEW_FRAME, heap, 0, NULL, mUser);
            heap->release(heap);
        }
    }
    if (!mDataCb || !messageEnabled(CAMERA_MSG_COMPRESSED_IMAGE))
        return;
    const std::vector<uint8_t> jpeg = encodeJpeg(frame, picture.info);
    camera_memory_t *heap = jpeg.empty() || !mGetMemory ? NULL
            : mGetMemory(-1, jpeg.size(), 1, mUser);
    if (!heap || !heap->data) {
        ALOGE("no picture");
        if (heap)
            heap->release(heap);
        notify(CAMERA_MSG_ERROR, CAMERA_ERROR_UNKNOWN, 0);
        return;
    }
    memcpy(heap->data, jpeg.data(), jpeg.size());
    mDataCb(CAMERA_MSG_COMPRESSED_IMAGE, heap, 0, NULL, mUser);
    heap->release(heap);
}

/* ---- focus ---- */

int Camera::autoFocus() {
    std::lock_guard<std::mutex> l(mLock);
    std::lock_guard<std::mutex> f(mFocusLock);
    if (mFocusState != FOCUS_IDLE)
        return 0;
    /* weight 0: nothing to do, report success */
    mFocusArea = mSettings.focusArea(mSensorSize);
    if (!mPreviewing || !mSettings.canFocus())
        mFocusArea.weight = 0;
    mFocusCancel = false;
    mFocusState = FOCUS_REQUESTED;
    mFocusCond.notify_all();
    return 0;
}

void Camera::abortFocus() {
    std::unique_lock<std::mutex> l(mFocusLock);
    mFocusCancel = true;
    if (mFocusState == FOCUS_REQUESTED)
        mFocusState = FOCUS_IDLE;
    mFocusCond.notify_all();
    mFocusCond.wait(l, [this] { return mFocusState == FOCUS_IDLE; });
}

int Camera::cancelAutoFocus() {
    std::lock_guard<std::mutex> l(mLock);
    abortFocus();
    if (!mPreviewing || !mSettings.canFocus())
        return 0;
    /* moves the lens back; the driver wants it in steps */
    mSensor.set(CID_SET_AUTO_FOCUS, AF_1ST_CANCEL);
    usleep(100000);
    mSensor.set(CID_SET_AUTO_FOCUS, AF_2ND_CANCEL);
    usleep(100000);
    mSensor.set(CID_SET_AUTO_FOCUS, AF_OFF);
    usleep(150000);
    return 0;
}

bool Camera::focusSleep(int ms) {
    std::unique_lock<std::mutex> l(mFocusLock);
    return !mFocusCond.wait_for(l, std::chrono::milliseconds(ms),
            [this] { return mFocusCancel; });
}

int Camera::focus() {
    if (!mFocusArea.weight)
        return 1;
    mSensor.set(CID_TOUCH_AF_AREA, reinterpret_cast<int32_t>(&mFocusArea));
    if (mMode != MODE_CAMCORDER) {
        /* lights the flash if necessary, then the exposure has to settle */
        mSensor.set(CID_SET_AF_PREFLASH, 2);
        if (!focusSleep(200))
            return -1;
        for (int i = 0; i < 21; i++) {
            int32_t stable = 0;
            if (mSensor.get(CID_AE_STABLE_RESULT, &stable) < 0 || stable)
                break;
            if (!focusSleep(10))
                return -1;
        }
    }
    if (mSensor.set(CID_SET_AUTO_FOCUS, AF_ON) < 0)
        return 0;
    int32_t scene = 0;
    mSensor.get(CID_SCENEMODE, &scene);
    if (!focusSleep(scene == SCENE_NIGHT ? 550 : 300))
        return -1;
    for (int i = 0; i < 300; i++) {
        int32_t status = AF_STATUS_FAILED;
        if (mSensor.get(CID_AUTO_FOCUS_RESULT, &status) < 0 || status == AF_STATUS_FAILED)
            return 0;
        if (status != AF_STATUS_SEARCHING)
            return 1;
        if (!focusSleep(50))
            return -1;
    }
    return 0;
}

void Camera::focusLoop() {
    pthread_setname_np(pthread_self(), "CameraFocus");
    std::unique_lock<std::mutex> l(mFocusLock);
    for (;;) {
        mFocusCond.wait(l, [this] { return mFocusExit || mFocusState == FOCUS_REQUESTED; });
        if (mFocusExit)
            return;
        mFocusState = FOCUS_RUNNING;
        l.unlock();
        const int result = focus();
        l.lock();
        mFocusState = FOCUS_IDLE;
        mFocusCond.notify_all();
        l.unlock();
        if (result >= 0)
            notify(CAMERA_MSG_FOCUS, result, 0);
        l.lock();
    }
}

/* ---- parameters ---- */

void Camera::updateCaptureSettings() {
    std::lock_guard<std::mutex> l(mCaptureLock);
    mZoomPercent = mSettings.zoomPercent();
    mPlanar = mSettings.previewIsPlanar();
    mJpegInfo = mSettings.jpegInfo();
}

int Camera::setParameters(const char *flat) {
    std::lock_guard<std::mutex> l(mLock);
    if (!mSettings.update(flat))
        return -EINVAL;
    updateCaptureSettings();
    if (mPreviewing)
        mSettings.apply();
    return 0;
}

char *Camera::getParameters() {
    std::lock_guard<std::mutex> l(mLock);
    return strdup(mSettings.flatten().string());
}

int Camera::sendCommand(int32_t command, int32_t arg1, int32_t) {
    switch (command) {
    case CAMERA_CMD_START_FACE_DETECTION:
    case CAMERA_CMD_STOP_FACE_DETECTION:
        return -EINVAL;
    case CMD_FLIP: {
        std::lock_guard<std::mutex> l(mCaptureLock);
        mFlip = arg1 == 1 ? HAL_TRANSFORM_FLIP_V : arg1 == 2 ? HAL_TRANSFORM_FLIP_H : 0;
        break;
    }
    }
    return 0;
}

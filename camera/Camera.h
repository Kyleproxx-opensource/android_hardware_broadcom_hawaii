/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_CAMERA_H
#define HAWAII_CAMERA_H

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <hardware/camera.h>

#include "Frame.h"
#include "Sensor.h"
#include "Settings.h"

/*
 * One open camera. Threads:
 *  - capture: lives as long as the sensor streams. Takes sensor images, converts them to frames,
 *    draws them into the preview window and passes them to the recorder and to
 *  - callback: preview images and pictures for the application, so that slow
 *    applications and JPEG compression don't hold up the capture thread
 *  - focus: runs autofocus, which has to be polled
 */
class Camera {
public:
    Camera();
    ~Camera();
    bool open(int id, int orientation);

    /* camera_device_ops */
    int setWindow(preview_stream_ops *window);
    void setCallbacks(camera_notify_callback notify, camera_data_callback data,
            camera_data_timestamp_callback timestamp, camera_request_memory memory, void *user);
    void enableMessages(int32_t types) { mMessages |= types; }
    void disableMessages(int32_t types) { mMessages &= ~types; }
    bool messageEnabled(int32_t types) const { return mMessages & types; }
    int startPreview();
    void stopPreview();
    bool previewEnabled() const { return mPreviewing; }
    int startRecording();
    void stopRecording();
    bool recordingEnabled() const { return mRecording; }
    void releaseRecordingFrame(const void *opaque);
    int autoFocus();
    int cancelAutoFocus();
    int takePicture();
    int cancelPicture();
    int setParameters(const char *flat);
    char *getParameters();
    int sendCommand(int32_t command, int32_t arg1, int32_t arg2);
    void release();

private:
    typedef std::shared_ptr<Frame> FramePtr;

    struct Picture {
        FramePtr frame;
        JpegInfo info;
        bool planar;                    /* format of the postview image */
    };

    /* streaming, all with mLock held */
    int startStream(CameraMode mode, Size size);
    void stopStream();
    int startPreviewLocked(bool forRecording);
    void stopPreviewLocked();

    /* capture thread */
    void captureLoop();
    int waitForImage();                 /* 1: image, 0: timeout, -1: stop */
    void processImage(int index);
    FramePtr freeFrame();
    void draw(const Frame &frame);
    void record(const FramePtr &frame);
    void checkSensor();
    void updateCaptureSettings();
    void queuePicture(const FramePtr &frame);
    void endStream();

    void callbackLoop();
    void sendPreview(const FramePtr &frame);
    void sendPicture(const Picture &picture);
    camera_memory_t *convertForApp(const Frame &frame, bool planar, unsigned slots,
            unsigned slot, camera_memory_t *reuse);

    void focusLoop();
    int focus();                        /* 1: focused, 0: not, -1: cancelled */
    bool focusSleep(int ms);            /* false if cancelled */
    void abortFocus();

    void notify(int32_t type, int32_t arg1, int32_t arg2);

    Sensor mSensor;

    std::mutex mLock;                   /* the API calls and mSettings */
    Settings mSettings;
    std::atomic<bool> mPreviewing, mRecording;
    std::atomic<int32_t> mMessages;

    camera_notify_callback mNotifyCb;
    camera_data_callback mDataCb;
    camera_data_timestamp_callback mTimestampCb;
    camera_request_memory mGetMemory;
    void *mUser;

    /* the stream; only changes while there is no capture thread */
    std::thread mCaptureThread;
    int mStopFd;
    CameraMode mMode;
    Size mSensorSize, mFrameSize;
    std::vector<std::unique_ptr<RawImage>> mRaw;
    std::vector<FramePtr> mFrames;
    bool mStreaming;
    nsecs_t mLastSensorCheck;
    int mSensorErrors;

    /* read by the capture thread */
    std::mutex mCaptureLock;
    uint32_t mZoomPercent, mFlip;
    JpegInfo mJpegInfo;
    bool mPlanar;
    bool mPictureRequested;             /* take one from the running stream */

    std::mutex mWindowLock;
    preview_stream_ops *mWindow;
    Size mWindowSize;                   /* buffer size set, 0: none */

    /* frames the recorder has; the slot number is the index into mRecordHeap */
    std::mutex mRecordLock;
    std::vector<FramePtr> mRecordSlots;
    camera_memory_t *mRecordHeap;

    std::thread mCallbackThread;
    std::mutex mCallbackLock;
    std::condition_variable mCallbackCond;
    bool mCallbackExit;
    FramePtr mPreviewJob;               /* the newest one, older ones get dropped */
    std::deque<Picture> mPictureJobs;
    camera_memory_t *mPreviewHeap;
    unsigned mPreviewSlot;

    std::thread mFocusThread;
    std::mutex mFocusLock;
    std::condition_variable mFocusCond;
    enum { FOCUS_IDLE, FOCUS_REQUESTED, FOCUS_RUNNING } mFocusState;
    bool mFocusExit, mFocusCancel;
    struct touch_area mFocusArea;
};

#endif

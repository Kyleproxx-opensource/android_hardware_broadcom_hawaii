/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Camera HAL (version 1) for Broadcom hawaii: V4L2 sensor drivers, with the
 * image processing done by the ISP and V3D through libuip.
 */
#define LOG_TAG "hawaii.camera"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <cutils/log.h>
#include <hardware/camera.h>

#include "Camera.h"

static const int NUM_CAMERAS = 2;

struct Device {
    camera_device_t base;
    Camera *camera;
    int id;
};

static struct {
    bool ok;
    int orientation;
    bool back;
} gInfo[NUM_CAMERAS];
static pthread_once_t gProbed = PTHREAD_ONCE_INIT;
static pthread_mutex_t gOpenLock = PTHREAD_MUTEX_INITIALIZER;
static bool gOpen[NUM_CAMERAS];

static void probe() {
    for (int i = 0; i < NUM_CAMERAS; i++) {
        gInfo[i].ok = Sensor::probe(i, &gInfo[i].orientation, &gInfo[i].back);
        ALOGI("camera %d: %s, %s, orientation %d", i, gInfo[i].ok ? "ok" : "missing",
                gInfo[i].back ? "back" : "front", gInfo[i].orientation);
    }
}

static Camera *cam(camera_device_t *dev) {
    return reinterpret_cast<Device *>(dev)->camera;
}

static camera_device_ops_t gOps = {
    .set_preview_window = [](camera_device_t *d, preview_stream_ops *w) {
        return cam(d)->setWindow(w); },
    .set_callbacks = [](camera_device_t *d, camera_notify_callback n, camera_data_callback dc,
            camera_data_timestamp_callback t, camera_request_memory m, void *user) {
        cam(d)->setCallbacks(n, dc, t, m, user); },
    .enable_msg_type = [](camera_device_t *d, int32_t m) { cam(d)->enableMessages(m); },
    .disable_msg_type = [](camera_device_t *d, int32_t m) { cam(d)->disableMessages(m); },
    .msg_type_enabled = [](camera_device_t *d, int32_t m) -> int {
        return cam(d)->messageEnabled(m); },
    .start_preview = [](camera_device_t *d) { return cam(d)->startPreview(); },
    .stop_preview = [](camera_device_t *d) { cam(d)->stopPreview(); },
    .preview_enabled = [](camera_device_t *d) -> int { return cam(d)->previewEnabled(); },
    .store_meta_data_in_buffers = [](camera_device_t *, int enable) {
        return enable ? 0 : -ENOSYS; },
    .start_recording = [](camera_device_t *d) { return cam(d)->startRecording(); },
    .stop_recording = [](camera_device_t *d) { cam(d)->stopRecording(); },
    .recording_enabled = [](camera_device_t *d) -> int { return cam(d)->recordingEnabled(); },
    .release_recording_frame = [](camera_device_t *d, const void *opaque) {
        cam(d)->releaseRecordingFrame(opaque); },
    .auto_focus = [](camera_device_t *d) { return cam(d)->autoFocus(); },
    .cancel_auto_focus = [](camera_device_t *d) { return cam(d)->cancelAutoFocus(); },
    .take_picture = [](camera_device_t *d) { return cam(d)->takePicture(); },
    .cancel_picture = [](camera_device_t *d) { return cam(d)->cancelPicture(); },
    .set_parameters = [](camera_device_t *d, const char *p) { return cam(d)->setParameters(p); },
    .get_parameters = [](camera_device_t *d) { return cam(d)->getParameters(); },
    .put_parameters = [](camera_device_t *, char *p) { free(p); },
    .send_command = [](camera_device_t *d, int32_t cmd, int32_t arg1, int32_t arg2) {
        return cam(d)->sendCommand(cmd, arg1, arg2); },
    .release = [](camera_device_t *d) { cam(d)->release(); },
    .dump = [](camera_device_t *, int) { return 0; },
};

static int closeDevice(hw_device_t *dev) {
    Device *d = reinterpret_cast<Device *>(dev);
    delete d->camera;
    pthread_mutex_lock(&gOpenLock);
    gOpen[d->id] = false;
    pthread_mutex_unlock(&gOpenLock);
    delete d;
    return 0;
}

static int openDevice(const hw_module_t *module, const char *name, hw_device_t **device) {
    *device = NULL;
    pthread_once(&gProbed, probe);
    char *end;
    const long id = name ? strtol(name, &end, 10) : -1;
    if (id < 0 || id >= NUM_CAMERAS || *end || !gInfo[id].ok)
        return -EINVAL;

    pthread_mutex_lock(&gOpenLock);
    /* both sensors share the receiver */
    const bool busy = gOpen[0] || gOpen[1];
    if (!busy)
        gOpen[id] = true;
    pthread_mutex_unlock(&gOpenLock);
    if (busy)
        return -EUSERS;

    Camera *camera = new Camera;
    if (!camera->open(id, gInfo[id].orientation)) {
        delete camera;
        pthread_mutex_lock(&gOpenLock);
        gOpen[id] = false;
        pthread_mutex_unlock(&gOpenLock);
        return -ENODEV;
    }
    Device *d = new Device();
    d->base.common.tag = HARDWARE_DEVICE_TAG;
    d->base.common.version = HARDWARE_DEVICE_API_VERSION(1, 0);
    d->base.common.module = const_cast<hw_module_t *>(module);
    d->base.common.close = closeDevice;
    d->base.ops = &gOps;
    d->base.priv = d;
    d->camera = camera;
    d->id = id;
    *device = &d->base.common;
    return 0;
}

static int getNumberOfCameras() {
    pthread_once(&gProbed, probe);
    return NUM_CAMERAS;
}

static int getCameraInfo(int id, struct camera_info *info) {
    pthread_once(&gProbed, probe);
    if (id < 0 || id >= NUM_CAMERAS || !gInfo[id].ok)
        return -EINVAL;
    info->facing = gInfo[id].back ? CAMERA_FACING_BACK : CAMERA_FACING_FRONT;
    info->orientation = gInfo[id].orientation;
    return 0;
}

static hw_module_methods_t gMethods = { .open = openDevice };

camera_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = CAMERA_MODULE_API_VERSION_1_0,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "Hawaii camera HAL",
        .author = "The LineageOS Project",
        .methods = &gMethods,
        .dso = NULL,
        .reserved = { 0 },
    },
    .get_number_of_cameras = getNumberOfCameras,
    .get_camera_info = getCameraInfo,
};

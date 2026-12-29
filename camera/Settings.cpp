/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "hawaii.camera"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include <algorithm>

#include <cutils/log.h>
#include <cutils/properties.h>

#include "Settings.h"

using android::CameraParameters;
using android::String8;
typedef CameraParameters CP;

/* not in the public API, but camera apps know them */
static const char KEY_ISO[] = "iso", KEY_ISO_VALUES[] = "iso-values";
static const char KEY_METERING[] = "metering", KEY_METERING_VALUES[] = "metering-values";

static const int MAX_ZOOM = 30;             /* steps of 10% */
static const int MAX_EV = 4;
static const Size MAX_PREVIEW = { 1280, 960 };

struct Choice {
    const char *name;
    int value;                              /* enum in videodev2_brcm.h */
};

struct Option {
    const char *key, *valuesKey;
    uint32_t cid;
    bool sceneOverrides;                    /* only effective in scene mode "auto" */
    Choice choices[17];
};

/* The scene mode comes first: it resets what it overrides. The first supported choice is the
 * default. */
static const Option OPTIONS[] = {
    { CP::KEY_SCENE_MODE, CP::KEY_SUPPORTED_SCENE_MODES, CID_SCENE_MODE, false, {
        { CP::SCENE_MODE_AUTO, 1 }, { CP::SCENE_MODE_PORTRAIT, 2 }, { CP::SCENE_MODE_NIGHT, 3 },
        { "back-light", 4 }, { CP::SCENE_MODE_LANDSCAPE, 5 }, { CP::SCENE_MODE_SPORTS, 6 },
        { CP::SCENE_MODE_PARTY, 7 }, { CP::SCENE_MODE_BEACH, 8 }, { CP::SCENE_MODE_SNOW, 8 },
        { CP::SCENE_MODE_SUNSET, 9 }, { "dusk-dawn", 10 }, { "fall-color", 11 },
        { CP::SCENE_MODE_FIREWORKS, 12 }, { "text", 13 }, { CP::SCENE_MODE_CANDLELIGHT, 14 } } },
    { CP::KEY_WHITE_BALANCE, CP::KEY_SUPPORTED_WHITE_BALANCE, CID_WHITE_BALANCE, true, {
        { CP::WHITE_BALANCE_AUTO, 1 }, { CP::WHITE_BALANCE_CLOUDY_DAYLIGHT, 3 },
        { CP::WHITE_BALANCE_FLUORESCENT, 5 }, { CP::WHITE_BALANCE_DAYLIGHT, 7 },
        { CP::WHITE_BALANCE_INCANDESCENT, 8 }, { CP::WHITE_BALANCE_SHADE, 9 } } },
    { KEY_ISO, KEY_ISO_VALUES, CID_ISO, true, {
        { "auto", 1 }, { "50", 2 }, { "100", 3 }, { "200", 4 }, { "400", 5 }, { "800", 6 },
        { "1200", 7 }, { "1600", 8 }, { "2400", 9 }, { "3200", 10 }, { "sports", 11 },
        { "night", 12 }, { "movie", 13 } } },
    { KEY_METERING, KEY_METERING_VALUES, CID_METERING, true, {
        { "center", 2 }, { "matrix", 1 }, { "spot", 3 } } },
    { CP::KEY_EFFECT, CP::KEY_SUPPORTED_EFFECTS, CID_EFFECT, false, {
        { CP::EFFECT_NONE, 1 }, { CP::EFFECT_MONO, 2 }, { CP::EFFECT_SEPIA, 3 },
        { CP::EFFECT_AQUA, 4 }, { CP::EFFECT_NEGATIVE, 6 }, { CP::EFFECT_SOLARIZE, 8 } } },
    { CP::KEY_ANTIBANDING, CP::KEY_SUPPORTED_ANTIBANDING, CID_ANTI_BANDING, false, {
        { CP::ANTIBANDING_AUTO, 1 }, { CP::ANTIBANDING_50HZ, 2 }, { CP::ANTIBANDING_60HZ, 3 },
        { CP::ANTIBANDING_OFF, 4 } } },
    { CP::KEY_FOCUS_MODE, CP::KEY_SUPPORTED_FOCUS_MODES, CID_FOCUS_MODE, false, {
        { CP::FOCUS_MODE_AUTO, 1 }, { CP::FOCUS_MODE_MACRO, 4 },
        { CP::FOCUS_MODE_INFINITY, 6 } } },
    { CP::KEY_FLASH_MODE, CP::KEY_SUPPORTED_FLASH_MODES, CID_FLASH_MODE, false, {
        { CP::FLASH_MODE_OFF, 1 }, { CP::FLASH_MODE_AUTO, 2 }, { CP::FLASH_MODE_ON, 3 },
        { CP::FLASH_MODE_TORCH, 4 } } },
};

static const struct { int fps, value; } FRAME_RATES[] = {
    { 5, 2 }, { 7, 3 }, { 10, 4 }, { 15, 5 }, { 20, 6 }, { 25, 7 }, { 30, 8 },
};

/* offered in addition to what the sensor delivers, the composer scales */
static const Size PREVIEW_SIZES[] = {
    { 176, 144 }, { 288, 352 }, { 320, 240 }, { 352, 288 }, { 640, 360 }, { 640, 384 },
    { 720, 480 }, { 800, 480 }, { 1280, 720 },
};
static const Size PICTURE_SIZES[] = {
    { 320, 240 }, { 352, 288 }, { 480, 320 }, { 640, 384 }, { 720, 480 }, { 800, 480 },
    { 960, 720 }, { 1280, 720 }, { 1600, 960 }, { 1600, 1200 }, { 2048, 1152 },
    { 2048, 1536 }, { 2560, 1536 },
};

static bool listed(const char *list, const char *value) {
    const size_t n = strlen(value);
    for (const char *p = list; p && *p; ) {
        const char *end = strchrnul(p, ',');
        if ((size_t)(end - p) == n && !strncmp(p, value, n))
            return true;
        p = *end ? end + 1 : end;
    }
    return false;
}

static void append(std::string *list, const std::string &item) {
    if (!list->empty())
        *list += ',';
    *list += item;
}

template <size_t N>
static std::string sizeList(const std::vector<Size> &native, const Size (&extra)[N], Size max) {
    std::vector<Size> all(native);
    all.insert(all.end(), extra, extra + N);
    std::string list;
    for (const Size &s : all) {
        char text[24];
        snprintf(text, sizeof(text), "%ux%u", s.w, s.h);
        if (s.w <= max.w && s.h <= max.h && !listed(list.c_str(), text))
            append(&list, text);
    }
    return list;
}

void Settings::init(int orientation) {
    CP &p = mParams;
    mApplied.clear();

    for (const Option &o : OPTIONS) {
        struct v4l2_queryctrl q;
        if (!mSensor.query(o.cid, &q))
            continue;
        /* "maximum" is a bit mask of the supported enum values */
        std::string values;
        const char *first = NULL;
        for (const Choice *c = o.choices; c->name; c++) {
            if (q.maximum & (1 << c->value)) {
                append(&values, c->name);
                if (!first)
                    first = c->name;
            }
        }
        if (!first)
            continue;
        p.set(o.valuesKey, values.c_str());
        p.set(o.key, first);
        /* the sensor starts with the defaults, except for the mains frequency */
        if (o.cid != CID_ANTI_BANDING)
            mApplied[o.key] = first;
    }

    struct v4l2_queryctrl q;
    if (mSensor.query(CID_BRIGHTNESS, &q)) {
        p.set(CP::KEY_EXPOSURE_COMPENSATION, 0);
        p.set(CP::KEY_MIN_EXPOSURE_COMPENSATION, -MAX_EV);
        p.set(CP::KEY_MAX_EXPOSURE_COMPENSATION, MAX_EV);
        p.set(CP::KEY_EXPOSURE_COMPENSATION_STEP, "1");
        mApplied[CP::KEY_EXPOSURE_COMPENSATION] = "5";
    }

    if (mSensor.query(CID_AEAWB_LOCK, &q)) {
        if (q.maximum & (1 << AE_LOCKED | 1 << AE_AWB_LOCKED)) {
            p.set(CP::KEY_AUTO_EXPOSURE_LOCK, CP::FALSE);
            p.set(CP::KEY_AUTO_EXPOSURE_LOCK_SUPPORTED, CP::TRUE);
        }
        if (q.maximum & (1 << AWB_LOCKED | 1 << AE_AWB_LOCKED)) {
            p.set(CP::KEY_AUTO_WHITEBALANCE_LOCK, CP::FALSE);
            p.set(CP::KEY_AUTO_WHITEBALANCE_LOCK_SUPPORTED, CP::TRUE);
        }
        mApplied[CP::KEY_AUTO_EXPOSURE_LOCK] = "1";
    } else {
        p.set(CP::KEY_AUTO_EXPOSURE_LOCK_SUPPORTED, CP::FALSE);
        p.set(CP::KEY_AUTO_WHITEBALANCE_LOCK_SUPPORTED, CP::FALSE);
    }

    p.set(CP::KEY_MAX_NUM_FOCUS_AREAS, mSensor.query(CID_TOUCH_AF_AREA, &q) ? 1 : 0);
    p.set(CP::KEY_FOCUS_AREAS, "(0,0,0,0,0)");
    p.set(CP::KEY_MAX_NUM_METERING_AREAS, 0);
    p.set(CP::KEY_METERING_AREAS, "(0,0,0,0,0)");

    const std::vector<Size> native = mSensor.sizes();
    Size max = { 640, 480 };
    for (const Size &s : native)
        if (s.w * s.h > max.w * max.h)
            max = s;
    const Size maxPreview = { std::min(max.w, MAX_PREVIEW.w), std::min(max.h, MAX_PREVIEW.h) };
    p.setPreviewSize(maxPreview.w, maxPreview.h);
    p.set(CP::KEY_SUPPORTED_PREVIEW_SIZES, sizeList(native, PREVIEW_SIZES, maxPreview).c_str());
    p.setPictureSize(max.w, max.h);
    p.set(CP::KEY_SUPPORTED_PICTURE_SIZES, sizeList(native, PICTURE_SIZES, max).c_str());

    p.setPreviewFormat(CP::PIXEL_FORMAT_YUV420SP);
    p.set(CP::KEY_SUPPORTED_PREVIEW_FORMATS, "yuv420sp,yuv420p");
    p.setPictureFormat(CP::PIXEL_FORMAT_JPEG);
    p.set(CP::KEY_SUPPORTED_PICTURE_FORMATS, CP::PIXEL_FORMAT_JPEG);
    p.set(CP::KEY_VIDEO_FRAME_FORMAT, CP::PIXEL_FORMAT_YUV420P);

    p.setPreviewFrameRate(30);
    p.set(CP::KEY_SUPPORTED_PREVIEW_FRAME_RATES, "10,15,25,30");
    p.set(CP::KEY_PREVIEW_FPS_RANGE, "4000,30000");
    p.set(CP::KEY_SUPPORTED_PREVIEW_FPS_RANGE,
            "(5000,10000),(5000,15000),(16000,25000),(4000,30000),(16000,30000)");
    mApplied[CP::KEY_PREVIEW_FPS_RANGE] = std::to_string(FRAME_RATE_AUTO);

    p.set(CP::KEY_ZOOM, 0);
    p.set(CP::KEY_MAX_ZOOM, MAX_ZOOM);
    p.set(CP::KEY_ZOOM_SUPPORTED, CP::TRUE);
    std::string ratios;
    for (int i = 0; i <= MAX_ZOOM; i++)
        append(&ratios, std::to_string(100 + 10 * i));
    p.set(CP::KEY_ZOOM_RATIOS, ratios.c_str());

    p.set(CP::KEY_JPEG_QUALITY, 90);
    p.set(CP::KEY_JPEG_THUMBNAIL_QUALITY, 90);
    p.set(CP::KEY_JPEG_THUMBNAIL_WIDTH, 320);
    p.set(CP::KEY_JPEG_THUMBNAIL_HEIGHT, 240);
    p.set(CP::KEY_SUPPORTED_JPEG_THUMBNAIL_SIZES, "0x0,320x240");
    p.set(CP::KEY_ROTATION, 0);
    p.set("sensor-orientation", orientation);

    float focal = 3.54, hor = 51.2, ver = 39.4;
    struct sensor_optical_info o;
    if (ioctl(mSensor.fd(), VIDIOC_SENSOR_G_OPTICAL_INFO, &o) == 0) {
        if (o.focal_length.denominator)
            focal = (float)o.focal_length.numerator / o.focal_length.denominator;
        if (o.hor_angle.denominator)
            hor = (float)o.hor_angle.numerator / o.hor_angle.denominator;
        if (o.ver_angle.denominator)
            ver = (float)o.ver_angle.numerator / o.ver_angle.denominator;
    }
    p.set(CP::KEY_FOCAL_LENGTH, String8::format("%.2f", focal).string());
    p.set(CP::KEY_HORIZONTAL_VIEW_ANGLE, String8::format("%.1f", hor).string());
    p.set(CP::KEY_VERTICAL_VIEW_ANGLE, String8::format("%.1f", ver).string());
    p.set(CP::KEY_FOCUS_DISTANCES, "0.10,1.20,Infinity");

    p.set(CP::KEY_MAX_NUM_DETECTED_FACES_HW, 0);
    p.set(CP::KEY_MAX_NUM_DETECTED_FACES_SW, 0);
    p.set(CP::KEY_VIDEO_SNAPSHOT_SUPPORTED, CP::FALSE);
    p.set(CP::KEY_VIDEO_STABILIZATION_SUPPORTED, CP::FALSE);
}

/* -1 if not supported */
int32_t Settings::fpsControl(const CP &p) const {
    int min = 0, max = 0;
    p.getPreviewFpsRange(&min, &max);
    /* "auto" goes down to 4 fps in the dark; for a higher minimum only a fixed rate will do */
    if (min > 0 && min <= 4000 && max == 30000)
        return FRAME_RATE_AUTO;
    if (min > 0 && min <= max)
        for (const auto &r : FRAME_RATES)
            if (r.fps == max / 1000)
                return r.value;
    return -1;
}

static bool parseArea(const char *s, int area[5]) {
    return s && sscanf(s, "(%d,%d,%d,%d,%d)", &area[0], &area[1], &area[2], &area[3],
            &area[4]) == 5;
}

bool Settings::check(const CP &p) const {
    for (const Option &o : OPTIONS) {
        const char *value = p.get(o.key), *values = mParams.get(o.valuesKey);
        if (value && values && !listed(values, value)) {
            ALOGE("%s %s is not supported", o.key, value);
            return false;
        }
    }
    static const char *const SIZES[][2] = {
        { CP::KEY_PREVIEW_SIZE, CP::KEY_SUPPORTED_PREVIEW_SIZES },
        { CP::KEY_PICTURE_SIZE, CP::KEY_SUPPORTED_PICTURE_SIZES },
        { CP::KEY_PREVIEW_FORMAT, CP::KEY_SUPPORTED_PREVIEW_FORMATS },
        { CP::KEY_PICTURE_FORMAT, CP::KEY_SUPPORTED_PICTURE_FORMATS },
    };
    for (const auto &s : SIZES) {
        const char *value = p.get(s[0]);
        if (!value || !listed(mParams.get(s[1]), value)) {
            ALOGE("%s %s is not supported", s[0], value);
            return false;
        }
    }
    if (fpsControl(p) < 0) {
        ALOGE("frame rate %s is not supported", p.get(CP::KEY_PREVIEW_FPS_RANGE));
        return false;
    }
    const int ev = p.getInt(CP::KEY_EXPOSURE_COMPENSATION), zoom = p.getInt(CP::KEY_ZOOM);
    if ((p.get(CP::KEY_EXPOSURE_COMPENSATION) && abs(ev) > MAX_EV)
            || (p.get(CP::KEY_ZOOM) && (zoom < 0 || zoom > MAX_ZOOM))) {
        ALOGE("exposure compensation %d or zoom %d out of range", ev, zoom);
        return false;
    }
    if (const char *areas = p.get(CP::KEY_FOCUS_AREAS)) {
        int a[5];
        const bool ok = parseArea(areas, a) && !strstr(areas, "),(");
        const bool none = ok && !a[0] && !a[1] && !a[2] && !a[3] && !a[4];
        if (!ok || (!none && (a[0] < -1000 || a[1] < -1000 || a[2] > 1000 || a[3] > 1000
                || a[0] >= a[2] || a[1] >= a[3] || a[4] < 1 || a[4] > 1000))) {
            ALOGE("bad focus area %s", areas);
            return false;
        }
    }
    return true;
}

bool Settings::update(const char *flat) {
    CP p;
    p.unflatten(String8(flat));
    if (!check(p))
        return false;
    /* what we support isn't up to the application */
    CP fixed(mParams);
    mParams = p;
    for (const Option &o : OPTIONS)
        if (const char *values = fixed.get(o.valuesKey))
            mParams.set(o.valuesKey, values);
    for (const char *key : { CP::KEY_SUPPORTED_PREVIEW_SIZES, CP::KEY_SUPPORTED_PICTURE_SIZES,
            CP::KEY_SUPPORTED_PREVIEW_FORMATS, CP::KEY_SUPPORTED_PICTURE_FORMATS })
        mParams.set(key, fixed.get(key));
    return true;
}

/* Sends a control unless the sensor has the value already. */
bool Settings::send(const char *key, uint32_t cid, int32_t value) {
    const std::string text = std::to_string(value);
    std::string &applied = mApplied[key];
    if (applied == text)
        return false;
    if (mSensor.set(cid, value) == 0)
        applied = text;
    return true;
}

void Settings::apply() {
    const char *scene = mParams.get(CP::KEY_SCENE_MODE);
    const bool autoScene = !scene || !strcmp(scene, CP::SCENE_MODE_AUTO);

    for (const Option &o : OPTIONS) {
        const char *value = mParams.get(o.key);
        if (!value || !mParams.get(o.valuesKey) || (o.sceneOverrides && !autoScene))
            continue;
        auto applied = mApplied.find(o.key);
        if (applied != mApplied.end() && applied->second == value)
            continue;
        for (const Choice *c = o.choices; c->name; c++) {
            if (strcmp(c->name, value))
                continue;
            if (mSensor.set(o.cid, c->value) == 0)
                mApplied[o.key] = value;
            break;
        }
        if (o.cid == CID_SCENE_MODE) {
            for (const Option &other : OPTIONS)
                if (other.sceneOverrides)
                    mApplied.erase(other.key);
            mApplied.erase(CP::KEY_EXPOSURE_COMPENSATION);
        }
    }
    if (autoScene && mParams.get(CP::KEY_MAX_EXPOSURE_COMPENSATION))
        send(CP::KEY_EXPOSURE_COMPENSATION, CID_BRIGHTNESS,
                EV_DEFAULT + mParams.getInt(CP::KEY_EXPOSURE_COMPENSATION));

    send(CP::KEY_PREVIEW_FPS_RANGE, CID_FRAME_RATE, fpsControl(mParams));

    if (mApplied.count(CP::KEY_AUTO_EXPOSURE_LOCK)) {
        const char *ae = mParams.get(CP::KEY_AUTO_EXPOSURE_LOCK);
        const char *awb = mParams.get(CP::KEY_AUTO_WHITEBALANCE_LOCK);
        const bool lockAe = ae && !strcmp(ae, CP::TRUE), lockAwb = awb && !strcmp(awb, CP::TRUE);
        send(CP::KEY_AUTO_EXPOSURE_LOCK, CID_AEAWB_LOCK, lockAe && lockAwb ? AE_AWB_LOCKED
                : lockAe ? AE_LOCKED : lockAwb ? AWB_LOCKED : AE_AWB_UNLOCKED);
    }
}

Size Settings::previewSize() const {
    int w = 0, h = 0;
    mParams.getPreviewSize(&w, &h);
    return { (uint32_t)w, (uint32_t)h };
}

Size Settings::pictureSize() const {
    int w = 0, h = 0;
    mParams.getPictureSize(&w, &h);
    return { (uint32_t)w, (uint32_t)h };
}

bool Settings::previewIsPlanar() const {
    const char *format = mParams.getPreviewFormat();
    return format && !strcmp(format, CP::PIXEL_FORMAT_YUV420P);
}

bool Settings::recordingHint() const {
    const char *hint = mParams.get(CP::KEY_RECORDING_HINT);
    return hint && !strcmp(hint, CP::TRUE);
}

uint32_t Settings::zoomPercent() const {
    return 100 + 10 * std::max(0, mParams.getInt(CP::KEY_ZOOM));
}

bool Settings::canFocus() const {
    const char *mode = mParams.get(CP::KEY_FOCUS_MODE);
    return mode && (!strcmp(mode, CP::FOCUS_MODE_AUTO) || !strcmp(mode, CP::FOCUS_MODE_MACRO));
}

/* center of a window that has to fit into 0..size */
static int clampWindow(int center, int window, int size) {
    if (size <= window)
        return size / 2;
    return std::min(size - window / 2 - 1, std::max(window / 2, center));
}

struct touch_area Settings::focusArea(Size sensor) const {
    static const struct touch_area NONE = { 0, 0, 1, 1, 1 };
    int a[5];
    if (!mParams.getInt(CP::KEY_MAX_NUM_FOCUS_AREAS)
            || !parseArea(mParams.get(CP::KEY_FOCUS_AREAS), a) || !a[4])
        return NONE;
    /* the coordinates refer to the zoomed image */
    const int w = sensor.w * 100 / zoomPercent(), h = sensor.h * 100 / zoomPercent();
    const int x = (a[0] + a[2] + 2000) * w / 4000 + ((int)sensor.w - w) / 2;
    const int y = (a[1] + a[3] + 2000) * h / 4000 + ((int)sensor.h - h) / 2;
    /*
     * The s5k4ecgx driver puts windows of a fixed size around the area, but
     * rotates the position by 180 degrees first, although the sensor counts
     * the windows in the same direction as the pixels: undo that. Pass a
     * point, the driver forgets the size when it rotates. Keep the windows
     * inside the image, they would wrap around to the opposite edge.
     */
    const struct touch_area area = {
        (int)sensor.w - clampWindow(x, AF_WINDOW_W, sensor.w),
        (int)sensor.h - clampWindow(y, AF_WINDOW_H, sensor.h),
        0, 0, a[4],
    };
    return area;
}

JpegInfo Settings::jpegInfo() const {
    const CP &p = mParams;
    JpegInfo info;
    char prop[PROPERTY_VALUE_MAX];

    info.quality = p.getInt(CP::KEY_JPEG_QUALITY);
    if (info.quality <= 0)
        info.quality = 90;
    info.thumbW = std::min(640, std::max(0, p.getInt(CP::KEY_JPEG_THUMBNAIL_WIDTH)));
    info.thumbH = std::min(640, std::max(0, p.getInt(CP::KEY_JPEG_THUMBNAIL_HEIGHT)));
    info.thumbQuality = p.getInt(CP::KEY_JPEG_THUMBNAIL_QUALITY);
    if (info.thumbQuality <= 0)
        info.thumbQuality = 90;
    info.rotation = p.getInt(CP::KEY_ROTATION);
    property_get("ro.product.manufacturer", prop, "");
    info.make = prop;
    property_get("ro.product.model", prop, "");
    info.model = prop;
    memset(&info.sensor, 0, sizeof(info.sensor));

    const char *lat = p.get(CP::KEY_GPS_LATITUDE), *lon = p.get(CP::KEY_GPS_LONGITUDE);
    const char *alt = p.get(CP::KEY_GPS_ALTITUDE), *time = p.get(CP::KEY_GPS_TIMESTAMP);
    const char *method = p.get(CP::KEY_GPS_PROCESSING_METHOD);
    info.hasGps = lat && lon;
    info.latitude = lat ? atof(lat) : 0;
    info.longitude = lon ? atof(lon) : 0;
    info.altitude = alt ? atof(alt) : 0;
    info.gpsTime = time ? atoll(time) : 0;
    info.gpsMethod = method ? method : "";
    return info;
}

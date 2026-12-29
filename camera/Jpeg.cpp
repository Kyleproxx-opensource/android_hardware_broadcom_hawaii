/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "hawaii.camera"

#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>

#include <cutils/log.h>
#include <libyuv/scale.h>

extern "C" {
#include <jpeglib.h>
}

#include "Frame.h"
#include "Jpeg.h"

namespace {

struct Planes {
    const uint8_t *y, *u, *v;
    uint32_t stride, cstride;       /* multiples of 16 and 8 */
    uint32_t w, h;
};

struct ErrorManager {
    jpeg_error_mgr base;
    jmp_buf escape;
};

void onError(j_common_ptr cinfo) {
    (*cinfo->err->output_message)(cinfo);
    longjmp(reinterpret_cast<ErrorManager *>(cinfo->err)->escape, 1);
}

void onMessage(j_common_ptr cinfo) {
    char text[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, text);
    ALOGE("libjpeg: %s", text);
}

std::vector<uint8_t> compress(const Planes &p, int quality, const std::vector<uint8_t> &app1) {
    jpeg_compress_struct c;
    ErrorManager err;
    unsigned char *out = NULL;
    unsigned long size = 0;

    c.err = jpeg_std_error(&err.base);
    err.base.error_exit = onError;
    err.base.output_message = onMessage;
    if (setjmp(err.escape)) {
        jpeg_destroy_compress(&c);
        free(out);
        return std::vector<uint8_t>();
    }
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &out, &size);
    c.image_width = p.w;
    c.image_height = p.h;
    c.input_components = 3;
    c.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, std::max(1, std::min(quality, 100)), TRUE);
    c.dct_method = JDCT_IFAST;
    c.raw_data_in = TRUE;
    c.comp_info[0].h_samp_factor = c.comp_info[0].v_samp_factor = 2;
    for (int i = 1; i < 3; i++)
        c.comp_info[i].h_samp_factor = c.comp_info[i].v_samp_factor = 1;
    c.write_JFIF_header = app1.empty();
    jpeg_start_compress(&c, TRUE);
    if (!app1.empty())
        jpeg_write_marker(&c, JPEG_APP0 + 1, app1.data(), app1.size());

    JSAMPROW y[16], u[8], v[8];
    JSAMPARRAY planes[3] = { y, u, v };
    while (c.next_scanline < p.h) {
        for (uint32_t i = 0; i < 16; i++)
            y[i] = const_cast<uint8_t *>(p.y) + std::min(c.next_scanline + i, p.h - 1) * p.stride;
        for (uint32_t i = 0; i < 8; i++) {
            const uint32_t row = std::min(c.next_scanline / 2 + i, (p.h + 1) / 2 - 1);
            u[i] = const_cast<uint8_t *>(p.u) + row * p.cstride;
            v[i] = const_cast<uint8_t *>(p.v) + row * p.cstride;
        }
        jpeg_write_raw_data(&c, planes, 16);
    }
    jpeg_finish_compress(&c);
    std::vector<uint8_t> result(out, out + size);
    jpeg_destroy_compress(&c);
    free(out);
    return result;
}

std::vector<uint8_t> makeThumbnail(const Planes &p, uint32_t w, uint32_t h, int quality) {
    /* cut off what doesn't fit the shape of the thumbnail */
    uint32_t cropW = p.w, cropH = p.h;
    if ((uint64_t)cropW * h > (uint64_t)cropH * w)
        cropW = (cropH * w / h) & ~1u;
    else
        cropH = (cropW * h / w) & ~1u;
    const uint32_t x = ((p.w - cropW) / 2) & ~1u, y = ((p.h - cropH) / 2) & ~1u;

    const uint32_t stride = (w + 15) & ~15u, cstride = stride / 2, ch = (h + 1) / 2;
    std::vector<uint8_t> buf(stride * h + 2 * cstride * ch);
    uint8_t *dy = buf.data(), *du = dy + stride * h, *dv = du + cstride * ch;
    const uint32_t coffset = y / 2 * p.cstride + x / 2;
    libyuv::I420Scale(p.y + y * p.stride + x, p.stride, p.u + coffset, p.cstride,
            p.v + coffset, p.cstride, cropW, cropH, dy, stride, du, cstride, dv, cstride,
            w, h, libyuv::kFilterBox);

    const Planes t = { dy, du, dv, stride, cstride, w, h };
    std::vector<uint8_t> jpeg;
    /* it has to fit into the 64K Exif segment */
    for (; quality > 0; quality -= 15) {
        jpeg = compress(t, quality, std::vector<uint8_t>());
        if (jpeg.size() < 60000)
            return jpeg;
    }
    return std::vector<uint8_t>();
}

/* One TIFF image file directory, little endian. */
class Ifd {
public:
    void ascii(uint16_t tag, const std::string &s) {
        add(tag, 2, s.size() + 1, s.c_str(), s.size() + 1);
    }
    void undefined(uint16_t tag, const void *data, uint32_t size) { add(tag, 7, size, data, size); }
    void byte(uint16_t tag, uint8_t v) { add(tag, 1, 1, &v, 1); }
    void bytes(uint16_t tag, const uint8_t *v, uint32_t n) { add(tag, 1, n, v, n); }
    void u16(uint16_t tag, uint16_t v) { add(tag, 3, 1, &v, 2); }
    void u32(uint16_t tag, uint32_t v) { add(tag, 4, 1, &v, 4); }
    void rationals(uint16_t tag, const uint32_t *v, uint32_t n) { add(tag, 5, n, v, 8 * n); }
    void rational(uint16_t tag, uint32_t num, uint32_t den) {
        const uint32_t v[2] = { num, den };
        rationals(tag, v, 1);
    }
    /* "num/den" */
    void rational(uint16_t tag, const char *s) {
        unsigned num, den;
        if (sscanf(s, "%u/%u", &num, &den) == 2 && den)
            rational(tag, num, den);
    }

    uint32_t size() const {
        uint32_t n = 2 + 12 * mEntries.size() + 4;
        for (const Entry &e : mEntries)
            if (e.data.size() > 4)
                n += (e.data.size() + 1) & ~1u;
        return n;
    }
    /* "start": offset of this directory in the TIFF data */
    void write(std::vector<uint8_t> *out, uint32_t start, uint32_t next) {
        std::stable_sort(mEntries.begin(), mEntries.end(),
                [](const Entry &a, const Entry &b) { return a.tag < b.tag; });
        uint32_t extra = start + 2 + 12 * mEntries.size() + 4;
        const uint16_t count = mEntries.size();
        put(out, &count, 2);
        for (const Entry &e : mEntries) {
            put(out, &e.tag, 2);
            put(out, &e.type, 2);
            put(out, &e.count, 4);
            if (e.data.size() <= 4) {
                uint8_t inlined[4] = { 0, 0, 0, 0 };
                memcpy(inlined, e.data.data(), e.data.size());
                put(out, inlined, 4);
            } else {
                put(out, &extra, 4);
                extra += (e.data.size() + 1) & ~1u;
            }
        }
        put(out, &next, 4);
        for (const Entry &e : mEntries) {
            if (e.data.size() > 4) {
                put(out, e.data.data(), e.data.size());
                if (e.data.size() & 1)
                    out->push_back(0);
            }
        }
    }

private:
    struct Entry {
        uint16_t tag, type;
        uint32_t count;
        std::vector<uint8_t> data;
    };
    static void put(std::vector<uint8_t> *out, const void *p, size_t n) {
        const uint8_t *b = static_cast<const uint8_t *>(p);
        out->insert(out->end(), b, b + n);
    }
    void add(uint16_t tag, uint16_t type, uint32_t count, const void *p, size_t n) {
        const uint8_t *b = static_cast<const uint8_t *>(p);
        mEntries.push_back({ tag, type, count, std::vector<uint8_t>(b, b + n) });
    }
    std::vector<Entry> mEntries;
};

void addGps(Ifd *gps, const JpegInfo &info) {
    static const uint8_t version[4] = { 2, 2, 0, 0 };
    gps->bytes(0x00, version, 4);
    const double coord[2] = { info.latitude, info.longitude };
    static const char *const refs[2][2] = { { "N", "S" }, { "E", "W" } };
    for (int i = 0; i < 2; i++) {
        /* in 1/10000 seconds, so that rounding carries over */
        const uint64_t t = llround(fabs(coord[i]) * 36000000.0);
        const uint32_t dms[6] = { (uint32_t)(t / 36000000), 1, (uint32_t)(t / 600000 % 60), 1,
                                  (uint32_t)(t % 600000), 10000 };
        gps->ascii(1 + 2 * i, refs[i][coord[i] < 0]);
        gps->rationals(2 + 2 * i, dms, 3);
    }
    gps->byte(0x05, info.altitude < 0);
    gps->rational(0x06, lround(fabs(info.altitude) * 100), 100);

    const time_t t = info.gpsTime;
    struct tm tm;
    if (t > 0 && gmtime_r(&t, &tm)) {
        const uint32_t hms[6] = { (uint32_t)tm.tm_hour, 1, (uint32_t)tm.tm_min, 1,
                                  (uint32_t)tm.tm_sec, 1 };
        char date[16];
        strftime(date, sizeof(date), "%Y:%m:%d", &tm);
        gps->rationals(0x07, hms, 3);
        gps->ascii(0x1d, date);
    }
    if (!info.gpsMethod.empty()) {
        const std::string method = std::string("ASCII\0\0\0", 8) + info.gpsMethod;
        gps->undefined(0x1b, method.data(), method.size());
    }
}

std::vector<uint8_t> makeExif(const JpegInfo &info, uint32_t w, uint32_t h,
        const std::vector<uint8_t> &thumb) {
    char now[24] = "";
    const time_t t = time(NULL);
    struct tm tm;
    if (localtime_r(&t, &tm))
        strftime(now, sizeof(now), "%Y:%m:%d %H:%M:%S", &tm);
    const struct exif_sensor_info &s = info.sensor;

    Ifd exif;
    exif.rational(0x829a, s.exposureTime);
    exif.rational(0x829d, s.fNumber);
    if (int program = atoi(s.exposureProgram))
        exif.u16(0x8822, program);
    if (int iso = atoi(s.isoSpeedRating))
        exif.u16(0x8827, iso);
    exif.undefined(0x9000, "0220", 4);
    exif.ascii(0x9003, now);
    exif.ascii(0x9004, now);
    exif.undefined(0x9101, "\1\2\3", 4);
    exif.rational(0x9205, s.maxLensAperture);
    if (s.flash[0])
        exif.u16(0x9209, atoi(s.flash));
    exif.rational(0x920a, s.focalLength);
    exif.undefined(0xa000, "0100", 4);
    exif.u16(0xa001, 1 /* sRGB */);
    exif.u32(0xa002, w);
    exif.u32(0xa003, h);

    Ifd gps;
    if (info.hasGps)
        addGps(&gps, info);

    Ifd main;
    main.ascii(0x010f, info.make);
    main.ascii(0x0110, info.model);
    main.u16(0x0112, info.rotation == 90 ? 6 : info.rotation == 180 ? 3
            : info.rotation == 270 ? 8 : 1);
    main.rational(0x011a, 72, 1);
    main.rational(0x011b, 72, 1);
    main.u16(0x0128, 2);
    main.ascii(0x0132, now);
    main.u16(0x0213, 1);
    /* 8 bytes TIFF header, then main, exif, gps, thumbnail directories */
    const uint32_t exifAt = 8 + main.size() + (info.hasGps ? 24 : 12);
    const uint32_t gpsAt = exifAt + exif.size();
    const uint32_t thumbAt = gpsAt + (info.hasGps ? gps.size() : 0);
    main.u32(0x8769, exifAt);
    if (info.hasGps)
        main.u32(0x8825, gpsAt);

    static const uint8_t header[14] = { 'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0 };
    std::vector<uint8_t> out(header, header + sizeof(header));
    main.write(&out, 8, thumb.empty() ? 0 : thumbAt);
    exif.write(&out, exifAt, 0);
    if (info.hasGps)
        gps.write(&out, gpsAt, 0);
    if (!thumb.empty()) {
        Ifd ifd1;
        ifd1.u16(0x0103, 6 /* JPEG */);
        ifd1.rational(0x011a, 72, 1);
        ifd1.rational(0x011b, 72, 1);
        ifd1.u16(0x0128, 2);
        ifd1.u32(0x0202, thumb.size());
        ifd1.u32(0x0201, thumbAt + ifd1.size() + 12);
        ifd1.write(&out, thumbAt, 0);
        out.insert(out.end(), thumb.begin(), thumb.end());
    }
    return out;
}

} // namespace

std::vector<uint8_t> encodeJpeg(const Frame &f, const JpegInfo &info) {
    const Planes p = { f.y, f.u, f.v, f.stride, f.cstride, f.w, f.h };
    std::vector<uint8_t> thumb;
    if (info.thumbW && info.thumbH)
        thumb = makeThumbnail(p, info.thumbW, info.thumbH, info.thumbQuality);
    return compress(p, info.quality, makeExif(info, f.w, f.h, thumb));
}

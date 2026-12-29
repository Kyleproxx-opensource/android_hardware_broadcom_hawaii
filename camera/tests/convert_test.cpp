/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Runs a synthetic sensor image through the hardware and the JPEG encoder and
 * checks position and colour of what comes out. Needs the device, not the
 * camera.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Frame.h"
#include "Jpeg.h"

/* quadrants: Y, U, V */
static const uint8_t COLOUR[4][3] = {
    { 60, 90, 200 }, { 110, 200, 90 }, { 160, 60, 60 }, { 210, 150, 170 },
};

static int gBad;

/* what is in the middle of each quadrant */
static void show(const Frame &f) {
    for (int q = 0; q < 4; q++) {
        const uint32_t x = f.w / 4 * (q & 1 ? 3 : 1), y = f.h / 4 * (q & 2 ? 3 : 1);
        printf("      %d,%d,%d", f.y[y * f.stride + x], f.u[y / 2 * f.cstride + x / 2],
                f.v[y / 2 * f.cstride + x / 2]);
    }
    printf("\n");
}

static void expect(const char *what, const Frame &f, const int order[4]) {
    f.syncForCpu();
    int worst = 0;
    for (int q = 0; q < 4; q++) {
        const uint8_t *c = COLOUR[order[q]];
        const uint32_t x0 = q & 1 ? f.w / 2 : 0, y0 = q & 2 ? f.h / 2 : 0;
        for (uint32_t y = y0 + 16; y < y0 + f.h / 2 - 16; y += 2) {
            for (uint32_t x = x0 + 16; x < x0 + f.w / 2 - 16; x += 2) {
                const int d[3] = { f.y[y * f.stride + x] - c[0],
                    f.u[y / 2 * f.cstride + x / 2] - c[1], f.v[y / 2 * f.cstride + x / 2] - c[2] };
                for (int i = 0; i < 3; i++)
                    if (abs(d[i]) > worst)
                        worst = abs(d[i]);
            }
        }
    }
    printf("%s %-34s worst difference %d\n", worst > 6 ? "BAD" : "ok ", what, worst);
    if (worst > 6) {
        gBad++;
        show(f);
    }
}

int main(int argc, char **argv) {
    static const struct { uint32_t sw, sh, w, h, zoom, flip; } CASES[] = {
        { 1280, 960, 1280, 960, 100, 0 }, { 1280, 960, 1280, 720, 100, 0 },
        { 640, 480, 640, 480, 100, 0 }, { 640, 480, 320, 240, 100, 0 },
        { 640, 480, 176, 144, 100, 0 }, { 1024, 768, 800, 480, 100, 0 },
        { 1024, 768, 720, 480, 100, 0 },
        { 1280, 960, 1280, 720, 200, 0 }, { 640, 480, 640, 480, 400, 0 },
        { 640, 480, 640, 480, 100, 1 }, { 640, 480, 640, 480, 100, 2 },
        { 2560, 1920, 2560, 1920, 100, 0 }, { 2560, 1920, 2560, 1920, 150, 0 },
        { 2560, 1920, 1600, 960, 100, 0 }, { 2560, 1920, 2560, 1920, 100, 0 },
        { 2560, 1920, 2560, 1920, 100, 0 }, { 2560, 1920, 2560, 1920, 100, 0 },
    };
    for (const auto &c : CASES) {
        for (int encoder = 0; encoder < 2; encoder++) {
            if (encoder && c.w > 1280)
                continue;
            auto raw = RawImage::create(c.sw, c.sh, UIP_UYVY);
            auto frame = Frame::create(c.w, c.h, encoder);
            if (!raw || !frame) {
                printf("BAD no memory\n");
                return 1;
            }
            uint8_t *p = raw->ion->virt;
            for (uint32_t y = 0; y < c.sh; y++)
                for (uint32_t x = 0; x < c.sw; x += 2, p += 4) {
                    const uint8_t *k = COLOUR[(y >= c.sh / 2) * 2 + (x >= c.sw / 2)];
                    p[0] = k[1]; p[1] = k[0]; p[2] = k[2]; p[3] = k[0];
                }

            char what[80];
            snprintf(what, sizeof(what), "%ux%u>%ux%u zoom%u flip%u %s", c.sw, c.sh, c.w, c.h,
                    c.zoom, c.flip, encoder ? "gralloc" : "");
            const nsecs_t start = systemTime(SYSTEM_TIME_MONOTONIC);
            if (!convert(*raw, c.sw, c.sh, c.zoom, c.flip, *frame)) {
                printf("BAD %s failed\n", what);
                gBad++;
                continue;
            }
            waitForHardware();
            const int ms = (systemTime(SYSTEM_TIME_MONOTONIC) - start) / 1000000;
            static const int ORDER[3][4] = { { 0, 1, 2, 3 }, { 1, 0, 3, 2 }, { 2, 3, 0, 1 } };
            expect(what, *frame, ORDER[c.flip]);
            printf("      %d ms\n", ms);

            if (argc > 1 && !encoder && c.zoom == 100 && !c.flip && c.w == 2560) {
                JpegInfo info = JpegInfo();
                info.quality = info.thumbQuality = 90;
                info.thumbW = 320;
                info.thumbH = 240;
                info.rotation = 90;
                info.make = "make";
                info.model = "model";
                strcpy(info.sensor.exposureTime, "1/30");
                strcpy(info.sensor.fNumber, "26/10");
                strcpy(info.sensor.isoSpeedRating, "100,");
                info.hasGps = true;
                info.latitude = -33.5;
                info.longitude = 151.25;
                info.altitude = 12.5;
                info.gpsTime = 1400000000;
                info.gpsMethod = "GPS";
                const nsecs_t t = systemTime(SYSTEM_TIME_MONOTONIC);
                const std::vector<uint8_t> jpeg = encodeJpeg(*frame, info);
                printf("%s jpeg: %zu bytes, %d ms\n", jpeg.empty() ? "BAD" : "ok ", jpeg.size(),
                        (int)((systemTime(SYSTEM_TIME_MONOTONIC) - t) / 1000000));
                gBad += jpeg.empty();
                if (FILE *out = fopen(argv[1], "wb")) {
                    fwrite(jpeg.data(), 1, jpeg.size(), out);
                    fclose(out);
                }
            }
        }
    }
    printf("%d bad\n", gBad);
    return gBad != 0;
}

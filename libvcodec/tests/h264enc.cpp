/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * h264enc <firmware> <width> <height> <frames.yuv> <file.264> [QP|bits/s]
 *         [I picture interval] [fps]
 *
 * Encodes planar YUV 4:2:0 frames with the H.264 encoder of this directory.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "../../gralloc/WrapMemHandle.h"
#include "../../libuip/formats.h"
#include "../H264Encoder.h"
#include "../RateControl.h"

static bool readFrame(FILE *in, uint8_t *p, unsigned width, unsigned height, unsigned stride,
                      unsigned rows)
{
    for (int plane = 0; plane < 3; ++plane) {
        const unsigned d = plane ? 2 : 1;
        for (unsigned y = 0; y < height / d; ++y)
            if (fread(p + y * (stride / d), 1, width / d, in) != width / d)
                return false;
        p += stride / d * (rows / d);
    }
    return true;
}

static double now()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr, "h264enc <firmware> <width> <height> <frames.yuv> <file.264> "
                "[QP|bits/s] [GOP] [fps]\n");
        return 2;
    }
    const unsigned width = atoi(argv[2]), height = atoi(argv[3]);
    const unsigned qp = argc > 6 ? atoi(argv[6]) : 26, interval = argc > 7 ? atoi(argv[7]) : 30;
    const double rate = argc > 8 ? atof(argv[8]) : 30;
    FILE *in = fopen(argv[4], "rb"), *out = fopen(argv[5], "wb");
    H264Encoder encoder;
    if (!in || !out || !encoder.init(argv[1]) || !encoder.configure(width, height)) {
        fprintf(stderr, "cannot start\n");
        return 1;
    }
    /* the converter wants all planes and rows to start at a multiple of 32 */
    const unsigned stride = ALIGN_UP(width, 32u), rows = ALIGN_UP(height, 4u);
    const size_t size = stride * rows * 3 / 2;
    ion_buffer *mem = ion_alloc_buffer(ALIGN_UP(size, 4096u), 0, 0, ION_FLAG_HEAP_SELECT |
                                       ION_FLAG_USER_MAP | ION_FLAG_WRITECOMBINE);
    if (!mem)
        return 1;
    HwImgBuf *src = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *handle = new WrapMemHandle(mem->phys, mem->virt, mem->size);
    src->setMemHandle(handle);
    handle->release();
    src->setGeometry(stride, rows);
    src->setFormat(FMT_YUV420P, LAYOUT_LINEAR, 3);
    src->setCrop(width, height);

    std::vector<uint8_t> data = encoder.headers();
    fwrite(&data[0], 1, data.size(), out);
    RateControl control;
    control.start(qp, rate, (width + 15) / 16 * ((height + 15) / 16));
    unsigned frames = 0, failed = 0, coded = 0, tries = 0;
    size_t bytes = 0;
    double preparing = 0, coding = 0;
    for (bool more = true; more || coded + failed < frames; ) {
        /* one ahead */
        while (more && frames - coded - failed < H264Encoder::kPrepared) {
            more = readFrame(in, mem->virt, width, height, stride, rows);
            const double start = now();
            const bool ok = !more || encoder.prepare(src);
            preparing += now() - start;
            if (!ok) {
                fprintf(stderr, "cannot prepare picture %u\n", frames);
                return 1;
            }
            frames += more;
        }
        if (coded + failed == frames)
            break;
        const unsigned number = coded + failed;
        const bool key = number % interval == 0 || encoder.needsKey();
        unsigned q = qp <= 51 ? qp : control.pick(key, number * 1000000LL / rate);
        const double start = now();
        bool ok = encoder.code(key, q, &data);
        while (ok && qp > 51 && control.again(key, data.size() * 8, &q)) {
            ok = encoder.code(key, q, &data);
            ++tries;
        }
        coding += now() - start;
        encoder.finish();
        if (!ok) {
            ++failed;
            continue;
        }
        ++coded;
        control.done(key, data.size() * 8, q);
        if (qp > 51 && getenv("VERBOSE"))
            printf("%u %c qp %u %zu bits\n", number, key ? 'I' : 'P', q, data.size() * 8);
        bytes += data.size();
        fwrite(&data[0], 1, data.size(), out);
    }
    fprintf(stderr, "%u frames, %u failed, %u repeated, %zu bytes, %.0f bits/s, "
            "%.1f ms to prepare, %.1f to code\n", frames, failed, tries, bytes,
            bytes * 8 * rate / frames, preparing * 1000 / frames, coding * 1000 / frames);
    fclose(out);
    delete src;
    ion_free_buffer(mem);
    return failed ? 1 : 0;
}

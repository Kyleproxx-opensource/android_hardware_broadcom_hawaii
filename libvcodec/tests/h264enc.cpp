/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * h264enc <firmware> <width> <height> <frames.yuv> <file.264> [QP] [I picture interval]
 *
 * Encodes planar YUV 4:2:0 frames with the H.264 encoder of this directory.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "../../gralloc/WrapMemHandle.h"
#include "../../libuip/formats.h"
#include "../H264Encoder.h"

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

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr, "h264enc <firmware> <width> <height> <frames.yuv> <file.264> [QP] [GOP]\n");
        return 2;
    }
    const unsigned width = atoi(argv[2]), height = atoi(argv[3]);
    const unsigned qp = argc > 6 ? atoi(argv[6]) : 26, interval = argc > 7 ? atoi(argv[7]) : 30;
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
    unsigned frames = 0, failed = 0;
    size_t bytes = 0;
    double seconds = 0;
    while (readFrame(in, mem->virt, width, height, stride, rows)) {
        timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        bool ok = encoder.encode(src, frames % interval == 0, qp, &data);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        seconds += t1.tv_sec - t0.tv_sec + (t1.tv_nsec - t0.tv_nsec) / 1e9;
        ++frames;
        if (!ok) {
            ++failed;
            continue;
        }
        bytes += data.size();
        fwrite(&data[0], 1, data.size(), out);
    }
    fprintf(stderr, "%u frames, %u failed, %zu bytes, %.1f frames/s\n", frames, failed, bytes,
            frames / seconds);
    fclose(out);
    delete src;
    ion_free_buffer(mem);
    return failed ? 1 : 0;
}

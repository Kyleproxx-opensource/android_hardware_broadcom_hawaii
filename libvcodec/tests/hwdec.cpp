/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * hwdec <firmware> <in.264|in.m4v> [out.yuv]: decodes a byte stream, writes planar YUV 4:2:0.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../H264Decoder.h"
#include "../Mpeg4Decoder.h"

static FILE *gOut;
static unsigned gFrames;

static double now()
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void save(VideoDecoder &dec)
{
    VideoFrame f;
    while (dec.getFrame(&f)) {
        ++gFrames;
        if (!gOut)
            continue;
        dec.wait();
        ion_invalidate_cache(f.pic->yuv->handle, 0, f.pic->yuv->size);
        size_t size = f.pic->yuv->size;
        std::vector<uint8_t> copy(f.pic->yuv->virt, f.pic->yuv->virt + size), line(f.cropWidth);
        for (int plane = 0; plane < 3; ++plane) {
            unsigned d = plane ? 2 : 1;
            for (unsigned y = 0; y < f.cropHeight / d; ++y) {
                for (unsigned x = 0; x < f.cropWidth / d; ++x) {
                    unsigned px = f.cropLeft / d + x, py = f.cropTop / d + y;
                    if (plane)
                        px = px * 2 + plane - 1;
                    line[x] = copy[px / 128 * f.stride * 128 + (plane ? f.lumaSize : 0) +
                                   py * 128 + px % 128];
                }
                fwrite(&line[0], 1, f.cropWidth / d, gOut);
            }
        }
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "hwdec <firmware> <in.264|in.m4v> [out.yuv]\n");
        return 2;
    }
    FILE *in = fopen(argv[2], "rb");
    if (!in) {
        perror(argv[2]);
        return 1;
    }
    std::vector<uint8_t> d;
    uint8_t buf[65536];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), in)) > 0;)
        d.insert(d.end(), buf, buf + n);
    fclose(in);
    if (argc > 3 && !(gOut = fopen(argv[3], "wb"))) {
        perror(argv[3]);
        return 1;
    }

    const char *suffix = strrchr(argv[2], '.');
    std::unique_ptr<VideoDecoder> decoder;
    if (suffix && !strcmp(suffix, ".m4v"))
        decoder.reset(new Mpeg4Decoder);
    else
        decoder.reset(new H264Decoder);
    VideoDecoder &dec = *decoder;
    if (!dec.init(argv[1])) {
        fprintf(stderr, "cannot start\n");
        return 1;
    }
    double start = now();
    size_t from = 0;
    for (size_t i = 0; i <= d.size(); ++i) {
        bool end = i == d.size();
        if (!end && !(i + 3 <= d.size() && !d[i] && !d[i + 1] && d[i + 2] == 1))
            continue;
        if (i > from)
            dec.data(&d[from], i - from, 0);
        save(dec);
        from = i;
        i += 2;
    }
    dec.drain();
    save(dec);
    dec.wait();
    double t = now() - start;
    fprintf(stderr, "%u frames, %u errors, %.2f s, %.1f frames/s\n", gFrames, dec.errors(), t,
            gFrames / t);
    if (gOut)
        fclose(gOut);
    return dec.errors() != 0;
}

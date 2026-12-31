/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * codectest <component> <width> <height> <in.264> [-s] [out.yuv]
 *
 * Decodes an H.264 stream through Android's media service, as an app would. With -s the pictures
 * go to a surface of the screen's compositor, otherwise their visible part is written as planar
 * YUV 4:2:0. Also checks that every time stamp comes out only once.
 * With FLUSHES=n in the environment it starts over n times in the middle. MAX=1280x720 announces
 * that the size may change up to this one. GAPS=ms shows after which pictures it took longer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <set>
#include <vector>

#include <binder/ProcessState.h>
#include <gui/Surface.h>
#include <gui/SurfaceComposerClient.h>
#include <media/ICrypto.h>
#include <media/stagefright/MediaCodec.h>
#include <media/stagefright/foundation/ABuffer.h>
#include <media/stagefright/foundation/ALooper.h>
#include <media/stagefright/foundation/AMessage.h>

using namespace android;

static double now()
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "codectest <component> <width> <height> <in.264> [-s] [out.yuv]\n");
        return 2;
    }
    bool screen = argc > 5 && !strcmp(argv[5], "-s");
    int flushes = getenv("FLUSHES") ? atoi(getenv("FLUSHES")) : 0;
    FILE *in = fopen(argv[4], "rb");
    FILE *out = argc > 5 && !screen ? fopen(argv[5], "wb") : NULL;
    if (!in) {
        perror(argv[4]);
        return 1;
    }
    std::vector<uint8_t> d;
    uint8_t part[65536];
    for (size_t n; (n = fread(part, 1, sizeof(part), in)) > 0;)
        d.insert(d.end(), part, part + n);
    fclose(in);

    /* a picture ends where something other than one of its slices follows */
    std::vector<size_t> starts;
    bool slices = false;
    for (size_t i = 0; i + 4 < d.size(); ++i) {
        if (d[i] || d[i + 1] || d[i + 2] != 1)
            continue;
        int type = d[i + 3] & 0x1f;
        bool slice = type == 1 || type == 5;
        if (starts.empty() || (slices && (!slice || d[i + 4] & 0x80))) {
            starts.push_back(i && !d[i - 1] ? i - 1 : i);
            slices = false;
        }
        slices = slices || slice;
        i += 3;
    }
    size_t pictures = starts.size();
    starts.push_back(d.size());
    size_t largest = 0;
    for (size_t i = 0; i < pictures; ++i)
        largest = std::max(largest, starts[i + 1] - starts[i]);

    ProcessState::self()->startThreadPool();
    sp<ALooper> looper = new ALooper;
    looper->start();

    sp<SurfaceComposerClient> client;
    sp<SurfaceControl> control;
    sp<Surface> surface;
    if (screen) {
        client = new SurfaceComposerClient;
        control = client->createSurface(String8("codectest"), 480, 800, PIXEL_FORMAT_RGBX_8888, 0);
        SurfaceComposerClient::openGlobalTransaction();
        control->setLayer(0x7fffffff);
        control->show();
        SurfaceComposerClient::closeGlobalTransaction();
        surface = control->getSurface();
    }

    sp<MediaCodec> codec = MediaCodec::CreateByComponentName(looper, argv[1]);
    if (codec == NULL) {
        fprintf(stderr, "no %s\n", argv[1]);
        return 1;
    }
    sp<AMessage> format = new AMessage;
    format->setString("mime", "video/avc");
    format->setInt32("width", atoi(argv[2]));
    format->setInt32("height", atoi(argv[3]));
    format->setInt32("max-input-size", largest);
    int maxWidth, maxHeight;
    if (getenv("MAX") && sscanf(getenv("MAX"), "%dx%d", &maxWidth, &maxHeight) == 2) {
        format->setInt32("max-width", maxWidth);
        format->setInt32("max-height", maxHeight);
    }
    const double gap = getenv("GAPS") ? atof(getenv("GAPS")) / 1000 : 1e9;
    status_t err = codec->configure(format, surface, NULL, 0);
    if (!err)
        err = codec->start();
    if (err) {
        fprintf(stderr, "cannot start: %d\n", err);
        return 1;
    }
    Vector<sp<ABuffer> > inputs, outputs;
    codec->getInputBuffers(&inputs);
    codec->getOutputBuffers(&outputs);

    double start = now(), progress = start;
    double last = start;
    size_t next = 0, frames = 0, twice = 0;
    std::set<int64_t> times;
    int32_t stride = 0, rows = 0, left = 0, top = 0, right = -1, bottom = -1;
    for (bool ended = false; !ended;) {
        size_t index, offset, size;
        while (next <= pictures && !codec->dequeueInputBuffer(&index, 0)) {
            size_t n = 0;
            if (next < pictures) {
                n = starts[next + 1] - starts[next];
                if (n > inputs[index]->capacity()) {
                    fprintf(stderr, "picture of %zu bytes is too large\n", n);
                    n = inputs[index]->capacity();
                }
                memcpy(inputs[index]->base(), &d[starts[next]], n);
            }
            codec->queueInputBuffer(index, 0, n, next * 40000,
                                    next == pictures ? MediaCodec::BUFFER_FLAG_EOS : 0);
            ++next;
        }
        int64_t time;
        uint32_t flags;
        err = codec->dequeueOutputBuffer(&index, &offset, &size, &time, &flags, 5000);
        if (err == -EAGAIN && now() - progress < 3)
            continue;
        progress = now();
        if (err == INFO_OUTPUT_BUFFERS_CHANGED) {
            codec->getOutputBuffers(&outputs);
        } else if (err == INFO_FORMAT_CHANGED) {
            sp<AMessage> f;
            codec->getOutputFormat(&f);
            f->findInt32("stride", &stride);
            f->findInt32("slice-height", &rows);
            f->findRect("crop", &left, &top, &right, &bottom);
        } else if (err) {
            fprintf(stderr, "error %d after %zu frames\n", err, frames);
            break;
        } else {
            ended = flags & MediaCodec::BUFFER_FLAG_EOS;
            if (size) {
                if (now() - last > gap)
                    fprintf(stderr, "%.1f ms after picture %zu\n", (now() - last) * 1000, frames);
                last = now();
                ++frames;
                twice += !times.insert(time).second;
            }
            if (size && out) {
                const uint8_t *p = outputs[index]->base();
                for (int plane = 0; plane < 3; ++plane) {
                    int d = plane ? 2 : 1;
                    for (int y = top / d; y < (bottom + 1) / d; ++y)
                        fwrite(p + y * (stride / d) + left / d, 1, (right + 1 - left) / d, out);
                    p += stride / d * (rows / d);
                }
            }
            if (screen && size)
                codec->renderOutputBufferAndRelease(index);
            else
                codec->releaseOutputBuffer(index);
            if (flushes && frames % 7 == 6 && !ended) {
                /* as if the user went back to the start */
                --flushes;
                codec->flush();
                next = frames = 0;
                times.clear();
                if (out)
                    rewind(out);
            }
        }
    }
    double t = now() - start;
    fprintf(stderr, "%zu pictures in, %zu frames out, %zu twice, %.2f s, %.1f per second\n",
            pictures, frames, twice, t, frames / t);
    codec->stop();
    codec->release();
    if (out)
        fclose(out);
    return 0;
}

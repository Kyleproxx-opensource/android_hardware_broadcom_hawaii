/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Encodes pictures from memory with an encoder of Android, as an app does it:
 *   mcenc <component> <width> <height> <frames.yuv> <file.264> [bits/s] [semiplanar] [change]
 * With "change", the bit rate is halved and a key picture asked for after half of the pictures.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

#include <binder/ProcessState.h>
#include <gui/Surface.h>
#include <media/ICrypto.h>
#include <media/stagefright/MediaCodec.h>
#include <media/stagefright/foundation/ABuffer.h>
#include <media/stagefright/foundation/ALooper.h>
#include <media/stagefright/foundation/AMessage.h>

using namespace android;

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr, "mcenc <component> <width> <height> <frames.yuv> <file.264> [bits/s] "
                "[semiplanar] [change]\n");
        return 2;
    }
    const int width = atoi(argv[2]), height = atoi(argv[3]);
    const int bitrate = argc > 6 ? atoi(argv[6]) : 2000000;
    const bool semi = argc > 7 && atoi(argv[7]), change = argc > 8 && atoi(argv[8]);
    FILE *in = fopen(argv[4], "rb"), *out = fopen(argv[5], "wb");
    if (!in || !out) {
        perror("open");
        return 1;
    }
    const size_t luma = width * height, size = luma * 3 / 2;
    fseek(in, 0, SEEK_END);
    const int total = ftell(in) / size;
    rewind(in);

    ProcessState::self()->startThreadPool();
    sp<ALooper> looper = new ALooper;
    looper->start();
    sp<MediaCodec> codec = MediaCodec::CreateByComponentName(looper, argv[1]);
    if (codec == NULL) {
        fprintf(stderr, "no %s\n", argv[1]);
        return 1;
    }
    sp<AMessage> format = new AMessage;
    format->setString("mime", "video/avc");
    format->setInt32("width", width);
    format->setInt32("height", height);
    format->setInt32("color-format", semi ? 21 : 19);
    format->setInt32("bitrate", bitrate);
    format->setFloat("frame-rate", 30);
    format->setInt32("i-frame-interval", 1);
    status_t err = codec->configure(format, NULL, NULL, MediaCodec::CONFIGURE_FLAG_ENCODE);
    if (err == OK)
        err = codec->start();
    Vector<sp<ABuffer> > inputs, outputs;
    if (err != OK || codec->getInputBuffers(&inputs) != OK ||
            codec->getOutputBuffers(&outputs) != OK) {
        fprintf(stderr, "cannot start: %d\n", err);
        return 1;
    }

    std::vector<uint8_t> frame(size);
    int fed = 0, got = 0;
    int64_t lastTime = -1;
    bool sentEnd = false;
    size_t bytes[2] = { 0, 0 };
    for (;;) {
        size_t index, offset, length;
        int64_t time;
        uint32_t flags;
        if (!sentEnd && codec->dequeueInputBuffer(&index, 0) == OK) {
            const bool more = fread(&frame[0], 1, size, in) == size;
            if (more) {
                uint8_t *p = inputs[index]->base();
                memcpy(p, &frame[0], semi ? luma : size);
                for (size_t i = 0; semi && i < luma / 4; ++i) {
                    p[luma + 2 * i] = frame[luma + i];
                    p[luma + 2 * i + 1] = frame[luma * 5 / 4 + i];
                }
                if (change && fed == total / 2) {
                    sp<AMessage> m = new AMessage;
                    m->setInt32("video-bitrate", bitrate / 2);
                    m->setInt32("request-sync", 0);
                    codec->setParameters(m);
                }
            }
            codec->queueInputBuffer(index, 0, more ? size : 0, fed * 1000000LL / 30,
                                    more ? 0 : MediaCodec::BUFFER_FLAG_EOS);
            fed += more;
            sentEnd = !more;
        }
        err = codec->dequeueOutputBuffer(&index, &offset, &length, &time, &flags, 5000);
        if (err == INFO_OUTPUT_BUFFERS_CHANGED) {
            codec->getOutputBuffers(&outputs);
            continue;
        }
        if (err == -EAGAIN || err == INFO_FORMAT_CHANGED)
            continue;
        if (err != OK) {
            fprintf(stderr, "error %d\n", err);
            return 1;
        }
        fwrite(outputs[index]->base() + offset, 1, length, out);
        if (length && !(flags & MediaCodec::BUFFER_FLAG_CODECCONFIG)) {
            if (time <= lastTime)
                fprintf(stderr, "picture %d: wrong time\n", got);
            lastTime = time;
            if (flags & MediaCodec::BUFFER_FLAG_SYNCFRAME)
                fprintf(stderr, "key %d  ", got);
            bytes[got >= total / 2] += length;
            ++got;
        }
        codec->releaseOutputBuffer(index);
        if (flags & MediaCodec::BUFFER_FLAG_EOS)
            break;
    }
    codec->stop();
    codec->release();
    fclose(out);
    fprintf(stderr, "\n%d in, %d out, bits/s %.0f, then %.0f\n", fed, got,
            bytes[0] * 8 * 30. / (total / 2), bytes[1] * 8 * 30. / (total - total / 2));
    return 0;
}

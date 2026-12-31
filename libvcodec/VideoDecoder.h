/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * What the decoders have in common for those who use them.
 */
#ifndef HAWAII_VIDEO_DECODER_H
#define HAWAII_VIDEO_DECODER_H

#include <memory>

#include "../gralloc/uip.h"

/* memory of one picture: NV12 in columns of 128 bytes (LAYOUT_STRIPE128 of libuip), and
 * its motion vectors if it has any */
struct HwPicture {
    ion_buffer *yuv;
    ion_buffer *motion;
};

struct VideoFrame {
    std::shared_ptr<HwPicture> pic;     /* free for reuse once nobody has it any more */
    unsigned stride;                    /* lines from one column to the next */
    unsigned lumaSize;                  /* bytes from luma to chroma */
    unsigned width, height;             /* whole macroblocks */
    unsigned cropLeft, cropTop, cropWidth, cropHeight;
    bool monochrome;
    int64_t time;
};

class VideoDecoder {
public:
    virtual ~VideoDecoder() {}

    virtual bool init(const char *firmware) = 0;

    /* any number of whole units with their start codes */
    virtual void data(const uint8_t *data, size_t size, int64_t time) = 0;
    /* all of a picture was given */
    virtual void endPicture() = 0;
    /* gives out all pictures that are left */
    virtual void drain() = 0;
    /* forgets everything but the parameters of the stream */
    virtual void flush() = 0;

    /* in display order; the hardware may still be working on them */
    virtual bool getFrame(VideoFrame *frame) = 0;
    virtual void wait() = 0;
    /* for others to wait for */
    virtual mm_context *context() const = 0;
    virtual unsigned errors() const = 0;
    /* the stream needs something that the hardware or this code can't do */
    virtual bool unsupported() const = 0;
};

#endif

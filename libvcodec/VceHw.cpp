/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "vcehw"

#include "VceHw.h"

#include <stdio.h>

#include <mutex>

#include <cutils/log.h>

#include "../libuip/formats.h"

/* ---- memory ---- */

void ionDrop(ion_buffer **buf)
{
    if (*buf)
        ion_free_buffer(*buf);
    *buf = NULL;
}

bool ionReserve(ion_buffer **buf, uint32_t size, uint32_t flags)
{
    if (*buf && (*buf)->size >= size)
        return true;
    ionDrop(buf);
    *buf = ion_alloc_buffer(ALIGN_UP(size, 4096u), 0, 0, ION_CODEC | flags);
    return *buf;
}

bool loadFirmware(const char *path, size_t size, std::vector<uint32_t> *out)
{
    out->resize(size / 4);
    FILE *f = fopen(path, "re");
    if (!f) {
        ALOGE("cannot open %s", path);
        return false;
    }
    const size_t got = fread(&(*out)[0], 4, out->size(), f);
    const bool whole = got == out->size() && fgetc(f) == EOF;
    fclose(f);
    if (!whole)
        ALOGE("%s has the wrong size", path);
    return whole;
}

static void freePicture(HwPicture *pic)
{
    ionDrop(&pic->yuv);
    ionDrop(&pic->motion);
    delete pic;
}

struct PictureMemory::Pool {
    std::mutex lock;
    std::vector<HwPicture *> pics;

    ~Pool() {
        for (HwPicture *p : pics)
            freePicture(p);
    }
};

void PictureMemory::configure(unsigned width, unsigned height, unsigned motionSize)
{
    const unsigned lines = height * 16, columns = (width * 16 + 127) / 128;
    mLuma = stripeLuma(128, lines);
    mStripe = stripeSize(128, lines);
    mSize = columns * mStripe;
    if (lines > 1344) {
        /* what libuip expects for tall pictures: the luma of all columns, then their chroma */
        mStripe = mLuma | 4096;
        mLuma = mStripe * columns;
        mSize = mLuma * 2;
    }
    mMotionSize = motionSize;
    mFree = std::make_shared<Pool>();
}

std::shared_ptr<HwPicture> PictureMemory::get()
{
    HwPicture *pic = NULL;
    {
        std::lock_guard<std::mutex> l(mFree->lock);
        if (!mFree->pics.empty()) {
            pic = mFree->pics.back();
            mFree->pics.pop_back();
        }
    }
    if (!pic) {
        pic = new HwPicture();
        /* the cache of the chip sees one window of 256 MB */
        if (!ionReserve(&pic->yuv, mSize, ION_FLAG_256M) ||
                (mMotionSize && !ionReserve(&pic->motion, mMotionSize))) {
            freePicture(pic);
            return std::shared_ptr<HwPicture>();
        }
    }
    std::weak_ptr<Pool> home = mFree;
    return std::shared_ptr<HwPicture>(pic, [home](HwPicture *p) {
        std::shared_ptr<Pool> pool = home.lock();
        if (pool) {
            std::lock_guard<std::mutex> l(pool->lock);
            pool->pics.push_back(p);
        } else {
            freePicture(p);
        }
    });
}

/* ---- jobs ---- */

void VceJob::write(uint32_t reg, uint32_t value)
{
    mRegs.push_back(reg | 1u << 31);
    mRegs.push_back(value);
}

void VceJob::read(uint32_t reg)
{
    mRegs.push_back(reg);
    mRegs.push_back(0);
}

void VceJob::resetStream()
{
    write(SINT_STRM_STAT, 0x10300);
    read(SINT_STRM_STAT);
}

void VceJob::openPicture(uint32_t ctl)
{
    read(SDPARAM);
    write(SDPARAM, 0x10000000);
    write(MAINCTL, ctl);
    write(VCCNTL, 0);
    write(VCCNTLFME, 0x700);
    write(VCCACHECTL, 0);
    write(VCCACHESETUP, 0x12);
    read(MAINCTL);
    write(MAINCTL, 1);
    write(SINT_CTL, 1u << 13);
    write(SINT_VEC_MBTYPE, 0);
    write(SINT_DIRCTX_WR, 0);
    write(SINT_STRM_STAT, 0x100);
    write(SINT_CTL_AUX, 0);
    write(SINT_VEC_REFPIC, 0);
}

void VceJob::setPicture(unsigned number, const PictureMemory &memory, const HwPicture &pic)
{
    write(SDSTRIPE + number / 8 * 4, memory.stripeFormat());
    write(SDPICTBASE + number * 8, pic.yuv->phys);
    write(SDPICTBASE + number * 8 + 4, pic.yuv->phys + memory.lumaSize());
}

/* the kernel loads as much of a program by DMA, and copies the rest from the message */
#define VCE_DMA_LIMIT   0x2000

bool VceJob::submit(mm_context *mm, VceLaunch *launch, const void *code)
{
    const size_t head = sizeof(*launch) / 4;
    launch->registerSize = (mRegs.size() + 1) * 4;
    std::vector<uint32_t> msg(head + 1 + mRegs.size());
    *(VceLaunch *)&msg[0] = *launch;
    msg[head] = mRegs.size() / 2;
    std::copy(mRegs.begin(), mRegs.end(), msg.begin() + head + 1);
    if (launch->codeSize > VCE_DMA_LIMIT) {
        const uint32_t *words = (const uint32_t *)code;
        msg.insert(msg.end(), words + VCE_DMA_LIMIT / 4, words + launch->codeSize / 4);
    }
    return mm_write(mm, NULL, NULL, 0, H264_VCE_DEC_SLICE_JOB, msg.size() * 4, &msg[0]) >= 0;
}

void vceEndPicture(mm_context *mm)
{
    uint32_t dummy = 0;
    mm_write(mm, NULL, NULL, 0, H264_VCE_RESET_JOB, sizeof(dummy), &dummy);
}

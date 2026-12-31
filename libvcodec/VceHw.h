/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Memory and jobs for the VCE, the small vector processor of the video codec block.
 */
#ifndef HAWAII_VCE_HW_H
#define HAWAII_VCE_HW_H

#include <vector>

#include "VideoDecoder.h"

/* include/linux/broadcom/mm_fw_usr_ifc.h */
#define MM_H264                 3
#define MM_JOB_STATUS_SUCCESS   8
#define H264_VCE_DEC_SLICE_JOB  0x67030003
#define H264_VCE_RESET_JOB      0x67030004

/* registers; names from the kernel's mach/rdb/brcm_rdb_h264.h */
#define MAINCTL         0x000100
#define FRAMESIZE       0x000104
#define STATUS          0x000110
#define DBLK_OUT        0x000724
#define DBLK_OFFSET     0x000730
#define SINT_DMA_ADDR   0x000c00
#define SINT_DMA_LEN    0x000c04
#define SINT_DMA_BASE   0x000c08
#define SINT_DMA_END    0x000c0c
#define SINT_STRM_POS   0x000c10
#define SINT_STRM_STAT  0x000c14
#define SINT_STRM_BITS  0x000c1c
#define SINT_GET_SYMB   0x000c20
#define SINT_VEC_MBTYPE 0x000c30
#define SINT_VEC_REFPIC 0x000c64
#define SINT_CTL_AUX    0x000c74
#define SINT_CTL        0x000c80
#define SINT_TOP_BASE   0x000c90
#define SINT_DIRCTX_WR  0x000c94
#define SINT_CTX_INIT   0x000cb0
#define SINT_REF_MAP    0x000cc0
#define SDPARAM         0x040804
#define SDSTRIPE        0x040900    /* 4 bytes per 8 pictures */
#define SDPICTBASE      0x040c00    /* luma and chroma address per picture */
#define VCCNTL          0x4408b0
#define VCCNTLFME       0x4408c4
#define VCCACHECTL      0x4408cc
#define VCCACHESETUP    0x4408d8

#define CUR_PICTURE     16          /* its number among the picture addresses */

/* struct vce_launch_info_t of the kernel */
struct VceLaunch {
    uint32_t dataSize, data;
    uint32_t codeSize, code;
    uint32_t start, final;
    uint32_t endCode, stopReason;
    uint32_t registerSize;      /* of the register list behind this */
    uint32_t dataOut;           /* the data is written here in the end */
    uint32_t regs[64];
    uint32_t regMask[2];
};
static_assert(sizeof(VceLaunch) == 0x130, "VceLaunch");

/* not cached: written once by the CPU, or not at all */
#define ION_CODEC   (ION_FLAG_HEAP_SELECT | ION_FLAG_USER_MAP | ION_FLAG_WRITECOMBINE)

void ionDrop(ion_buffer **buf);
/* makes it larger if it is too small; the content is lost then */
bool ionReserve(ion_buffer **buf, uint32_t size, uint32_t flags = 0);

/* reads a file that must have exactly this size, which is a multiple of 4 */
bool loadFirmware(const char *path, size_t size, std::vector<uint32_t> *out);

/* gives out pictures of one size, and takes them back when nobody uses them any more */
class PictureMemory {
public:
    PictureMemory() : mLuma(0), mStripe(0), mSize(0), mMotionSize(0) {}

    /* in macroblocks; what is still in use goes when it comes back */
    void configure(unsigned width, unsigned height, unsigned motionSize);
    std::shared_ptr<HwPicture> get();

    unsigned stride() const { return mStripe / 128; }       /* lines per column */
    unsigned lumaSize() const { return mLuma; }             /* from luma to chroma */
    uint32_t stripeFormat() const { return stride() << 16 | stride() << 2 | 1; }

private:
    struct Pool;
    unsigned mLuma, mStripe, mSize, mMotionSize;
    std::shared_ptr<Pool> mFree;
};

/* the registers to write before the VCE starts, and what is to be known about its program */
class VceJob {
public:
    void clear() { mRegs.clear(); }
    void write(uint32_t reg, uint32_t value);
    /* the kernel waits for some bits when it reads them after certain writes */
    void read(uint32_t reg);
    void resetStream();
    /* the part of a new picture that is the same for all codecs */
    void openPicture(uint32_t ctl);
    void setPicture(unsigned number, const PictureMemory &memory, const HwPicture &pic);

    /* Adds the register list to launch. The code must be given again, for only its first part is
     * loaded from the address in launch. */
    bool submit(mm_context *mm, VceLaunch *launch, const void *code);

private:
    std::vector<uint32_t> mRegs;
};

/* after the last job of a picture */
void vceEndPicture(mm_context *mm);

#endif

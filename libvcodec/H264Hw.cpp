/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which registers are written, in which order, and the layout of the program's data were
 * recovered from what the vendor's decoder does, for interoperability.
 */
#define LOG_TAG "h264dec"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <cutils/log.h>

#include "../libuip/formats.h"
#include "H264Hw.h"
#include "H264CabacInit.h"

/* include/linux/broadcom/mm_fw_usr_ifc.h */
#define MM_H264                 3
#define MM_JOB_STATUS_SUCCESS   8
#define H264_CABAC_DEC_JOB      0x67020002
#define H264_VCE_DEC_SLICE_JOB  0x67030003
#define H264_VCE_RESET_JOB      0x67030004

struct CabacJob {
    uint32_t highestContext;
    uint32_t readContext;       /* 16 byte aligned */
    uint32_t writeContext;      /* 2 KB aligned */
    uint32_t commands;
    uint32_t log2CommandSize;
    uint32_t upstripe;
    uint32_t commandCount;
    uint32_t endian;
};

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

/* the program */
#define VCE_DATA_SIZE   1472
#define VCE_CODE_SIZE   7252
#define VCE_START       0xf48
#define VCE_END         0xc0000007

/* registers; names from the kernel's mach/rdb/brcm_rdb_h264.h */
#define MAINCTL         0x000100
#define FRAMESIZE       0x000104
#define STATUS          0x000110
#define WPRD_CTL        0x000340
#define SCALING_4X4     0x000400
#define SCALING_8X8     0x000500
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
#define SINT_QP         0x000c8c
#define SINT_TOP_BASE   0x000c90
#define SINT_DIRCTX_WR  0x000c94
#define SINT_CTX_INIT   0x000cb0
#define SINT_REF_MAP    0x000cc0
#define WEIGHTS         0x003000
#define SDPARAM         0x040804
#define SDSTRIPE        0x040900    /* 4 bytes per 8 pictures */
#define SDPICTBASE      0x040c00    /* luma and chroma address per picture */
#define VCCNTL          0x4408b0
#define VCCNTLFME       0x4408c4
#define VCCACHECTL      0x4408cc
#define VCCACHESETUP    0x4408d8

#define CUR_PICTURE     16          /* its number among the picture addresses */

/* SINT_CTL, and the program's idea of a slice */
#define CTL_B           (0u << 0)
#define CTL_I           (1u << 2)
#define CTL_P           (1u << 3)
#define CTL_TYPE        0xfu
#define CTL_CAVLC       (1u << 4)
#define CTL_FIELD       (1u << 5)
#define CTL_TOP_FIELD   (1u << 6)
#define CTL_MBAFF       (1u << 7)
#define CTL_DEBLOCK     (1u << 8)
#define CTL_DEBLOCK_ALL (1u << 9)   /* over slice borders too */
#define CTL_SPATIAL     (1u << 10)
#define CTL_DIRECT_8X8  (1u << 11)
#define CTL_CONSTRAINED (1u << 12)
#define CTL_FIRST       (1u << 13)
#define CTL_REFS0(n)    ((n) < 3 ? (n) << 14 : 0u)
#define CTL_REFS1(n)    ((n) < 3 ? (n) << 16 : 0u)
#define CTL_WEIGHTS     (1u << 20)
#define CTL_IMPLICIT    (3u << 20)
#define CTL_COL_BOTTOM  (1u << 22)
#define CTL_COL_LONG    (1u << 24)
#define CTL_MONOCHROME  (1u << 25)
#define CTL_8X8         (1u << 26)
#define CTL_SCALING     (1u << 29)

/* the CABAC unit's memory; it has several channels, 0 is only used to select H.264 */
#define CABAC_WRITE_CTX     0x00000     /* 2 KB per channel */
#define CABAC_COMMANDS      0x20000
#define CABAC_READ_CTX      0x20400     /* 16 bytes per channel */
#define CABAC_DUMMY         0x20800
#define CABAC_UPSTRIPE      0x21000
#define CABAC_TABLES        0x25000
#define CABAC_MEM_SIZE      0x27000
#define CABAC_CHANNEL       1

#define TOP_CONTEXT_SIZE    0x8000

/* not cached: written once by the CPU, or not at all */
#define ION_CODEC   (ION_FLAG_HEAP_SELECT | ION_FLAG_USER_MAP | ION_FLAG_WRITECOMBINE)

static void drop(ion_buffer **buf)
{
    if (*buf)
        ion_free_buffer(*buf);
    *buf = NULL;
}

static bool reserve(ion_buffer **buf, uint32_t size)
{
    if (*buf && (*buf)->size >= size)
        return true;
    drop(buf);
    *buf = ion_alloc_buffer(ALIGN_UP(size, 4096u), 0, 0, ION_CODEC);
    return *buf;
}

/* ---- set up ---- */

H264Hw::H264Hw() :
    mVce(NULL), mCabac(NULL), mTopContext(NULL), mCabacMem(NULL), mJobs(), mJob(0),
    mMbWidth(0), mMbHeight(0), mLuma(0), mStripe(0), mColumns(0), mPictureSize(0), mMotionSize(0),
    mCur(NULL), mCurReference(false), mRefs(), mSlices(0), mConcealRef(0), mFlushFirst(false),
    mFailed(0)
{
}

H264Hw::~H264Hw()
{
    if (mVce)
        mm_close(mVce);
    if (mCabac)
        mm_close(mCabac);
    for (Job &j : mJobs) {
        drop(&j.program);
        drop(&j.stream);
        drop(&j.bins);
    }
    drop(&mTopContext);
    drop(&mCabacMem);
}

/* status is one of the kernel's mm_job_status_e */
void H264Hw::jobDone(void *cookie, uint32_t status, uint32_t id, void *)
{
    if (status == MM_JOB_STATUS_SUCCESS)
        return;
    ALOGE("job 0x%08x ended with status %u", id, status);
    ++((H264Hw *)cookie)->mFailed;
}

bool H264Hw::init(const char *path)
{
    mFirmware.resize((VCE_DATA_SIZE + VCE_CODE_SIZE) / 4);
    FILE *f = fopen(path, "re");
    if (!f) {
        ALOGE("cannot open %s", path);
        return false;
    }
    size_t got = fread(&mFirmware[0], 4, mFirmware.size(), f);
    bool whole = got == mFirmware.size() && fgetc(f) == EOF;
    fclose(f);
    if (!whole) {
        ALOGE("%s has the wrong size", path);
        return false;
    }

    mVce = mm_open(MM_H264, jobDone, this);
    mCabac = mm_open(MM_H264, jobDone, this);
    if (!mVce || !mCabac) {
        ALOGE("the video hardware is not there");
        return false;
    }
    if (!reserve(&mTopContext, TOP_CONTEXT_SIZE) || !reserve(&mCabacMem, CABAC_MEM_SIZE))
        return false;
    memset(mTopContext->virt, 0, TOP_CONTEXT_SIZE);
    memset(mCabacMem->virt, 0, CABAC_MEM_SIZE);
    for (int i = 0; i < 4; ++i)
        memcpy(mCabacMem->virt + CABAC_TABLES + i * 0x400, kCabacInit[i], sizeof(kCabacInit[i]));

    for (Job &j : mJobs) {
        /* data and code, and where the data goes afterwards */
        if (!reserve(&j.program, 0x4000))
            return false;
        memcpy(j.program->virt, &mFirmware[0], VCE_DATA_SIZE + VCE_CODE_SIZE);
    }
    return true;
}

bool H264Hw::configure(const Sps &sps)
{
    wait();
    mMbWidth = sps.mbWidth;
    mMbHeight = sps.mbHeight;
    unsigned height = mMbHeight * 16;
    mLuma = stripeLuma(128, height);
    mStripe = stripeSize(128, height);
    mColumns = (mMbWidth * 16 + 127) / 128;
    mPictureSize = mColumns * mStripe;
    if (height > 1344) {
        /* what libuip expects for tall pictures: the luma of all columns, then their chroma */
        mStripe = mLuma | 4096;
        mLuma = mStripe * mColumns;
        mPictureSize = mLuma * 2;
    }
    /* 80 bytes per macroblock, rows go in pairs */
    mMotionSize = mMbWidth * ((mMbHeight + 1) & ~1) * 0x50;
    return true;
}

HwPicture *H264Hw::allocPicture()
{
    HwPicture *pic = new HwPicture();
    /* the cache of the chip sees one window of 256 MB */
    pic->yuv = ion_alloc_buffer(mPictureSize, 0, 0, ION_CODEC | ION_FLAG_256M);
    pic->motion = ion_alloc_buffer(ALIGN_UP(mMotionSize, 4096u), 0, 0, ION_CODEC);
    if (!pic->yuv || !pic->motion) {
        freePicture(pic);
        return NULL;
    }
    return pic;
}

void H264Hw::freePicture(HwPicture *pic)
{
    drop(&pic->yuv);
    drop(&pic->motion);
    delete pic;
}

/* ---- pictures ---- */

void H264Hw::beginPicture(const HwPicture *cur, const int32_t poc[2], bool reference,
                          const HwRef refs[H264_SLOTS])
{
    mCur = cur;
    mCurPoc[0] = poc[0];
    mCurPoc[1] = poc[1];
    mCurReference = reference;
    memcpy(mRefs, refs, sizeof(mRefs));
    mSlices = 0;
}

void H264Hw::endPicture()
{
    if (!mSlices)
        return;
    uint32_t dummy = 0;
    mm_write(mVce, NULL, NULL, 0, H264_VCE_RESET_JOB, sizeof(dummy), &dummy);
}

void H264Hw::wait()
{
    if (mVce)
        mm_sync(mVce);
}

H264Hw::Job *H264Hw::nextJob()
{
    /* whoever comes round again waits for the jobs before */
    if (mJob == sizeof(mJobs) / sizeof(mJobs[0])) {
        mm_sync(mVce);
        mJob = 0;
    }
    return &mJobs[mJob++];
}

/* ---- registers ---- */

void H264Hw::write(uint32_t reg, uint32_t value)
{
    mRegs.push_back(reg | 1u << 31);
    mRegs.push_back(value);
}

/* the kernel waits for some bits when it reads them after certain writes */
void H264Hw::read(uint32_t reg)
{
    mRegs.push_back(reg);
    mRegs.push_back(0);
}

void H264Hw::resetStream()
{
    write(SINT_STRM_STAT, 0x10300);
    read(SINT_STRM_STAT);
}

static uint32_t stripeFormat(unsigned lines)
{
    return lines << 16 | lines << 2 | 1;
}

void H264Hw::openPicture(const HwSlice &s)
{
    read(SDPARAM);
    write(SDPARAM, 0x10000000);
    write(MAINCTL, 0);
    write(VCCNTL, 0);
    write(VCCNTLFME, 0x700);
    write(VCCACHECTL, 0);
    write(VCCACHESETUP, 0x12);
    read(MAINCTL);
    write(MAINCTL, 1);
    write(SINT_CTL, CTL_FIRST);
    write(SINT_VEC_MBTYPE, 0);
    write(SINT_DIRCTX_WR, 0);
    write(SINT_STRM_STAT, 0x100);
    write(SINT_CTL_AUX, 0);
    write(SINT_VEC_REFPIC, 0);

    write(SDSTRIPE + CUR_PICTURE / 8 * 4, stripeFormat(stride()));
    write(SDPICTBASE + CUR_PICTURE * 8, mCur->yuv->phys);
    write(SDPICTBASE + CUR_PICTURE * 8 + 4, mCur->yuv->phys + mLuma);
    write(FRAMESIZE, mMbWidth << 4 | mMbHeight << 20);
    const int8_t *offset = s.pps->chromaQpOffset;
    uint32_t main = (offset[0] & 0x1f) << 16;
    if (offset[0] != offset[1])
        main |= 1u << 31 | (offset[1] & 0x1f) << 24;
    write(MAINCTL, main);
    write(SINT_VEC_REFPIC, 6);

    if (s.pps->scaling) {
        const uint8_t *lists[2] = { s.pps->lists.m4x4[0], s.pps->lists.m8x8[0] };
        const uint32_t regs[2] = { SCALING_4X4, SCALING_8X8 };
        const size_t sizes[2] = { sizeof(s.pps->lists.m4x4), sizeof(s.pps->lists.m8x8) };
        for (int k = 0; k < 2; ++k) {
            for (size_t i = 0; i < sizes[k]; i += 4) {
                uint32_t v;
                memcpy(&v, lists[k] + i, 4);
                write(regs[k] + i, __builtin_bswap32(v));
            }
        }
    }
}

void H264Hw::setRefs(const HwSlice &s)
{
    uint32_t used = 0;
    for (const auto &list : s.refs)
        for (uint8_t r : list)
            if (r != H264_NO_REF)
                used |= 1u << (r & 0x7f);
    bool window = false;
    for (unsigned i = 0; i < H264_SLOTS; ++i) {
        if (!(used & 1u << i) || !mRefs[i].pic)
            continue;
        uint32_t phys = mRefs[i].pic->yuv->phys;
        write(SDSTRIPE + i / 8 * 4, stripeFormat(stride()));
        if (!window)
            write(VCCACHECTL, phys & 0xf0000000);
        window = true;
        write(SDPICTBASE + i * 8, phys);
        write(SDPICTBASE + i * 8 + 4, phys + mLuma);
    }
}

/* time from one picture to the current one, as the hardware wants it */
static uint32_t distance(int32_t from, int32_t to)
{
    return std::max(-0x4000, std::min(0x3fff, to - from)) & 0x7fff;
}

int32_t H264Hw::curPoc(const SliceHeader &h) const
{
    return h.field ? mCurPoc[h.bottom] : std::min(mCurPoc[0], mCurPoc[1]);
}

void H264Hw::setWeights(const HwSlice &s, uint32_t ctl)
{
    const SliceHeader &h = *s.header;
    if ((ctl & CTL_IMPLICIT) == CTL_IMPLICIT) {
        if (!mSlices) {
            /* (16384 + n / 2) / n, for the scale factors */
            uint32_t half = 0x80;
            for (uint32_t n = 1; n < 128; ++n) {
                uint32_t v = (0x4000 + n / 2) / n;
                if (n & 1)
                    write(WEIGHTS + n / 2 * 4, half << 16 | v);
                half = v;
            }
            int32_t cur = curPoc(h);
            for (unsigned i = 0; i < H264_SLOTS; ++i) {
                const HwRef &r = mRefs[i];
                uint32_t lo = 0, hi = 0;
                if (r.pic && r.longTerm) {
                    lo = 0x80008000;
                    hi = 0x80000000;
                } else if (r.pic) {
                    lo = distance(cur, r.poc[0]) << 16 | distance(cur, r.poc[1]);
                    hi = distance(cur, r.framePoc()) << 16;
                }
                write(WEIGHTS + 0x100 + i * 8, lo);
                write(WEIGHTS + 0x104 + i * 8, hi);
            }
        }
        uint32_t fields = 0;
        if (h.mbaff) {
            int32_t first = std::min(mCurPoc[0], mCurPoc[1]);
            fields = ((mCurPoc[1] - first) & 0xff) << 16 | (mCurPoc[0] - first) << 24;
        }
        write(WPRD_CTL, fields | 0x5512);
        return;
    }
    if (!(ctl & CTL_WEIGHTS)) {
        write(WPRD_CTL, 0);
        return;
    }
    for (int l = 0; l < 2; ++l) {
        for (int i = 0; i < 32; ++i) {
            const Weight &w = h.weights[l][i];
            uint32_t reg = WEIGHTS + (l * 32 + i) * 8;
            write(reg, (w.weight[0] & 0x3ff) << 20 | (w.weight[1] & 0x3ff) << 10 |
                       (w.weight[2] & 0x3ff));
            write(reg + 4, (w.offset[0] & 0x3ff) << 20 | (w.offset[1] & 0x3ff) << 10 |
                           (w.offset[2] & 0x3ff));
        }
    }
    write(WPRD_CTL, h.lumaDenom << 8 | h.chromaDenom << 12 | 1);
}

/* ---- CABAC ---- */

static void command(uint8_t *cmd, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    const uint32_t w[4] = { a, b, c, d };
    uint32_t be[4];
    for (int i = 0; i < 4; ++i)
        be[i] = __builtin_bswap32(w[i]);
    memcpy(cmd, be, sizeof(be));
}

bool H264Hw::unpackCabac(const HwSlice &s, uint32_t ctl, Job *job, uint32_t *length)
{
    const SliceHeader &h = *s.header;
    size_t start = (h.dataBit + 7) / 8;
    if (start >= s.nal->size())
        return false;
    uint32_t bytes = s.nal->size() - start;

    uint32_t mbs = mMbWidth * mMbHeight >> h.field;
    uint32_t size = mbs * 12 + bytes * 2 + std::min(mbs * 5, 0x9600u) + std::min(mbs * 6, 0x9600u);
    size = ALIGN_UP((size * 9 >> 3) + 0x80, 256u);
    if (!reserve(&job->bins, size))
        return false;

    uint8_t *virt = mCabacMem->virt;
    uint32_t phys = mCabacMem->phys;
    uint32_t out = job->bins->phys, stream = job->stream->phys;

    volatile uint32_t *rd = (uint32_t *)(virt + CABAC_READ_CTX);
    volatile uint32_t *wr = (uint32_t *)(virt + CABAC_WRITE_CTX);
    /* the dummy command of channel 0 */
    uint32_t dummy = phys + CABAC_DUMMY;
    virt[CABAC_DUMMY] = virt[CABAC_DUMMY + 1] = virt[CABAC_DUMMY + 2] = virt[CABAC_DUMMY + 3] = 0xff;
    rd[0] = __builtin_bswap32(dummy);
    rd[1] = __builtin_bswap32(dummy + 0x7f);
    rd[2] = rd[3] = 0;
    wr[0] = wr[6] = __builtin_bswap32(dummy + 0x80);
    wr[1] = __builtin_bswap32(dummy + 0xff);
    wr[2] = wr[3] = wr[4] = 0;
    wr[5] = __builtin_bswap32(0x1ff);
    /* ours: from the stream buffer to the bins */
    rd += CABAC_CHANNEL * 4;
    wr += CABAC_CHANNEL * 0x200;
    rd[0] = __builtin_bswap32(stream);
    rd[1] = __builtin_bswap32(stream + job->stream->size - 1);
    rd[2] = rd[3] = 0;
    wr[0] = wr[6] = __builtin_bswap32(out);
    wr[1] = __builtin_bswap32(out + size - 1);
    wr[2] = wr[3] = wr[4] = wr[5] = wr[7] = 0;

    static const uint32_t kMode[8] = {
        0x030001, 0x0b0001, 0x010001, 0x090001, 0x430001, 0x4b0001, 0x410001, 0x490001,
    };
    uint32_t mode = kMode[!!(ctl & CTL_DIRECT_8X8) | !!(ctl & CTL_MONOCHROME) << 1 |
                          !!(ctl & CTL_8X8) << 2];
    uint32_t table = h.type == SLICE_I ? 0 : h.cabacInitIdc + 1;
    uint32_t x = (h.firstMb % mMbWidth) << h.mbaff, y = h.firstMb / mMbWidth;
    static const uint8_t kField[8] = { 0x0, 0x8, 0x0, 0x4, 0xc, 0x8, 0xc, 0x4 };
    uint32_t place = h.type | kField[(ctl & 0xe0) >> 5] | std::min<uint32_t>(h.refCount[0], 31) << 4 |
                     std::min<uint32_t>(h.refCount[1], 31) << 10 | x << 16 | y << 24;

    uint8_t *cmd = virt + CABAC_COMMANDS;
    command(cmd, dummy, 8, 0, 0x10003);
    command(cmd + 16, phys + CABAC_TABLES + table * 0x400, 0, 0, h.qp << 4 | 2);
    command(cmd + 32, stream + start, bytes * 8, place,
            mode | mMbWidth << 24 | CABAC_CHANNEL << 4 | CABAC_CHANNEL << 10);

    CabacJob j = { 459, phys + CABAC_READ_CTX, phys + CABAC_WRITE_CTX, phys + CABAC_COMMANDS,
                   10, phys + CABAC_UPSTRIPE, 3, 2 };
    if (mm_write(mCabac, NULL, NULL, 0, H264_CABAC_DEC_JOB, sizeof(j), &j) < 0)
        return false;
    mm_sync(mCabac);

    /* the top bits of the address are not to be relied on */
    uint32_t segments = __builtin_bswap32(wr[4]), end = __builtin_bswap32(wr[7]);
    end = (end & 0x0fffffff) | (out & 0xf0000000);
    if (end <= out)
        end += 0x10000000;
    if (segments != 1 || end - out > size) {
        ALOGE("CABAC failed: %u segments, 0x%08x to 0x%08x", segments, out, end);
        return false;
    }
    *length = end - out;
    return true;
}

/* ---- slices ---- */

/* how far between two references a picture is, in 1/256 (8.4.1.2.3) */
static uint16_t distScale(int32_t cur, int32_t ref0, int32_t ref1)
{
    int32_t tb = std::max(-128, std::min(127, cur - ref0));
    int32_t td = std::max(-128, std::min(127, ref1 - ref0));
    if (!td)
        return 0x100;
    int32_t tx = (16384 + abs(td / 2)) / td;
    return std::max(-1024, std::min(1023, (tb * tx + 32) >> 6));
}

void H264Hw::fillProgramData(const HwSlice &s, uint32_t ctl, uint32_t length, uint32_t *data)
{
    const SliceHeader &h = *s.header;
    uint32_t *io = data + 0xe0 / 4, *in = data + 0x108 / 4;
    uint32_t first = h.firstMb << h.mbaff, end = s.endMb << h.mbaff;
    uint32_t x = h.firstMb % mMbWidth, y = h.firstMb / mMbWidth << h.mbaff;

    io[0] = (ctl & CTL_TYPE) | (h.mbaff ? 2 : 0);
    io[1] = x;
    io[2] = y;
    io[3] = 0;
    io[4] = 0;
    if (ctl & CTL_DEBLOCK)
        io[4] = !(ctl & CTL_DEBLOCK_ALL) ? 2 : 2 | (x ? 8 : 0) | (y ? 4 : 0);
    if (ctl & CTL_MONOCHROME)
        io[4] |= 0x40;
    io[5] = 0;
    io[6] = 0xffffffff;
    io[7] = first;
    io[8] = io[9] = 0;

    in[0] = in[1] = mMbWidth - 1;
    in[2] = end - first;
    if (ctl & CTL_I) {
        in[3] = in[4] = 0;
        in[5] = 0x19;
    } else if (ctl & CTL_P) {
        in[3] = 5;
        in[4] = 3;
        in[5] = 0x1e;
    } else {
        in[3] = 0x17;
        in[4] = 0x16;
        in[5] = 0x30;
    }
    in[6] = ctl & CTL_COL_LONG ? 0x300 : 0x200;
    in[7] = (ctl & 0xf0) >> 5;
    in[8] = 0xffffffff;
    in[9] = ctl & CTL_CONSTRAINED ? 0xffff : 0x2222;
    in[10] = ctl & CTL_DEBLOCK ? 0xe : 0;
    in[11] = ctl & CTL_DEBLOCK_ALL ? 0xe : ctl & CTL_DEBLOCK ? 10 : 0;
    if (ctl & CTL_MONOCHROME) {
        in[10] |= 0x40;
        in[11] |= 0x40;
    }
    if (ctl & CTL_CAVLC) {
        in[12] = in[13] = 0x1000;
    } else {
        in[12] = 0x4603;
        in[13] = ctl & CTL_I ? 0x4000 : ctl & CTL_P ? 0x4100 : 0x4200;
    }
    in[14] = in[15] = 0;
    in[16] = length;

    /*
     * Motion vectors to write, and those of the first reference of list 1 to read. The two rows
     * of a pair, or the two fields, alternate. Frames need the address of the next odd row too.
     */
    uint32_t step = ctl & CTL_DIRECT_8X8 ? 0x28 : 0x50;
    uint32_t pair = step * 2 * (mMbWidth * (h.field ? y : y / 2) + x);
    uint32_t other = step * mMbWidth * (y + (y & 1));
    bool frame = !h.field && !h.mbaff;
    memset(&in[17], 0, 6 * sizeof(*in));
    if (mCurReference) {
        uint32_t base = mCur->motion->phys;
        in[17] = base + pair + ((h.field ? h.bottom : y & 1) ? step : 0);
        if (frame)
            in[18] = base + other + (y & 1 ? 0 : step);
        in[19] = h.mbaff ? step : step * 2;
    }
    const HwRef *col = h.type == SLICE_B ? &mRefs[s.refs[1][0] & 0x7f] : NULL;
    if (col && col->pic) {
        uint32_t base = col->pic->motion->phys;
        in[20] = base + pair;
        if (frame)
            in[21] = base + other;
        in[22] = step * 2;
    }
    in[23] = h.type == SLICE_I ? 0 : (int8_t)s.refs[1][0];
    in[24] = in[25] = 0;
    in[26] = ctl;
    if (!mSlices)
        mConcealRef = ctl & CTL_I ? 0xffffffff : s.refs[0][0] & 0x7f;
    in[27] = (ctl & CTL_I ? 1 : 0) | (s.last ? 2 : 0);
    in[28] = mConcealRef;
    in[29] = in[30] = first;
    in[31] = end;
    in[32] = mTopContext->phys;
    in[33] = mSlices + 1;
    in[34] = 0;
    in[35] = mTopContext->phys;
    in[36] = in[21];
    in[37] = in[20];
    in[38] = in[18];
    in[39] = in[17];

    uint8_t *index = (uint8_t *)&data[0x1ac / 4];
    int16_t *scale = (int16_t *)&data[0x230 / 4];
    memset(index, 0, 0x84);
    memset(scale, 0, 0x18c);
    if (h.type != SLICE_I)
        fillDirectIndex(s, index);
    if (col && col->pic)
        fillDirectScale(s, *col, scale);
}

/*
 * Temporal direct prediction: which index in list 0 the picture in a slot has. Per slot for the
 * top field, the bottom field and whatever is of the kind of the current picture. MBAFF frames
 * have a second table for macroblocks of the bottom field.
 */
void H264Hw::fillDirectIndex(const HwSlice &s, uint8_t *index)
{
    const SliceHeader &h = *s.header;
    uint32_t seen = 0;
    for (int i = 0; i < 32; ++i) {
        uint8_t ref = s.refs[0][i];
        if (ref == H264_NO_REF)
            continue;
        unsigned slot = ref & 0x7f;
        bool bottom = h.field && ref & H264_REF_BOTTOM;
        uint32_t bit = 1u << (slot * 2 + bottom);
        if (seen & bit)
            continue;
        seen |= bit;
        uint8_t *at = index + slot * 4;
        if (h.mbaff) {
            at[0] = at[2] = i * 2;
            at[1] = i * 2 + 1;
            at[0x41] = i * 2 + 1;
            at[0x42] = at[0x43] = i * 2;
        } else if (h.field) {
            at[bottom] = i;
            if (bottom == h.bottom)
                at[2] = i;
        } else {
            at[0] = at[1] = at[2] = i;
        }
    }
}

/* And how far away it is, the same way. MBAFF: for top field, bottom field and frame blocks. */
void H264Hw::fillDirectScale(const HwSlice &s, const HwRef &col, int16_t *scale)
{
    const SliceHeader &h = *s.header;
    for (int table = 0; table < (h.mbaff ? 3 : 1); ++table, scale += 0x84 / 2) {
        bool frame = h.mbaff ? table == 2 : !h.field, bottom = h.mbaff ? table == 1 : h.bottom;
        int32_t cur, to;
        if (frame) {
            cur = std::min(mCurPoc[0], mCurPoc[1]);
            to = col.framePoc();
        } else {
            cur = mCurPoc[bottom];
            to = col.poc[h.mbaff ? bottom : !!(s.refs[1][0] & H264_REF_BOTTOM)];
        }
        for (int i = 0; i < H264_SLOTS; ++i) {
            const HwRef &r = mRefs[i];
            if (!r.pic)
                continue;
            for (int k = 0; k < 3; ++k) {
                int32_t from = frame ? r.framePoc() : r.poc[k == 2 ? bottom : k];
                scale[i * 4 + k] = r.longTerm ? 0x100 : distScale(cur, from, to);
            }
        }
        uint8_t first = s.refs[0][0];
        const HwRef &r = mRefs[first & 0x7f];
        int32_t from = h.field ? r.poc[!!(first & H264_REF_BOTTOM)] : r.framePoc();
        scale[H264_SLOTS * 4] = r.longTerm ? 0x100 : distScale(cur, from, to);
    }
}

bool H264Hw::decode(const HwSlice &s)
{
    const SliceHeader &h = *s.header;
    const HwRef *col = h.type == SLICE_B ? &mRefs[s.refs[1][0] & 0x7f] : NULL;

    uint32_t ctl = h.type == SLICE_I ? CTL_I : h.type == SLICE_P ? CTL_P : CTL_B;
    if (!s.pps->cabac)
        ctl |= CTL_CAVLC;
    if (h.field)
        ctl |= CTL_FIELD | (h.bottom ? 0 : CTL_TOP_FIELD);
    if (h.mbaff)
        ctl |= CTL_MBAFF;
    if (h.deblocking != 1)
        ctl |= CTL_DEBLOCK | (h.deblocking ? 0 : CTL_DEBLOCK_ALL);
    if (h.directSpatial)
        ctl |= CTL_SPATIAL;
    if (s.sps->direct8x8)
        ctl |= CTL_DIRECT_8X8;
    if (s.pps->constrainedIntra)
        ctl |= CTL_CONSTRAINED;
    if (h.type != SLICE_I)
        ctl |= CTL_REFS0((uint32_t)h.refCount[0]) | CTL_REFS1((uint32_t)h.refCount[1]);
    if (h.explicitWeights)
        ctl |= CTL_WEIGHTS;
    else if (h.type == SLICE_B && s.pps->weightedBipred == 2)
        ctl |= CTL_IMPLICIT;
    if (col && col->pic) {
        if (col->longTerm)
            ctl |= CTL_COL_LONG;
        /* which field of it: the nearer one for a frame, that of the block for MBAFF frames */
        int32_t cur = curPoc(h);
        if (h.field ? col->mbaff && h.bottom :
                      abs(col->poc[0] - cur) >= abs(col->poc[1] - cur))
            ctl |= CTL_COL_BOTTOM;
    }
    if (!s.sps->chromaFormat)
        ctl |= CTL_MONOCHROME;
    if (s.pps->transform8x8)
        ctl |= CTL_8X8;
    if (s.pps->scaling)
        ctl |= CTL_SCALING;
    if (!mSlices)
        ctl |= CTL_FIRST;

    Job *job = nextJob();
    if (!reserve(&job->stream, s.nal->size() + 256))
        return false;
    memcpy(job->stream->virt, &(*s.nal)[0], s.nal->size());
    memset(job->stream->virt + s.nal->size(), 0, 64);

    uint32_t begin, addr, length, bit = 0;
    if (ctl & CTL_CAVLC) {
        begin = job->stream->phys;
        addr = begin + h.dataBit / 32 * 4;
        bit = h.dataBit & 31;
        length = s.nal->size() - h.dataBit / 32 * 4;
    } else {
        if (!unpackCabac(s, ctl, job, &length))
            return false;
        begin = addr = job->bins->phys;
    }
    uint32_t limit = begin + (ctl & CTL_CAVLC ? job->stream : job->bins)->size - 1;

    mRegs.clear();
    if (mFlushFirst) {
        write(SINT_STRM_STAT, 0x20000);
        read(SINT_STRM_STAT);
        read(SINT_STRM_POS);
        resetStream();
    }
    if (!mSlices) {
        openPicture(s);
        resetStream();
    }
    if (h.type != SLICE_I)
        setRefs(s);
    resetStream();
    resetStream();
    write(SINT_DMA_BASE, begin);
    write(SINT_DMA_END, limit);
    resetStream();
    write(SINT_DMA_ADDR, addr);
    write(SINT_DMA_LEN, length);
    if (ctl & CTL_CAVLC) {
        write(SINT_GET_SYMB, bit);
        read(SINT_GET_SYMB);
    } else {
        read(SINT_STRM_BITS);
        read(SINT_STRM_STAT);
        read(SINT_STRM_BITS);
    }
    read(STATUS);
    write(DBLK_OUT, 0x10);
    write(DBLK_OFFSET, (h.betaOffset & 0x7f) << 9 | (h.alphaOffset & 0x7f) << 1);
    if (h.type != SLICE_I) {
        for (int pass = 0; pass < 2; ++pass) {
            read(SINT_VEC_REFPIC);
            write(SINT_VEC_REFPIC, pass ? 6 : 7);
            for (int i = 0; i < 64; i += 4) {
                uint32_t v;
                memcpy(&v, &s.refs[i / 32][i % 32], 4);
                write(SINT_REF_MAP + i, v);
            }
        }
    }
    setWeights(s, ctl);
    write(SINT_QP, h.qp);
    write(SINT_STRM_STAT, 0x300);
    write(SINT_TOP_BASE, mTopContext->phys);
    uint32_t x = h.firstMb % mMbWidth, y = h.firstMb / mMbWidth << h.mbaff;
    write(SINT_CTX_INIT, (h.mbaff ? (mMbWidth - 1) * 0x20000 + 0x1010000 : (mMbWidth - 1) << 16) |
                         x | y << 8);
    /* MBAFF frames start with a top field, if with any */
    uint32_t run = (ctl & ~CTL_TYPE) | (h.mbaff ? CTL_TOP_FIELD : 0);
    write(SINT_CTL, run | CTL_FIRST);
    read(SINT_STRM_STAT);

    uint32_t *data = (uint32_t *)job->program->virt;
    memcpy(data, &mFirmware[0], VCE_DATA_SIZE);
    fillProgramData(s, ctl, length, data);

    std::vector<uint32_t> msg(sizeof(VceLaunch) / 4 + 1 + mRegs.size());
    VceLaunch *launch = (VceLaunch *)&msg[0];
    launch->dataSize = VCE_DATA_SIZE;
    launch->data = job->program->phys;
    launch->codeSize = VCE_CODE_SIZE;
    launch->code = job->program->phys + VCE_DATA_SIZE;
    launch->start = VCE_START;
    launch->endCode = VCE_END;
    launch->registerSize = (mRegs.size() + 1) * 4;
    launch->dataOut = job->program->phys + 0x3000;
    launch->regs[1] = 0x1b000000;
    launch->regs[2] = run & ~CTL_FIRST;
    launch->regMask[0] = 6;
    msg[sizeof(VceLaunch) / 4] = mRegs.size() / 2;
    std::copy(mRegs.begin(), mRegs.end(), msg.begin() + sizeof(VceLaunch) / 4 + 1);
    if (mm_write(mVce, NULL, NULL, 0, H264_VCE_DEC_SLICE_JOB, msg.size() * 4, &msg[0]) < 0)
        return false;
    mFlushFirst = true;
    ++mSlices;
    return true;
}

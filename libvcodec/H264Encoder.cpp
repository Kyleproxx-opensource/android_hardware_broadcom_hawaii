/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which registers are written, in which order, and the arguments of the program were recovered
 * from what the vendor's encoder does, for interoperability.
 */
#define LOG_TAG "h264enc"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <cutils/log.h>

#include "../gralloc/WrapMemHandle.h"
#include "../libuip/formats.h"
#include "H264Encoder.h"

/* include/linux/broadcom/mm_fw_usr_ifc.h */
#define MM_H264                 3
#define MM_JOB_STATUS_SUCCESS   8
#define H264_CME_JOB            0x67000001
#define H264_VCE_ENC_SLICE_JOB  0x67030002

/* struct cme_job_t of the kernel */
struct MotionJob {
    uint32_t format;            /* 0: NV12 in columns of 32 bytes */
    uint32_t curY, curC, refY, refC;
    uint32_t pitch;             /* from column to column */
    uint32_t bias;
    uint32_t vectors, vectorRowBytes, vectorBytes;
    uint32_t height, width;     /* in macroblocks of the large picture */
    uint32_t radiusY, radiusX;
    uint32_t limit;
    uint8_t extendX, ignoreChroma;
    uint32_t totalSad, progress;
};
static_assert(sizeof(MotionJob) == 72, "MotionJob");

/* struct vce_launch_info_t and struct enc_info_t of the kernel */
struct EncodeJob {
    uint32_t dataSize, data;
    uint32_t codeSize, code;
    uint32_t start, final;
    uint32_t endCode, stopReason;
    uint32_t extraSize;
    uint32_t dataOut;           /* the data is written here in the end */
    uint32_t regs[64];
    uint32_t regMask[2];

    uint32_t flags;
    uint32_t startAddr, startBits, endBits;     /* results */
    uint8_t header[256];
    uint32_t headerBits;
    struct { uint32_t reg, value; } in[100], result[5];
    uint32_t inCount, resultCount;
    uint32_t lateCount;         /* so many of "in" are written after the header */

    void write(uint32_t reg, uint32_t value) {
        in[inCount].reg = reg;
        in[inCount++].value = value;
    }
};
static_assert(sizeof(EncodeJob) == 1432, "EncodeJob");

/* the program, and its arguments */
#define VCE_DATA_SIZE   3144
#define VCE_CODE_SIZE   6152
#define VCE_START       0xc
#define VCE_END         0xc0000000

#define FLAG_P          0x20000

/* registers; names from the kernel's mach/rdb/brcm_rdb_h264.h, others are ours */
#define MAINCTL         0x000100
#define FRAMESIZE       0x000104
#define WPRD_CTL        0x000340
#define DBLK_OUT        0x000724
#define WEIGHTS         0x003000
#define SINT_VEC_REFPIC 0x008064
#define SINT_OPIC_BASE  0x0080c0
#define SDPARAM         0x040804
#define SDSTRIPE        0x040900
#define SDPICTBASE      0x040c00    /* luma and chroma: source, reference, result */
#define VCCNTL          0x4408b0
#define VCCNTLFME       0x4408c4
#define VCCACHECTL      0x4408cc
#define VCCACHESETUP    0x4408d8
#define ENC_FRAME       0x500100
#define ENC_FRAME_MPEG  0x500104
#define SG_ADDR         0x500e08
#define SG_START        0x500e0c
#define SG_END          0x500e10
#define SG_MARK         0x500e14
#define SG_BITS         0x500e20
#define SG_PUT          0x500e30
#define SP_AUX          0x504010
#define FME_CTL         0x600400
#define FME_CUR         0x600404
#define FME_LAMBDA      0x60041c
#define FME_IMGSIZE     0x600420
#define FME_SEARCHSIZE  0x600424
#define FME_AUTOAUX     0x600440
#define FME_STRIPE      0x600448
#define FME_CURBASE     0x60044c
#define FME_REFBASE0    0x600450
#define FME_REFBASE1    0x600454
#define FME_CURBASE_UV  0x600460
#define CMB_CTL         0x600464
#define CMB_SETTINGS    0x600468
#define FME_AUTOROW     0x60046c
#define FME_AUTOFMT     0x600470
#define FME_AUTOADDR    0x600474
#define FME_AUTOCTRL    0x600478
#define MINI_COST1      0x60101c
#define MINI_COST2      0x601020
#define MINI_COST3      0x601024
#define MINI_SETTINGS   0x601034
#define MINI_CABAC_AUX  0x6010c0

/* the program stops when less than this is left of the stream buffer */
#define STREAM_RESERVE  0x10000
/* zeros that the kernel puts behind the slice */
#define FLUSH_BITS      160

#define LOG2_MAX_FRAME_NUM  8
#define INIT_QP             26

/* not cached: written once by the CPU, or not at all */
#define ION_CODEC   (ION_FLAG_HEAP_SELECT | ION_FLAG_USER_MAP | ION_FLAG_WRITECOMBINE)

class H264Encoder::Bits {
public:
    Bits() : mCount(0) {}
    void put(uint32_t value, unsigned count) {
        while (count--) {
            if (!(mCount & 7))
                mBytes.push_back(0);
            mBytes.back() |= (value >> count & 1) << (~mCount & 7);
            ++mCount;
        }
    }
    void ue(uint32_t value) {
        unsigned length = 32 - __builtin_clz(value + 1);
        put(0, length - 1);
        put(value + 1, length);
    }
    void se(int32_t value) { ue(value > 0 ? value * 2 - 1 : -value * 2); }
    void trailing() {
        put(1, 1);
        put(0, -mCount & 7);
    }
    unsigned count() const { return mCount; }
    const std::vector<uint8_t> &bytes() const { return mBytes; }

private:
    std::vector<uint8_t> mBytes;
    unsigned mCount;
};

/* a NAL unit must not contain what looks like a start code */
static void appendEscaped(std::vector<uint8_t> *out, const uint8_t *data, size_t size)
{
    unsigned zeros = 0;
    for (size_t i = 0; i < size; ++i) {
        if (zeros >= 2 && data[i] <= 3) {
            out->push_back(3);
            zeros = 0;
        }
        out->push_back(data[i]);
        zeros = data[i] ? 0 : zeros + 1;
    }
}

static void drop(ion_buffer **buf)
{
    if (*buf)
        ion_free_buffer(*buf);
    *buf = NULL;
}

static bool reserve(ion_buffer **buf, uint32_t size, uint32_t flags = 0)
{
    if (*buf && (*buf)->size >= size)
        return true;
    drop(buf);
    *buf = ion_alloc_buffer(ALIGN_UP(size, 4096u), 0, 0, ION_CODEC | flags);
    return *buf;
}

/* ---- set up ---- */

H264Encoder::H264Encoder() :
    mIsp(getISPComposer()), mMotion(NULL), mCodec(NULL), mProgram(NULL), mStream(NULL),
    mSource(), mVectors(), mSmall(), mCoded(), mWidth(0), mHeight(0), mMbWidth(0), mMbHeight(0),
    mStripe(0), mLuma(0), mSmallStripe(0), mSmallLuma(0), mVectorStride(0),
    mPrepared(0), mDone(0), mHaveRef(false), mCodedOk(false), mCodedKey(false),
    mFrameNum(0), mIdrId(0), mFailed(0), mBitsWritten(0)
{
}

H264Encoder::~H264Encoder()
{
    if (mIsp)
        mIsp->barrier();
    if (mMotion)
        mm_close(mMotion);
    if (mCodec)
        mm_close(mCodec);
    drop(&mProgram);
    drop(&mStream);
    for (ion_buffer *&b : mSource)
        drop(&b);
    for (ion_buffer *&b : mVectors)
        drop(&b);
    for (ion_buffer *&b : mSmall)
        drop(&b);
    for (ion_buffer *&b : mCoded)
        drop(&b);
}

/* the kernel gives the status in place of the type, and the job back with its results */
void H264Encoder::jobDone(void *cookie, uint32_t status, uint32_t id, void *data)
{
    H264Encoder *me = (H264Encoder *)cookie;
    if (status != MM_JOB_STATUS_SUCCESS) {
        ALOGE("job %u ended with status %u", id, status);
        ++me->mFailed;
    } else if (id == H264_VCE_ENC_SLICE_JOB) {
        me->mBitsWritten = ((const EncodeJob *)data)->endBits;
    }
}

bool H264Encoder::init(const char *path)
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
    mMotion = mm_open(MM_H264, jobDone, this);
    mCodec = mm_open(MM_H264, jobDone, this);
    if (!mMotion || !mCodec || !mIsp) {
        ALOGE("the video hardware is not there");
        return false;
    }
    /* data and code, and where the data goes afterwards */
    if (!reserve(&mProgram, 0x4000))
        return false;
    memcpy(mProgram->virt, &mFirmware[0], VCE_DATA_SIZE + VCE_CODE_SIZE);
    return true;
}

bool H264Encoder::configure(unsigned width, unsigned height)
{
    if (width < 64 || height < 64 || width > 1920 || height > 1920 ||
            width * height > 1920 * 1088 || width & 1 || height & 1)
        return false;
    mIsp->barrier();
    mm_sync(mMotion);
    mm_sync(mCodec);
    mWidth = width;
    mHeight = height;
    mMbWidth = (width + 15) / 16;
    mMbHeight = (height + 15) / 16;
    mLuma = stripeLuma(128, mMbHeight * 16);
    mStripe = stripeSize(128, mMbHeight * 16);
    mSmallLuma = stripeLuma(32, mMbHeight * 8);
    mSmallStripe = stripeSize(32, mMbHeight * 8);
    mVectorStride = (mMbWidth + 1) * 4;
    mPrepared = mDone = 0;
    mHaveRef = false;

    const unsigned size = (mMbWidth + 7) / 8 * mStripe;
    const unsigned small = (mMbWidth + 3) / 4 * mSmallStripe;
    if (!reserve(&mStream, std::max(mMbWidth * mMbHeight * 384, 0x40000u) + STREAM_RESERVE))
        return false;
    for (int i = 0; i < kPrepared; ++i) {
        /* the arguments of the program come behind the vectors */
        if (!reserve(&mSource[i], size) || !reserve(&mVectors[i], mVectorStride * mMbHeight + 64))
            return false;
        uint32_t *args = (uint32_t *)(mVectors[i]->virt + mVectorStride * mMbHeight);
        args[0] = 3;
        args[1] = 0;
    }
    for (ion_buffer *&b : mSmall)
        if (!reserve(&b, small))
            return false;
    for (ion_buffer *&b : mCoded)
        /* the cache of the chip sees one window of 256 MB */
        if (!reserve(&b, size, ION_FLAG_256M))
            return false;
    return true;
}

/* ---- syntax ---- */

std::vector<uint8_t> H264Encoder::headers() const
{
    static const struct { uint8_t level; uint32_t blocks, rate; } kLevels[] = {
        { 10, 99, 1485 }, { 11, 396, 3000 }, { 12, 396, 6000 }, { 13, 396, 11880 },
        { 21, 792, 19800 }, { 22, 1620, 20250 }, { 30, 1620, 40500 }, { 31, 3600, 108000 },
        { 32, 5120, 216000 }, { 40, 8192, 245760 },
    };
    const uint32_t blocks = mMbWidth * mMbHeight;
    unsigned level = 40;
    for (const auto &l : kLevels) {
        if (blocks <= l.blocks && blocks * 30 <= l.rate) {
            level = l.level;
            break;
        }
    }
    static const uint8_t kStart[] = { 0, 0, 0, 1 };
    std::vector<uint8_t> out;

    Bits sps;
    sps.put(0x67, 8);
    sps.put(66, 8);                             /* baseline */
    sps.put(0xc0, 8);                           /* also constrained baseline */
    sps.put(level, 8);
    sps.ue(0);
    sps.ue(LOG2_MAX_FRAME_NUM - 4);
    sps.ue(2);                                  /* output order is decoding order */
    sps.ue(1);                                  /* reference pictures */
    sps.put(0, 1);
    sps.ue(mMbWidth - 1);
    sps.ue(mMbHeight - 1);
    sps.put(1, 1);                              /* frames only */
    sps.put(1, 1);
    const unsigned right = mMbWidth * 16 - mWidth, bottom = mMbHeight * 16 - mHeight;
    sps.put(right || bottom, 1);
    if (right || bottom) {
        sps.ue(0);
        sps.ue(right / 2);
        sps.ue(0);
        sps.ue(bottom / 2);
    }
    sps.put(1, 1);                              /* VUI */
    sps.put(0, 1);
    sps.put(0, 1);
    sps.put(1, 1);                              /* BT.601, limited range: what the ISP makes */
    sps.put(5, 3);
    sps.put(0, 1);
    sps.put(1, 1);
    sps.put(6, 8);
    sps.put(6, 8);
    sps.put(6, 8);
    sps.put(0, 5);
    sps.put(1, 1);                              /* no picture waits for another */
    sps.put(1, 1);
    sps.ue(0);
    sps.ue(0);
    sps.ue(8);
    sps.ue(8);
    sps.ue(0);
    sps.ue(1);
    sps.trailing();
    out.insert(out.end(), kStart, kStart + 4);
    appendEscaped(&out, &sps.bytes()[0], sps.bytes().size());

    Bits pps;
    pps.put(0x68, 8);
    pps.ue(0);
    pps.ue(0);
    pps.put(0, 1);                              /* CAVLC */
    pps.put(0, 1);
    pps.ue(0);
    pps.ue(0);
    pps.ue(0);
    pps.put(0, 3);
    pps.se(INIT_QP - 26);
    pps.se(0);
    pps.se(0);
    pps.put(0, 3);
    pps.trailing();
    out.insert(out.end(), kStart, kStart + 4);
    appendEscaped(&out, &pps.bytes()[0], pps.bytes().size());
    return out;
}

void H264Encoder::sliceHeader(Bits *b, bool key, unsigned qp) const
{
    b->put(1, 32);
    b->put(key ? 0x65 : 0x41, 8);
    b->ue(0);
    b->ue(key ? 7 : 5);
    b->ue(0);
    b->put(mFrameNum, LOG2_MAX_FRAME_NUM);
    if (key) {
        b->ue(mIdrId);
        b->put(0, 2);
    } else {
        b->put(0, 3);
    }
    b->se((int)qp - INIT_QP);
}

/* ---- the work ---- */

HwImgBuf *H264Encoder::describe(ion_buffer *mem, unsigned scale) const
{
    HwImgBuf *img = HwImgBuf::create(0, 0, 0, 0, 0);
    HwMemHandle *handle = new WrapMemHandle(mem->phys, mem->virt, mem->size);
    img->setMemHandle(handle);
    handle->release();
    img->setGeometry(mMbWidth * 16 / scale, mMbHeight * 16 / scale);
    img->setFormat(FMT_YUV420SP, scale == 1 ? LAYOUT_STRIPE128 : LAYOUT_STRIPE32, 3);
    return img;
}

bool H264Encoder::convert(HwImgBuf *src, ion_buffer *mem, unsigned scale)
{
    HwImgBuf *dst = describe(mem, scale);
    HwImgOp *op = HwImgOp::create();
    op->setRect(0, 0, mWidth / scale & ~1, mHeight / scale & ~1);
    bool ok = !mIsp->imgProcess(src, dst, op, 0);

    /* the macroblocks at the edges need all of their pixels: repeat the last ones */
    uint32_t left, top, right, bottom;
    src->getCropRect(&left, &top, &right, &bottom);
    const uint32_t padX = mMbWidth * 16 - mWidth, padY = mMbHeight * 16 - mHeight;
    if (padY && scale == 1) {
        src->setCropRect(left, bottom - padY, right, bottom);
        op->setRect(0, mHeight, mWidth, mHeight + padY);
        ok &= !mIsp->imgProcess(src, dst, op, 0);
    }
    if (padX && scale == 1) {
        src->setCropRect(right - padX, top, right, bottom);
        op->setRect(mWidth, 0, mWidth + padX, mHeight);
        ok &= !mIsp->imgProcess(src, dst, op, 0);
    }
    src->setCropRect(left, top, right, bottom);
    delete op;
    delete dst;
    return ok;
}

bool H264Encoder::searchMotion(unsigned number)
{
    const ion_buffer *cur = mSmall[number % (kPrepared + 1)];
    const ion_buffer *ref = mSmall[(number + kPrepared) % (kPrepared + 1)];
    MotionJob j;
    memset(&j, 0, sizeof(j));
    j.curY = cur->phys;
    j.curC = j.curY + mSmallLuma;
    j.refY = ref->phys;
    j.refC = j.refY + mSmallLuma;
    j.pitch = mSmallStripe;
    j.bias = 0x200a;
    j.vectors = mVectors[number % kPrepared]->phys;
    j.vectorRowBytes = mVectorStride;
    j.vectorBytes = 4;
    j.height = mMbHeight;
    j.width = mMbWidth;
    j.radiusY = 4;
    j.radiusX = mMbWidth > 40 ? 5 : 4;
    j.limit = mMbHeight;
    j.ignoreChroma = 1;
    return mm_write(mMotion, NULL, NULL, H264_CME_JOB, H264_CME_JOB, sizeof(j), &j) >= 0;
}

bool H264Encoder::codePicture(bool key, unsigned qp)
{
    const uint32_t source = mSource[mDone % kPrepared]->phys;
    const uint32_t vectors = mVectors[mDone % kPrepared]->phys;
    const uint32_t cur = mCoded[mDone % 2]->phys, ref = mCoded[(mDone + 1) % 2]->phys;
    static const uint8_t kLambda[6] = { 80, 90, 101, 113, 127, 143 };
    const uint32_t lambda = kLambda[qp % 6] << qp / 6;
    const uint32_t blocks = mMbWidth * mMbHeight;
    const uint32_t stripe = mStripe / 128 << 16 | (mStripe / 128 * 4 + 1);
    const uint32_t size = mMbHeight << 20 | mMbWidth << 4;

    EncodeJob j;
    memset(&j, 0, sizeof(j));
    j.dataSize = VCE_DATA_SIZE;
    j.data = mProgram->phys;
    j.codeSize = VCE_CODE_SIZE;
    j.code = mProgram->phys + VCE_DATA_SIZE;
    j.start = VCE_START;
    j.endCode = VCE_END;
    j.dataOut = mProgram->phys + 0x3000;
    j.regs[1] = key ? 0 : FLAG_P;
    j.regs[2] = 0x100;
    j.regs[3] = qp;
    j.regs[4] = lambda | lambda << 16;
    j.regs[5] = blocks;
    j.regs[6] = mMbWidth;
    j.regs[7] = 0;                      /* first row */
    j.regs[8] = STREAM_RESERVE;
    j.regs[9] = mStream->size;
    j.regs[10] = vectors + mVectorStride * mMbHeight;
    j.regMask[0] = 0xfffe;              /* 11 to 15: a QP for each macroblock, statistics */

    j.flags = j.regs[1] | 0x14;
    Bits header;
    sliceHeader(&header, key, qp);
    memcpy(j.header, &header.bytes()[0], header.bytes().size());
    j.headerBits = header.count();

    const uint32_t begin = mStream->phys, end = begin + mStream->size - 1;
    j.write(SG_START, begin | 1);
    j.write(SG_END, end);
    j.write(SG_ADDR, begin);
    j.write(SG_MARK, end);
    j.write(SG_PUT, 0x7000);
    j.write(VCCNTL, 0x80000000);
    j.write(VCCNTLFME, 0x900);
    j.write(VCCACHESETUP, 0x12);
    j.write(SDPARAM, 0x10000000);
    j.write(ENC_FRAME, 0);
    j.write(ENC_FRAME_MPEG, 0);
    j.write(FRAMESIZE, 0);
    j.write(MAINCTL, 0);
    j.write(MINI_SETTINGS, 0);
    j.write(FME_LAMBDA, 0xff);
    j.write(FME_AUTOFMT, 0);
    j.write(FME_AUTOADDR, 0);
    j.write(SP_AUX, 0xe88);
    j.write(SDSTRIPE, stripe);
    j.write(SDPICTBASE, source);
    j.write(SDPICTBASE + 4, source + mLuma);
    j.write(FME_CURBASE, source);
    j.write(FME_CURBASE_UV, source + mLuma);
    j.write(FME_STRIPE, stripe);
    for (int i = key ? 1 : 0; i < 2; ++i) {
        const uint32_t pic = i ? cur : ref;
        j.write(SDSTRIPE, stripe);
        j.write(SDPICTBASE + 8 * (i + 1), pic);
        j.write(SDPICTBASE + 8 * (i + 1) + 4, pic + mLuma);
        j.write(i ? FME_REFBASE1 : FME_REFBASE0, pic);
        j.write(FME_STRIPE, stripe);
        j.write(VCCACHECTL, pic | 1);
    }
    j.write(FME_IMGSIZE, size);
    j.write(CMB_SETTINGS, key ? 0x5 : 0xf);
    j.write(CMB_CTL, (blocks - 1) << 16);
    j.write(MINI_CABAC_AUX, 0x10000);
    j.write(SINT_VEC_REFPIC, 1);
    j.write(SINT_OPIC_BASE, 0x100);
    j.write(DBLK_OUT, 2);
    j.write(ENC_FRAME, size);
    j.write(FME_IMGSIZE, size);
    j.write(SG_MARK, end);
    j.write(SG_BITS, 0);
    j.write(SG_ADDR, begin);
    j.write(SG_PUT, 0x7000);

    const uint32_t early = j.inCount;
    j.write(FME_SEARCHSIZE, 0xffff);
    j.write(FRAMESIZE, 0);
    if (!key) {
        j.write(MINI_COST1, lambda >> 8);
        j.write(MINI_COST2, lambda >> 8);
        j.write(MINI_COST3, lambda >> 7);
        j.write(WEIGHTS, 0x100401);
        j.write(WEIGHTS + 4, 0);
        j.write(WPRD_CTL, 1);
        j.write(MINI_SETTINGS, 3);
        j.write(FME_SEARCHSIZE, 0xffff);
        j.write(FME_REFBASE0, ref);
        j.write(FME_LAMBDA, lambda);
        j.write(FME_AUTOFMT, mVectorStride << 16 | (blocks > 3600 ? 4 : 5));
        j.write(FME_AUTOADDR, vectors);
        j.write(FME_CTL, 0x600);
        j.write(FME_CUR, 0);
        j.write(FME_AUTOROW, vectors);
        j.write(FME_AUTOAUX, 0x80);
        j.write(FME_AUTOCTRL, 0x80000000 | (blocks - 1));
    }
    j.lateCount = j.inCount - early;
    return mm_write(mCodec, NULL, NULL, H264_VCE_ENC_SLICE_JOB, H264_VCE_ENC_SLICE_JOB, sizeof(j),
                    &j) >= 0;
}

bool H264Encoder::prepare(HwImgBuf *src)
{
    if (mPrepared - mDone >= kPrepared)
        return false;
    const unsigned failed = mFailed;
    bool ok = convert(src, mSource[mPrepared % kPrepared], 1);
    ok &= convert(src, mSmall[mPrepared % (kPrepared + 1)], 2);
    ok &= mm_write(mMotion, mIsp->getInterlock(), NULL, 0, 0, 0, NULL) >= 0;
    ok &= !mPrepared || searchMotion(mPrepared);
    mIsp->barrier();
    if (!ok || mFailed != failed)
        return false;
    ++mPrepared;
    return true;
}

bool H264Encoder::code(bool key, unsigned qp, std::vector<uint8_t> *out)
{
    const unsigned failed = mFailed;
    mCodedOk = false;
    if (mPrepared == mDone)
        return false;
    mCodedKey = key |= !mHaveRef;
    qp = std::max(4u, std::min(qp, 51u));
    if (key)
        mFrameNum = 0;
    mBitsWritten = 0;
    /* the vectors come from another queue */
    if (mm_write(mCodec, mMotion, NULL, 0, 0, 0, NULL) < 0 || !codePicture(key, qp))
        return false;
    mm_sync(mCodec);
    if (mFailed != failed)
        return false;
    /* the program gives up when the stream buffer is nearly full */
    const uint32_t bits = mBitsWritten, size = (bits - FLUSH_BITS + 7) / 8;
    if (bits <= FLUSH_BITS || size + STREAM_RESERVE > mStream->size) {
        ALOGE("%u bits do not fit", bits);
        return false;
    }

    static const uint8_t kStart[] = { 0, 0, 0, 1 };
    mRaw.assign(mStream->virt, mStream->virt + size);
    out->assign(kStart, kStart + 4);
    appendEscaped(out, &mRaw[4], size - 4);
    mCodedOk = true;
    return true;
}

void H264Encoder::finish()
{
    mHaveRef = mCodedOk;
    if (mCodedOk) {
        mFrameNum = (mFrameNum + 1) & ((1 << LOG2_MAX_FRAME_NUM) - 1);
        if (mCodedKey)
            mIdrId ^= 1;
    }
    mCodedOk = false;
    ++mDone;
}

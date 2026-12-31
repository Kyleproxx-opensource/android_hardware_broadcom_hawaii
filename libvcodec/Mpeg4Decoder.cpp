/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which registers are written, in which order, and the layout of the program's data were
 * recovered from what the vendor's decoder does, for interoperability.
 */
#define LOG_TAG "mpeg4dec"

#include "Mpeg4Decoder.h"

#include <string.h>

#include <algorithm>
#include <thread>

#include <cutils/log.h>

/* start codes */
#define VOL_FIRST       0x20
#define VOL_LAST        0x2f
#define GROUP_OF_VOP    0xb3
#define VISUAL_OBJECT   0xb5
#define VOP             0xb6

/* more registers; names from the kernel's mach/rdb/brcm_rdb_h264.h, others are ours */
#define WPRD_PIC        0x00030c
#define WPRD_BOTTOM_PIC 0x000310
#define WPRD_BACK_PIC   0x000318
#define INTRA_MATRIX    0x000500
#define INTER_MATRIX    0x000540
#define DBLK_QNT        0x00072c
#define SINT_WARP       0x000d24
#define SINT_DIRECT0    0x000d30    /* time to the past picture: frames, then three for fields */
#define SINT_DIRECT1    0x000d70    /* and to the future one */

/* in MAINCTL */
#define MAIN_MPEG4      0x1001
#define MAIN_QUANT_MPEG 0x0100
#define MAIN_QUANT_H263 0x0200
#define MAIN_QPEL       0x2000

#define TOP_CONTEXT_SIZE    0x8000
#define MOTION_SIZE         32      /* per macroblock */
#define NO_REF              0xff

/* the firmware: data and code of the program */
#define VCE_DATA_SIZE   3624
#define VCE_CODE_SIZE   14316
#define VCE_START       0x344c
#define VCE_END         7
#define VCE_STATE       0xc8        /* where in the data the decoder's state is */

/* the state: the headers, as the vendor's code keeps them */
enum {
    ST_VERSION = 0x02, ST_CHROMA_FORMAT = 0x08, ST_TIME_RESOLUTION = 0x1c, ST_TIME_BITS = 0x20,
    ST_WIDTH = 0x28, ST_HEIGHT = 0x2a, ST_INTERLACED = 0x2c, ST_OBMC_DISABLE = 0x2d,
    ST_SPRITE_ENABLE = 0x2e, ST_WARPING_POINTS = 0x2f, ST_WARPING_ACCURACY = 0x30,
    ST_QUANT_BITS = 0x35, ST_MPEG_QUANT = 0x3a, ST_QUARTER_PEL = 0x3d,
    ST_COMPLEXITY_DISABLE = 0x3e, ST_RESYNC_DISABLE = 0x4e,
    ST_INTRA_MATRIX = 0x57, ST_INTER_MATRIX = 0x97,
    ST_MB_WIDTH = 0xda, ST_MB_HEIGHT = 0xdc, ST_REF0 = 0xde, ST_REF1 = 0xdf, ST_LENGTH = 0xe8,
    ST_TYPE = 0xec, ST_MODULO_TIME = 0xf0, ST_TIME_INCREMENT = 0xf4, ST_CODED = 0xf6,
    ST_ROUNDING = 0xfc, ST_DC_THRESHOLD = 0x109, ST_TOP_FIRST = 0x10a, ST_ALTERNATE_SCAN = 0x10b,
    ST_QUANT = 0x10e, ST_FORWARD_CODE = 0x110, ST_BACKWARD_CODE = 0x111, ST_WARP = 0x13c,
    ST_MOTION = 0x1b4,
};

/* ---- set up ---- */

Mpeg4Decoder::Mpeg4Decoder() :
    mVce(NULL), mTopContext(NULL), mMotion(NULL), mJobs(), mJob(0), mVol(), mVersion(1),
    mMbWidth(0), mMbHeight(0), mUnsupported(false), mErrors(0), mFailed(0), mLastTime(0)
{
    flush();
}

Mpeg4Decoder::~Mpeg4Decoder()
{
    if (mVce)
        mm_close(mVce);
    for (Job &j : mJobs) {
        ionDrop(&j.program);
        ionDrop(&j.stream);
    }
    ionDrop(&mTopContext);
    ionDrop(&mMotion);
}

/* status is one of the kernel's mm_job_status_e */
void Mpeg4Decoder::jobDone(void *cookie, uint32_t status, uint32_t id, void *)
{
    if (status == MM_JOB_STATUS_SUCCESS)
        return;
    ALOGE("job 0x%08x ended with status %u", id, status);
    ++((Mpeg4Decoder *)cookie)->mFailed;
}

bool Mpeg4Decoder::init(const char *path)
{
    if (!loadFirmware(path, VCE_DATA_SIZE + VCE_CODE_SIZE, &mFirmware))
        return false;
    mVce = mm_open(MM_H264, jobDone, this);
    if (!mVce) {
        ALOGE("the video hardware is not there");
        return false;
    }
    if (!ionReserve(&mTopContext, TOP_CONTEXT_SIZE))
        return false;
    memset(mTopContext->virt, 0, TOP_CONTEXT_SIZE);
    for (Job &j : mJobs) {
        /* the program, and where the data goes afterwards */
        if (!ionReserve(&j.program, 0x6000))
            return false;
        memcpy(j.program->virt, &mFirmware[0], VCE_DATA_SIZE + VCE_CODE_SIZE);
    }
    return true;
}

void Mpeg4Decoder::wait()
{
    if (mVce)
        mm_sync(mVce);
}

/* ---- the stream ---- */

void Mpeg4Decoder::data(const uint8_t *d, size_t size, int64_t time)
{
    size_t from = 0;
    for (size_t i = 0; i <= size;) {
        const bool code = i + 3 <= size && !d[i] && !d[i + 1] && d[i + 2] == 1;
        if (!code && i < size) {
            ++i;
            continue;
        }
        if (from && from < i) {
            const uint8_t *unit = d + from;
            const size_t length = i - from;
            if (unit[0] == VOP)
                picture(unit, length, time);
            else if (unit[0] >= VOL_FIRST && unit[0] <= VOL_LAST)
                layer(unit + 1, length - 1);
            else if (unit[0] == GROUP_OF_VOP)
                group(unit + 1, length - 1);
            else if (unit[0] == VISUAL_OBJECT && length > 1)
                mVersion = unit[1] & 0x80 ? std::max(unit[1] >> 3 & 15, 1) : 1;
        }
        i = code ? i + 3 : i + 1;
        from = i;
    }
}

void Mpeg4Decoder::endPicture()
{
    mSkipEmpty = mInBuffer > 1;
    mInBuffer = 0;
}

void Mpeg4Decoder::group(const uint8_t *data, size_t size)
{
    if (size < 3)
        return;
    const uint32_t v = data[0] << 16 | data[1] << 8 | data[2];
    /* time_code: hours, minutes, marker, seconds */
    mTimeBase = ((v >> 19) * 60 + (v >> 13 & 63)) * 60 + (v >> 6 & 63);
}

void Mpeg4Decoder::layer(const uint8_t *data, size_t size)
{
    Vol vol;
    if (!parseVol(data, size, mVersion, &vol)) {
        /* maybe a damaged repetition */
        if (!mVol.valid)
            mUnsupported = true;
        return;
    }
    if (!mVol.valid || vol.width != mVol.width || vol.height != mVol.height) {
        const unsigned w = (vol.width + 15) / 16, h = (vol.height + 15) / 16;
        if (w > 120 || h > 120 || w * h > 8160) {
            ALOGE("%ux%u is too large", vol.width, vol.height);
            mUnsupported = true;
            return;
        }
        showWaiting();
        wait();
        mPast = mFuture = Reference();
        mMbWidth = w;
        mMbHeight = h;
        mMemory.configure(w, h, 0);
        if (!ionReserve(&mMotion, w * h * MOTION_SIZE)) {
            mUnsupported = true;
            return;
        }
        mReorder = !vol.lowDelay;
    }
    mVol = vol;
}

/* 7.6.7 and the semantics of modulo_time_base */
int64_t Mpeg4Decoder::updateTime(const Vop &vop)
{
    int64_t base;
    if (vop.type == VOP_B) {
        base = mLastTimeBase + vop.moduloTime;
    } else {
        mLastTimeBase = mTimeBase;
        mTimeBase += vop.moduloTime;
        base = mTimeBase;
    }
    return base * mVol.timeResolution + vop.timeIncrement;
}

void Mpeg4Decoder::picture(const uint8_t *data, size_t size, int64_t time)
{
    Vop vop;
    if (!mVol.valid || mUnsupported)
        return;
    if (!parseVop(data + 1, size - 1, mVol, &vop)) {
        ALOGW("damaged picture header");
        ++mErrors;
        return;
    }
    ++mInBuffer;
    const int64_t ticks = updateTime(vop);
    const bool b = vop.type == VOP_B;
    if (!vop.coded) {
        /* The picture before stays on the screen. Or this is only here to make up for two
         * pictures in the buffer before, and its time belongs to the second of these. */
        if (mSkipEmpty)
            mTimes.insert(time);
        return;
    }
    if ((vop.type != VOP_I && !mFuture.pic) || (b && !mPast.pic))
        return;                     /* starts in the middle */
    if (mInBuffer == 1)
        mTimes.insert(time);
    if (b && !mReorder) {
        ALOGW("the stream has B pictures against its header");
        mReorder = true;
    }

    std::shared_ptr<HwPicture> pic = mMemory.get();
    if (!pic) {
        ++mErrors;
        return;
    }
    if (!b) {
        showWaiting();
        mPast = mFuture;
        mFuture.pic = pic;
        mFuture.ticks = ticks;
    }
    if (mVol.dataPartitioned && !b) {
        /* there is a program for this too, but it makes mistakes */
        if (mergePartitions(data, size, mVol, vop, &mRewritten)) {
            data = &mRewritten[0];
            size = mRewritten.size();
        }
    }
    if (vop.type == VOP_S && mVol.warpingPoints > 1) {
        if (!decodeGlobal(vop, ticks, data, size))
            ++mErrors;
        if (mReorder)
            mWaiting = true;
        else
            show(mFuture.pic);
        return;
    }
    if (mVol.interlaced && !mVol.dataPartitioned && mReorder) {
        if (!b) {
            mFieldMotion = vop.type != VOP_I &&
                           readMotion(data, size, mVol, vop, &mMotions, NULL);
        } else {
            const int past = fieldsFromPast(ticks), whole = fieldsFromPast(mFuture.ticks);
            if (mFieldMotion && past > 0 && past < whole &&
                    writeFieldDirect(data, size, mVol, &vop, mMotions, past, whole, &mRewritten)) {
                data = &mRewritten[0];
                size = mRewritten.size();
            }
        }
    }
    /* the first picture has nothing to refer to */
    if (!decode(vop, ticks, data, size, *pic, mPast.pic ? *mPast.pic : *pic))
        ++mErrors;
    if (b || !mReorder)
        show(pic);
    else
        mWaiting = true;
}

/* The program only knows global motion as a shift. So the CPU makes a picture of all macroblocks
 * with it, moved to their places. The picture is then decoded twice without a shift, once with
 * the real reference and once with this one, and each macroblock is taken from the right one. */
bool Mpeg4Decoder::decodeGlobal(Vop vop, int64_t ticks, const uint8_t *data, size_t size)
{
    std::vector<uint8_t> stream;
    mFieldMotion = false;
    if (!readMotion(data, size, mVol, vop, &mMotions, &stream)) {
        ALOGW("a picture with global motion is damaged");
        return decode(vop, ticks, data, size, *mFuture.pic, *mPast.pic);
    }
    const GlobalMotion motion(mVol, vop);
    memset(vop.warp, 0, sizeof(vop.warp));
    mFieldMotion = mVol.interlaced;

    const unsigned total = mMbWidth * mMbHeight;
    const unsigned global = std::count_if(mMotions.begin(), mMotions.end(),
                                          [](const MbMotion &m) { return m.global; });
    if (!global)
        return decode(vop, ticks, &stream[0], stream.size(), *mFuture.pic, *mPast.pic);

    const std::shared_ptr<HwPicture> warped = mMemory.get();
    std::shared_ptr<HwPicture> other = mMemory.get();
    if (!warped || !other)
        return false;
    wait();                         /* for the reference */
    bool good = global == total ||
                decode(vop, ticks, &stream[0], stream.size(), *mFuture.pic, *mPast.pic);
    warp(motion, *mPast.pic, *warped);
    good = decode(vop, ticks, &stream[0], stream.size(), *other, *warped) && good;
    wait();
    /* copy what is less */
    const bool most = global > total / 2;
    if (most)
        std::swap(mFuture.pic, other);
    for (unsigned n = 0; n < total; ++n) {
        if (mMotions[n].global != most)
            copyMacroblock(*other, *mFuture.pic, n);
        if (mMotions[n].global) {
            int16_t *v = (int16_t *)(mMotion->virt + n * MOTION_SIZE);
            for (int i = 0; i < 4; ++i) {
                v[i * 2] = mMotions[n].x[0];
                v[i * 2 + 1] = mMotions[n].y[0];
            }
        }
    }
    return good;
}

/* the luma of a macroblock; its chroma is half as far down in its own part */
uint8_t *Mpeg4Decoder::address(const HwPicture &pic, unsigned x, unsigned y, bool chroma) const
{
    return pic.yuv->virt + (chroma ? mMemory.lumaSize() : 0) +
           (x / 128 * mMemory.stride() + y) * 128 + x % 128;
}

void Mpeg4Decoder::copyMacroblock(const HwPicture &from, const HwPicture &to, unsigned number) const
{
    const unsigned x = number % mMbWidth * 16, y = number / mMbWidth * 16;
    for (int chroma = 0; chroma < 2; ++chroma) {
        const uint8_t *s = address(from, x, y >> chroma, chroma);
        uint8_t *d = address(to, x, y >> chroma, chroma);
        for (int i = 0; i < 16 >> chroma; ++i)
            memcpy(d + i * 128, s + i * 128, 16);
    }
}

void Mpeg4Decoder::warp(const GlobalMotion &motion, const HwPicture &from, const HwPicture &to)
{
    /* this memory is not cached, so read it only once and in long lines */
    const unsigned width = mMbWidth * 16, height = mMbHeight * 16;
    mReference.resize(width * height * 3 / 2);
    uint8_t *line = &mReference[0];
    for (int chroma = 0; chroma < 2; ++chroma)
        for (unsigned y = 0; y < height >> chroma; ++y, line += width)
            for (unsigned x = 0; x < width; x += 128)
                memcpy(line + x, address(from, x, y, chroma), std::min(width - x, 128u));

    /* one of the two CPUs takes the even macroblocks and the other one the odd ones */
    const auto work = [&](unsigned first) {
        uint8_t block[16 * 16];
        for (unsigned n = first; n < mMotions.size(); n += 2) {
            if (!mMotions[n].global)
                continue;
            const unsigned mbX = n % mMbWidth, mbY = n / mMbWidth;
            for (int chroma = 0; chroma < 2; ++chroma) {
                if (chroma)
                    motion.chroma(&mReference[width * height], mbX, mbY, block);
                else
                    motion.luma(&mReference[0], mbX, mbY, block);
                uint8_t *d = address(to, mbX * 16, mbY * 16 >> chroma, chroma);
                for (int i = 0; i < 16 >> chroma; ++i)
                    memcpy(d + i * 128, block + i * 16, 16);
            }
        }
    };
    std::thread other(work, 1);
    work(0);
    other.join();
}

/* ---- the hardware ---- */

/* part / whole in 1/65536 with its number of bits, rounded up; for more than a half with one bit
 * less, for these are signed numbers. Negative if invert is set. */
static uint32_t fraction(int32_t part, int32_t whole, bool invert)
{
    int32_t bits = 16, v = (int64_t)part * 65536 / whole + 1;
    if (v & 0x8000) {
        bits = 15;
        v = (int64_t)part * 32768 / whole + 1;
    }
    return bits << 16 | ((invert ? -v : v) & 0xffff);
}

/* time from the past picture to another in fields, for which the first distance between two
 * pictures is taken as that of all */
int Mpeg4Decoder::fieldsFromPast(int64_t ticks)
{
    if (!mFieldDistance)
        mFieldDistance = std::max<int64_t>(ticks - mPast.ticks, 1);
    const int64_t step = mFieldDistance;
    const auto pictures = [step](int64_t t) { return (t + step / 2) / step; };
    return (pictures(ticks) - pictures(mPast.ticks)) * 2;
}

/* where a B picture is between its two references, for direct mode */
void Mpeg4Decoder::setTimes(int64_t ticks)
{
    int32_t past = ticks - mPast.ticks, whole = mFuture.ticks - mPast.ticks;
    if (past <= 0 || past >= whole) {
        ALOGW("a B picture is not between its references: %d of %d", past, whole);
        past = 1;
        whole = 2;
    }
    mRegs.write(SINT_DIRECT0, fraction(past, whole, false));
    mRegs.write(SINT_DIRECT1, fraction(whole - past, whole, true));
}

void Mpeg4Decoder::fillState(const Vop &vop, size_t size, uint8_t *st) const
{
    const auto put16 = [st](unsigned at, uint16_t v) { memcpy(st + at, &v, 2); };
    const auto put32 = [st](unsigned at, uint32_t v) { memcpy(st + at, &v, 4); };
    static const uint8_t kDcThreshold[8] = { 32, 13, 15, 17, 19, 21, 23, 1 };

    st[ST_VERSION] = mVol.version;
    st[ST_CHROMA_FORMAT] = 1;
    put32(ST_TIME_RESOLUTION, mVol.timeResolution);
    st[ST_TIME_BITS] = mVol.timeBits;
    put16(ST_WIDTH, mVol.width);
    put16(ST_HEIGHT, mVol.height);
    st[ST_INTERLACED] = mVol.interlaced && !mVol.dataPartitioned;
    st[ST_OBMC_DISABLE] = mVol.obmcDisable;
    st[ST_SPRITE_ENABLE] = mVol.spriteEnable;
    st[ST_WARPING_POINTS] = mVol.warpingPoints;
    st[ST_WARPING_ACCURACY] = mVol.warpingAccuracy;
    st[ST_QUANT_BITS] = mVol.quantBits;
    st[ST_MPEG_QUANT] = mVol.mpegQuant;
    st[ST_QUARTER_PEL] = mVol.quarterPel;
    st[ST_COMPLEXITY_DISABLE] = 1;
    st[ST_RESYNC_DISABLE] = mVol.resyncDisable;
    memcpy(st + ST_INTRA_MATRIX, mVol.intraMatrix, 64);
    memcpy(st + ST_INTER_MATRIX, mVol.interMatrix, 64);
    put16(ST_MB_WIDTH, mMbWidth);
    put16(ST_MB_HEIGHT, mMbHeight);
    st[ST_REF0] = 0;
    st[ST_REF1] = vop.type == VOP_B ? 1 : NO_REF;
    put32(ST_LENGTH, size);

    st[ST_TYPE] = vop.type;
    put32(ST_MODULO_TIME, vop.moduloTime);
    put16(ST_TIME_INCREMENT, vop.timeIncrement);
    st[ST_CODED] = 1;
    st[ST_ROUNDING] = vop.rounding;
    st[ST_DC_THRESHOLD] = kDcThreshold[vop.intraDcThreshold];
    st[ST_TOP_FIRST] = vop.topFieldFirst;
    st[ST_ALTERNATE_SCAN] = vop.alternateScan;
    put16(ST_QUANT, vop.quant);
    st[ST_FORWARD_CODE] = vop.forwardCode;
    st[ST_BACKWARD_CODE] = vop.backwardCode;
    put16(ST_WARP, vop.warp[0][0] << mVol.quarterPel);
    put16(ST_WARP + 2, vop.warp[0][1] << mVol.quarterPel);
    put32(ST_MOTION, mMotion->phys);
}

bool Mpeg4Decoder::decode(const Vop &vop, int64_t ticks, const uint8_t *data, size_t size,
                          const HwPicture &cur, const HwPicture &past)
{
    const bool b = vop.type == VOP_B;

    if (mJob == sizeof(mJobs) / sizeof(mJobs[0])) {
        /* whoever comes round again waits for the jobs before */
        wait();
        mJob = 0;
    }
    Job *job = &mJobs[mJob++];
    if (!ionReserve(&job->stream, size + 256))
        return false;
    memcpy(job->stream->virt, data, size);
    memset(job->stream->virt + size, 0, 64);

    mRegs.clear();
    mRegs.openPicture(0x100);
    mRegs.setPicture(CUR_PICTURE, mMemory, cur);
    mRegs.read(STATUS);
    mRegs.write(MAINCTL, MAIN_MPEG4 | (mVol.mpegQuant ? MAIN_QUANT_MPEG : MAIN_QUANT_H263) |
                         (mVol.quarterPel ? MAIN_QPEL : 0));
    mRegs.read(MAINCTL);
    mRegs.write(FRAMESIZE, mMbWidth << 4 | mMbHeight << 20);
    mRegs.write(DBLK_QNT, 0);
    mRegs.write(DBLK_OUT, 0x10);
    mRegs.write(DBLK_OFFSET, 0);
    for (int i = 0; i < 128; i += 4) {
        uint32_t v;
        memcpy(&v, i < 64 ? mVol.intraMatrix + i : mVol.interMatrix + i - 64, 4);
        mRegs.write(INTRA_MATRIX + i, __builtin_bswap32(v));
    }
    mRegs.write(VCCACHECTL, cur.yuv->phys & 0xf0000000);
    mRegs.setPicture(0, mMemory, past);
    if (b)
        mRegs.setPicture(1, mMemory, *mFuture.pic);

    mRegs.resetStream();
    mRegs.resetStream();
    mRegs.write(SINT_DMA_BASE, job->stream->phys);
    mRegs.write(SINT_DMA_END, job->stream->phys + job->stream->size - 1);
    mRegs.resetStream();
    mRegs.write(SINT_DMA_ADDR, job->stream->phys);
    mRegs.write(SINT_DMA_LEN, size);
    for (unsigned bits = 8 + vop.headerBits; bits;) {
        const unsigned part = std::min(bits, 32u);
        mRegs.write(SINT_GET_SYMB, part);
        mRegs.read(SINT_GET_SYMB);
        bits -= part;
    }
    mRegs.write(WPRD_PIC, 0x200200 | (b ? 0 : vop.rounding));
    mRegs.write(WPRD_BOTTOM_PIC, 0x200200);
    mRegs.write(WPRD_BACK_PIC, 0x200);
    mRegs.write(SINT_TOP_BASE, mTopContext->phys);
    mRegs.write(SINT_CTX_INIT, (mMbWidth - 1) << 16);
    mRegs.write(SINT_CTL, 0x10002100);
    mRegs.write(SINT_REF_MAP, 0);
    if (b) {
        mRegs.write(SINT_REF_MAP + 4, 1);
        setTimes(ticks);
    } else if (vop.type == VOP_S) {
        mRegs.write(SINT_WARP, (uint16_t)(vop.warp[0][0] << mVol.quarterPel) |
                               (uint32_t)(vop.warp[0][1] << mVol.quarterPel) << 16);
    }

    memcpy(job->program->virt, &mFirmware[0], VCE_DATA_SIZE);
    fillState(vop, size, job->program->virt + VCE_STATE);

    VceLaunch launch = {};
    launch.dataSize = VCE_DATA_SIZE;
    launch.data = job->program->phys;
    launch.codeSize = VCE_CODE_SIZE;
    launch.code = job->program->phys + VCE_DATA_SIZE;
    launch.start = VCE_START;
    launch.endCode = VCE_END;
    launch.dataOut = job->program->phys + 0x5000;
    if (!mRegs.submit(mVce, &launch, &mFirmware[VCE_DATA_SIZE / 4]))
        return false;
    vceEndPicture(mVce);
    return true;
}

/* ---- the way out ---- */

void Mpeg4Decoder::show(const std::shared_ptr<HwPicture> &pic)
{
    VideoFrame f;
    f.pic = pic;
    f.stride = mMemory.stride();
    f.lumaSize = mMemory.lumaSize();
    f.width = mMbWidth * 16;
    f.height = mMbHeight * 16;
    f.cropLeft = f.cropTop = 0;
    f.cropWidth = mVol.width;
    f.cropHeight = mVol.height;
    f.monochrome = false;
    f.time = mLastTime;
    if (!mTimes.empty()) {
        f.time = *mTimes.begin();
        mTimes.erase(mTimes.begin());
    }
    mLastTime = f.time;
    mOutput.push_back(f);
}

void Mpeg4Decoder::showWaiting()
{
    if (mWaiting && mFuture.pic)
        show(mFuture.pic);
    mWaiting = false;
}

bool Mpeg4Decoder::getFrame(VideoFrame *frame)
{
    if (mOutput.empty())
        return false;
    *frame = mOutput.front();
    mOutput.pop_front();
    return true;
}

void Mpeg4Decoder::drain()
{
    showWaiting();
}

void Mpeg4Decoder::flush()
{
    wait();
    mTimeBase = mLastTimeBase = 0;
    mFieldDistance = 0;
    mFieldMotion = false;
    mPast = mFuture = Reference();
    mReorder = !mVol.lowDelay;
    mWaiting = false;
    mInBuffer = 0;
    mSkipEmpty = false;
    mTimes.clear();
    mLastTime = 0;
    mOutput.clear();
}

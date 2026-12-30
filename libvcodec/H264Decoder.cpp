/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "h264dec"

#include <string.h>

#include <algorithm>

#include <cutils/log.h>

#include "H264Decoder.h"

H264Decoder::H264Decoder() :
    mPpss(256), mSps(), mDpbSize(0), mReorder(0), mErrors(0), mTime(0),
    mPrevPocMsb(0), mPrevPocLsb(0), mPrevFrameNum(0), mPrevRefFrameNum(0), mFrameNumOffset(0),
    mPrevReset(false), mStarted(false)
{
    for (Sps &s : mSpss)
        s = Sps();
}

H264Decoder::~H264Decoder()
{
    mHw.wait();
}

bool H264Decoder::init(const char *firmware)
{
    return mHw.init(firmware);
}

/* ---- sequence ---- */

static unsigned dpbFrames(const Sps &s)
{
    static const struct { uint8_t level; uint32_t mbs; } kMax[] = {
        { 9, 396 }, { 10, 396 }, { 11, 900 }, { 12, 2376 }, { 13, 2376 }, { 20, 2376 },
        { 21, 4752 }, { 22, 8100 }, { 30, 8100 }, { 31, 18000 }, { 32, 20480 }, { 40, 32768 },
        { 41, 32768 }, { 42, 34816 }, { 50, 110400 }, { 51, 184320 }, { 52, 184320 },
    };
    uint32_t mbs = 184320;
    for (const auto &m : kMax) {
        if (s.level <= m.level) {
            mbs = m.mbs;
            break;
        }
    }
    /* 1b */
    if (s.level == 11 && s.constraint3 && (s.profile == 66 || s.profile == 77 || s.profile == 88))
        mbs = 396;
    unsigned frames = std::min<unsigned>(mbs / (s.mbWidth * s.mbHeight), 16);
    if (s.maxDecFrameBuffering >= 0)
        frames = s.maxDecFrameBuffering;
    return std::max<unsigned>(std::max<unsigned>(frames, s.maxRefFrames), 1);
}

bool H264Decoder::activate(const Sps &sps)
{
    if (!mSps.valid || !mSps.sameSize(sps)) {
        if (sps.mbWidth > 120 || sps.mbHeight > 120) {
            ALOGE("%ux%u is too large", sps.mbWidth * 16, sps.mbHeight * 16);
            return false;
        }
        showAll();
        mDpb.clear();
        if (!mHw.configure(sps))
            return false;
        /* what is still in use goes when it comes back */
        if (mFree)
            for (HwPicture *p : *mFree)
                H264Hw::freePicture(p);
        mFree = std::shared_ptr<std::vector<HwPicture *>>(new std::vector<HwPicture *>(),
                [](std::vector<HwPicture *> *list) {
            for (HwPicture *p : *list)
                H264Hw::freePicture(p);
            delete list;
        });
    }
    mSps = sps;
    mDpbSize = dpbFrames(sps);
    mReorder = sps.reorderFrames >= 0 ? sps.reorderFrames : sps.pocType == 2 ? 0 : mDpbSize;
    return true;
}

std::shared_ptr<HwPicture> H264Decoder::newMemory()
{
    HwPicture *pic;
    if (!mFree->empty()) {
        pic = mFree->back();
        mFree->pop_back();
    } else {
        pic = mHw.allocPicture();
        if (!pic)
            return std::shared_ptr<HwPicture>();
    }
    std::weak_ptr<std::vector<HwPicture *>> home = mFree;
    return std::shared_ptr<HwPicture>(pic, [home](HwPicture *p) {
        std::shared_ptr<std::vector<HwPicture *>> list = home.lock();
        if (list)
            list->push_back(p);
        else
            H264Hw::freePicture(p);
    });
}

/* ---- input ---- */

void H264Decoder::nal(const uint8_t *data, size_t size, int64_t time)
{
    if (size < 2 || data[0] & 0x80)
        return;
    Slice s;
    uint8_t id;
    switch (data[0] & 0x1f) {
    case 1:
    case 5: {
        unescapeNal(data, size, &s.nal);
        if (!parseSliceHeader(s.nal, mSpss, &mPpss[0], &s.header)) {
            ALOGW("broken slice header");
            ++mErrors;
            return;
        }
        if (s.header.redundantPicCount)
            return;
        if (!mSlices.empty() &&
                s.header.firstOfPicture(mSlices[0].header, mSpss[s.header.sps]))
            endPicture();
        if (mSlices.empty())
            mTime = time;
        mSlices.push_back(std::move(s));
        break;
    }
    case 7: {
        endPicture();
        unescapeNal(data, size, &s.nal);
        Sps sps;
        if (parseSps(s.nal, &id, &sps))
            mSpss[id] = sps;
        else
            ++mErrors;
        break;
    }
    case 8: {
        endPicture();
        unescapeNal(data, size, &s.nal);
        Pps pps;
        if (parsePps(s.nal, mSpss, &id, &pps))
            mPpss[id] = pps;
        else
            ++mErrors;
        break;
    }
    case 9:
    case 10:
    case 11:
        endPicture();
        break;
    }
}

/* ---- picture order count, 8.2.1 ---- */

void H264Decoder::computePoc(const SliceHeader &h, int32_t poc[2])
{
    int32_t maxFrameNum = 1 << mSps.log2MaxFrameNum;
    if (mSps.pocType == 0) {
        int32_t prevMsb = h.idr ? 0 : mPrevPocMsb, prevLsb = h.idr ? 0 : mPrevPocLsb;
        int32_t lsb = h.pocLsb, max = 1 << mSps.log2MaxPocLsb, msb = prevMsb;
        if (lsb < prevLsb && prevLsb - lsb >= max / 2)
            msb += max;
        else if (lsb > prevLsb && lsb - prevLsb > max / 2)
            msb -= max;
        poc[0] = msb + lsb;
        poc[1] = poc[0] + h.deltaPocBottom;
        if (h.nalRefIdc) {
            mPrevPocMsb = msb;
            mPrevPocLsb = lsb;
        }
        return;
    }
    int32_t offset = mPrevReset ? 0 : mFrameNumOffset;
    int32_t prevNum = mPrevReset ? 0 : mPrevFrameNum;
    if (h.idr)
        offset = 0;
    else if (prevNum > h.frameNum)
        offset += maxFrameNum;
    mFrameNumOffset = offset;
    if (mSps.pocType == 2) {
        poc[0] = poc[1] = h.idr ? 0 : 2 * (offset + h.frameNum) - !h.nalRefIdc;
        return;
    }
    int32_t cycle = mSps.offsetForRefFrame.size(), expected = 0;
    int32_t absNum = cycle ? offset + h.frameNum : 0;
    if (!h.nalRefIdc && absNum > 0)
        --absNum;
    if (absNum > 0) {
        int32_t sum = 0;
        for (int32_t o : mSps.offsetForRefFrame)
            sum += o;
        expected = (absNum - 1) / cycle * sum;
        for (int i = 0; i <= (absNum - 1) % cycle; ++i)
            expected += mSps.offsetForRefFrame[i];
    }
    if (!h.nalRefIdc)
        expected += mSps.offsetForNonRefPic;
    poc[0] = expected + h.deltaPoc[0];
    poc[1] = poc[0] + mSps.offsetForTopToBottom + h.deltaPoc[1];
}

/* ---- reference pictures, 8.2.4 and 8.2.5 ---- */

void H264Decoder::slideWindow()
{
    unsigned count = 0;
    Picture *oldest = NULL;
    for (const PictureRef &p : mDpb) {
        if (!p->reference)
            continue;
        ++count;
        if (p->longIndex < 0 && (!oldest || p->picNum < oldest->picNum))
            oldest = p.get();
    }
    if (count >= std::max<unsigned>(mSps.maxRefFrames, 1) && oldest)
        oldest->reference = false;
}

/* numbers of the short term pictures as seen from a frame number */
static int32_t picNumber(int32_t frameNum, int32_t current, int32_t max)
{
    return frameNum > current ? frameNum - max : frameNum;
}

void H264Decoder::fillFrameNumGap(const SliceHeader &h)
{
    int32_t max = 1 << mSps.log2MaxFrameNum;
    int32_t prev = mPrevReset ? 0 : mPrevRefFrameNum;
    if (h.idr || h.frameNum == prev || h.frameNum == (prev + 1) % max)
        return;
    if (!mSps.gapsAllowed) {
        ALOGW("frames are missing: %d follows %d", h.frameNum, prev);
        ++mErrors;
    }
    /* what stands in for the missing ones */
    PictureRef last;
    for (const PictureRef &p : mDpb)
        if (p->reference && p->longIndex < 0 && (!last || p->picNum > last->picNum))
            last = p;
    if (!last)
        return;
    int32_t missing = (h.frameNum - prev - 1 + max) % max;
    int32_t skip = std::max<int32_t>(0, missing - mSps.maxRefFrames);
    for (int32_t i = skip; i < missing; ++i) {
        int32_t num = (prev + 1 + i) % max;
        for (const PictureRef &p : mDpb)
            p->picNum = picNumber(p->frameNum, num, max);
        slideWindow();
        PictureRef p(new Picture(*last));
        p->frameNum = p->picNum = num;
        p->reference = true;
        p->waiting = false;
        p->slot = -1;
        store(p);
        mPrevRefFrameNum = num;
    }
}

void H264Decoder::modifyList(const SliceHeader &h, int l, std::vector<PictureRef> *list)
{
    int32_t max = 1 << mSps.log2MaxFrameNum, pred = h.frameNum;
    size_t at = 0, count = h.refCount[l];
    for (const RefMod &m : h.mods[l]) {
        if (at >= count)
            break;
        PictureRef found;
        if (m.op == 2) {
            for (const PictureRef &p : mDpb)
                if (p->reference && p->longIndex == (int)m.value)
                    found = p;
        } else {
            int32_t diff = m.value + 1;
            pred = (pred + (m.op ? diff : max - diff)) % max;
            int32_t num = pred > h.frameNum ? pred - max : pred;
            for (const PictureRef &p : mDpb)
                if (p->reference && p->longIndex < 0 && p->picNum == num)
                    found = p;
        }
        if (!found) {
            ++mErrors;
            continue;
        }
        list->insert(list->begin() + at, found);
        ++at;
        /* and take it out of where it was */
        for (size_t i = at; i < list->size(); ++i) {
            if ((*list)[i] == found) {
                list->erase(list->begin() + i);
                break;
            }
        }
        if (list->size() > count)
            list->resize(count);
    }
}

void H264Decoder::buildLists(const Slice &s, int32_t poc, uint8_t refs[2][32])
{
    const SliceHeader &h = s.header;
    memset(refs, H264_NO_REF, 64);
    if (h.type == SLICE_I)
        return;

    std::vector<PictureRef> shorts, longs, lists[2];
    for (const PictureRef &p : mDpb)
        if (p->reference)
            (p->longIndex < 0 ? shorts : longs).push_back(p);
    std::sort(longs.begin(), longs.end(), [](const PictureRef &a, const PictureRef &b) {
        return a->longIndex < b->longIndex;
    });
    if (h.type == SLICE_P) {
        std::sort(shorts.begin(), shorts.end(), [](const PictureRef &a, const PictureRef &b) {
            return a->picNum > b->picNum;
        });
        lists[0] = shorts;
        lists[0].insert(lists[0].end(), longs.begin(), longs.end());
    } else {
        for (int l = 0; l < 2; ++l) {
            /* nearest first: the past for list 0, the future for list 1 */
            std::sort(shorts.begin(), shorts.end(), [=](const PictureRef &a, const PictureRef &b) {
                bool pastA = a->order() <= poc, pastB = b->order() <= poc;
                if (pastA != pastB)
                    return l ? pastB : pastA;
                return pastA ? a->order() > b->order() : a->order() < b->order();
            });
            lists[l] = shorts;
            lists[l].insert(lists[l].end(), longs.begin(), longs.end());
        }
        if (lists[1].size() > 1 && lists[0] == lists[1])
            std::swap(lists[1][0], lists[1][1]);
    }
    for (int l = 0; l < (h.type == SLICE_B ? 2 : 1); ++l) {
        if (lists[l].size() > h.refCount[l])
            lists[l].resize(h.refCount[l]);
        modifyList(h, l, &lists[l]);
        uint8_t slot = H264_NO_REF;
        for (int i = 0; i < 32; ++i) {
            if (i < (int)lists[l].size())
                slot = lists[l][i]->slot;
            refs[l][i] = slot;
        }
    }
}

void H264Decoder::mark(const SliceHeader &h, Picture *cur)
{
    cur->reference = true;
    if (h.idr) {
        for (const PictureRef &p : mDpb)
            p->reference = false;
        if (h.longTermReference)
            cur->longIndex = 0;
        return;
    }
    if (!h.adaptiveMarking) {
        slideWindow();
        return;
    }
    for (const RefMod &m : h.marking) {
        int32_t num = h.frameNum - ((m.value & 0xffff) + 1);
        int value = m.value & 0xffff;
        for (const PictureRef &p : mDpb) {
            if (!p->reference)
                continue;
            bool isLong = p->longIndex >= 0;
            switch (m.op) {
            case 1:
                if (!isLong && p->picNum == num)
                    p->reference = false;
                break;
            case 2:
                if (isLong && p->longIndex == value)
                    p->reference = false;
                break;
            case 3:
                if (isLong && p->longIndex == (int)(m.value >> 16))
                    p->reference = false;
                break;
            case 4:
                if (isLong && p->longIndex >= value)
                    p->reference = false;
                break;
            case 5:
                p->reference = false;
                break;
            case 6:
                if (isLong && p->longIndex == value)
                    p->reference = false;
                break;
            }
        }
        if (m.op == 3) {
            for (const PictureRef &p : mDpb)
                if (p->reference && p->longIndex < 0 && p->picNum == num)
                    p->longIndex = m.value >> 16;
        } else if (m.op == 5) {
            cur->longIndex = -1;
        } else if (m.op == 6) {
            cur->longIndex = value;
        }
    }
    /* a broken stream must not fill all slots */
    unsigned count = 0;
    for (const PictureRef &p : mDpb)
        count += p->reference;
    if (count >= H264_SLOTS)
        slideWindow();
}

/* ---- decoded picture buffer, C.4 ---- */

void H264Decoder::removeUnused()
{
    mDpb.erase(std::remove_if(mDpb.begin(), mDpb.end(), [](const PictureRef &p) {
        return !p->reference && !p->waiting;
    }), mDpb.end());
}

H264Decoder::PictureRef H264Decoder::nextToShow()
{
    PictureRef next;
    for (const PictureRef &p : mDpb)
        if (p->waiting && (!next || p->order() < next->order()))
            next = p;
    return next;
}

void H264Decoder::show(const PictureRef &p)
{
    H264Frame f;
    f.pic = p->hw;
    f.stride = mHw.stride();
    f.lumaSize = mHw.lumaSize();
    f.width = mSps.mbWidth * 16;
    f.height = mSps.mbHeight * 16;
    f.cropLeft = mSps.cropLeft;
    f.cropTop = mSps.cropTop;
    f.cropWidth = f.width - mSps.cropLeft - mSps.cropRight;
    f.cropHeight = f.height - mSps.cropTop - mSps.cropBottom;
    f.monochrome = !mSps.chromaFormat;
    f.time = p->time;
    mOutput.push_back(f);
    p->waiting = false;
}

void H264Decoder::showAll()
{
    while (PictureRef p = nextToShow())
        show(p);
}

void H264Decoder::store(const PictureRef &pic)
{
    removeUnused();
    while (mDpb.size() >= mDpbSize) {
        PictureRef next = nextToShow();
        if (!next)
            break;
        if (!pic->reference && pic->waiting && pic->order() < next->order()) {
            show(pic);
            return;
        }
        show(next);
        removeUnused();
    }
    if (pic->reference) {
        uint32_t used = 0;
        for (const PictureRef &p : mDpb)
            if (p->slot >= 0 && p->reference)
                used |= 1u << p->slot;
        pic->slot = __builtin_ctz(~used);
        if (pic->slot >= H264_SLOTS) {
            pic->slot = -1;
            pic->reference = false;
        }
    }
    mDpb.push_back(pic);

    unsigned waiting = 0;
    for (const PictureRef &p : mDpb)
        waiting += p->waiting;
    for (; waiting > mReorder; --waiting)
        show(nextToShow());
    removeUnused();
}

/* ---- pictures ---- */

void H264Decoder::endPicture()
{
    if (mSlices.empty())
        return;
    std::vector<Slice> slices;
    slices.swap(mSlices);
    const SliceHeader &h = slices[0].header;

    if (h.field || h.mbaff) {
        ALOGE("interlaced video is not supported");
        ++mErrors;
        return;
    }
    if (h.idr || !mSps.valid) {
        if (!activate(mSpss[h.sps])) {
            ++mErrors;
            return;
        }
    }
    bool intra = true;
    for (const Slice &s : slices)
        intra = intra && s.header.type == SLICE_I;
    if (!mStarted && !intra)
        return;         /* nothing to predict from */
    mStarted = true;

    fillFrameNumGap(h);
    PictureRef cur(new Picture());
    cur->slot = cur->longIndex = -1;
    cur->frameNum = cur->picNum = h.frameNum;
    cur->time = mTime;
    computePoc(h, cur->poc);
    cur->hw = newMemory();
    if (!cur->hw) {
        ++mErrors;
        return;
    }

    HwRef refs[H264_SLOTS];
    memset(refs, 0, sizeof(refs));
    for (const PictureRef &p : mDpb) {
        p->picNum = picNumber(p->frameNum, h.frameNum, 1 << mSps.log2MaxFrameNum);
        if (!p->reference || p->slot < 0)
            continue;
        HwRef &r = refs[p->slot];
        r.pic = p->hw.get();
        r.longTerm = p->longIndex >= 0;
        r.poc[0] = p->poc[0];
        r.poc[1] = p->poc[1];
    }

    mHw.beginPicture(cur->hw.get(), cur->poc, h.nalRefIdc, refs);
    for (size_t i = 0; i < slices.size(); ++i) {
        const Slice &s = slices[i];
        HwSlice hs;
        hs.header = &s.header;
        hs.pps = &mPpss[s.header.pps];
        hs.sps = &mSps;
        hs.nal = &s.nal;
        hs.last = i + 1 == slices.size();
        hs.endMb = hs.last ? mSps.mbWidth * mSps.mbHeight : slices[i + 1].header.firstMb;
        if (hs.endMb <= s.header.firstMb) {
            ++mErrors;
            continue;
        }
        buildLists(s, cur->order(), hs.refs);
        if ((s.header.type != SLICE_I && hs.refs[0][0] == H264_NO_REF) ||
                (s.header.type == SLICE_B && hs.refs[1][0] == H264_NO_REF) ||
                !mHw.decode(hs))
            ++mErrors;
    }
    mHw.endPicture();

    bool reset = false;
    for (const RefMod &m : h.marking)
        reset = reset || m.op == 5;
    if (h.idr || reset) {
        if (h.idr && h.noOutputOfPriorPics)
            for (const PictureRef &p : mDpb)
                p->waiting = false;
        showAll();
    }
    if (h.nalRefIdc)
        mark(h, cur.get());
    if (reset) {
        /* from now on as if it had been the first */
        int32_t base = cur->order();
        cur->poc[0] -= base;
        cur->poc[1] -= base;
        cur->frameNum = 0;
        mPrevPocMsb = 0;
        mPrevPocLsb = cur->poc[0];
    }
    mPrevReset = reset;
    mPrevFrameNum = h.frameNum;
    if (h.nalRefIdc)
        mPrevRefFrameNum = h.frameNum;
    cur->waiting = true;
    store(cur);
}

void H264Decoder::drain()
{
    endPicture();
    showAll();
    removeUnused();
}

void H264Decoder::flush()
{
    mSlices.clear();
    mHw.wait();
    mDpb.clear();
    mOutput.clear();
    mPrevPocMsb = mPrevPocLsb = 0;
    mPrevFrameNum = mPrevRefFrameNum = mFrameNumOffset = 0;
    mPrevReset = false;
    mStarted = false;
}

bool H264Decoder::getFrame(H264Frame *frame)
{
    if (mOutput.empty())
        return false;
    *frame = mOutput.front();
    mOutput.pop_front();
    return true;
}

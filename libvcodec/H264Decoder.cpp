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
    mPpss(256), mSps(), mDpbSize(0), mReorder(0), mErrors(0), mUnsupported(false), mTime(0),
    mPrevPocMsb(0), mPrevPocLsb(0), mPrevFrameNum(0), mPrevRefFrameNum(0), mFrameNumOffset(0),
    mPrevReset(false), mStarted(false), mOpenStart(false), mStartPoc(0)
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
        if (sps.mbWidth > 120 || sps.mbHeight > 120 || sps.mbWidth * sps.mbHeight > 8704) {
            ALOGE("%ux%u is too large", sps.mbWidth * 16, sps.mbHeight * 16);
            mUnsupported = true;
            return false;
        }
        showAll();
        mDpb.clear();
        if (!mHw.configure(sps))
            return false;
        /* what is still in use goes when it comes back */
        mFree = std::make_shared<Pool>();
    }
    mSps = sps;
    mDpbSize = dpbFrames(sps);
    mReorder = sps.reorderFrames >= 0 ? sps.reorderFrames : sps.pocType == 2 ? 0 : mDpbSize;
    return true;
}

H264Decoder::Pool::~Pool()
{
    for (HwPicture *p : pics)
        H264Hw::freePicture(p);
}

std::shared_ptr<HwPicture> H264Decoder::newMemory()
{
    HwPicture *pic = NULL;
    {
        std::lock_guard<std::mutex> l(mFree->lock);
        if (!mFree->pics.empty()) {
            pic = mFree->pics.back();
            mFree->pics.pop_back();
        }
    }
    if (!pic)
        pic = mHw.allocPicture();
    if (!pic)
        return std::shared_ptr<HwPicture>();
    std::weak_ptr<Pool> home = mFree;
    return std::shared_ptr<HwPicture>(pic, [home](HwPicture *p) {
        std::shared_ptr<Pool> pool = home.lock();
        if (pool) {
            std::lock_guard<std::mutex> l(pool->lock);
            pool->pics.push_back(p);
        } else {
            H264Hw::freePicture(p);
        }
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
        mUnsupported = true;
        for (const Sps &known : mSpss)
            if (known.valid)
                mUnsupported = false;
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

void H264Decoder::computePoc(const SliceHeader &h, Picture *pic)
{
    int32_t maxFrameNum = 1 << mSps.log2MaxFrameNum, top, bottom;
    if (mSps.pocType == 0) {
        int32_t prevMsb = h.idr ? 0 : mPrevPocMsb, prevLsb = h.idr ? 0 : mPrevPocLsb;
        int32_t lsb = h.pocLsb, max = 1 << mSps.log2MaxPocLsb, msb = prevMsb;
        if (lsb < prevLsb && prevLsb - lsb >= max / 2)
            msb += max;
        else if (lsb > prevLsb && lsb - prevLsb > max / 2)
            msb -= max;
        top = msb + lsb;
        bottom = top + h.deltaPocBottom;
        if (h.nalRefIdc) {
            mPrevPocMsb = msb;
            mPrevPocLsb = lsb;
        }
    } else {
        int32_t offset = mPrevReset ? 0 : mFrameNumOffset;
        int32_t prevNum = mPrevReset ? 0 : mPrevFrameNum;
        if (h.idr)
            offset = 0;
        else if (prevNum > h.frameNum)
            offset += maxFrameNum;
        mFrameNumOffset = offset;
        if (mSps.pocType == 2) {
            top = bottom = h.idr ? 0 : 2 * (offset + h.frameNum) - !h.nalRefIdc;
        } else {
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
            top = expected + h.deltaPoc[0];
            bottom = top + mSps.offsetForTopToBottom + h.deltaPoc[1];
        }
    }
    if (!h.field || !h.bottom)
        pic->poc[0] = top;
    if (!h.field || h.bottom)
        pic->poc[1] = bottom;
    /* a lonely field: whatever asks for the other one gets this */
    if (h.field && !pic->fields)
        pic->poc[!h.bottom] = pic->poc[h.bottom];
}

/* ---- reference pictures, 8.2.4 and 8.2.5 ---- */

void H264Decoder::slideWindow()
{
    unsigned count = 0;
    Picture *oldest = NULL;
    for (const PictureRef &p : mDpb) {
        if (!p->reference() || p == mField)
            continue;
        ++count;
        if (p->shortRef && (!oldest || p->wrap < oldest->wrap))
            oldest = p.get();
    }
    if (count >= std::max<unsigned>(mSps.maxRefFrames, 1) && oldest)
        oldest->shortRef = 0;
}

void H264Decoder::updateWraps(int32_t frameNum)
{
    for (const PictureRef &p : mDpb)
        p->wrap = p->frameNum > frameNum ? p->frameNum - (1 << mSps.log2MaxFrameNum) :
                                           p->frameNum;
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
    updateWraps(prev);
    for (const PictureRef &p : mDpb)
        if (p->shortRef && (!last || p->wrap > last->wrap))
            last = p;
    if (!last)
        return;
    int32_t missing = (h.frameNum - prev - 1 + max) % max;
    int32_t skip = std::max<int32_t>(0, missing - mSps.maxRefFrames);
    for (int32_t i = skip; i < missing; ++i) {
        int32_t num = (prev + 1 + i) % max;
        updateWraps(num);
        slideWindow();
        PictureRef p(new Picture(*last));
        p->frameNum = p->wrap = num;
        p->shortRef = p->fields = FRAME;
        p->longRef = 0;
        p->waiting = p->open = false;
        makeRoom(p);
        store(p);
        mPrevRefFrameNum = mPrevFrameNum = num;
    }
}

/* fields of the frames in turns, starting with this parity: 8.2.4.2.5 */
void H264Decoder::addFields(const std::vector<PictureRef> &frames, bool isLong, uint8_t parity,
                            RefList *list)
{
    size_t at[2] = { 0, 0 };
    for (bool found = true, other = false; found; other = !other) {
        found = false;
        /* when one kind is used up the rest of the other follows */
        for (int tries = 0; tries < 2 && !found; ++tries, other = found ? other : !other) {
            uint8_t want = other ? parity ^ FRAME : parity;
            for (size_t &i = at[other]; i < frames.size() && !found; ++i) {
                if ((isLong ? frames[i]->longRef : frames[i]->shortRef) & want) {
                    Ref r = { frames[i], want };
                    list->push_back(r);
                    found = true;
                }
            }
            if (found)
                break;
        }
    }
}

void H264Decoder::modifyList(const SliceHeader &h, int l, RefList *list)
{
    int32_t max = 1 << (mSps.log2MaxFrameNum + h.field);
    int32_t current = h.field ? 2 * h.frameNum + 1 : h.frameNum, pred = current;
    uint8_t same = h.field ? h.bottom ? BOTTOM : TOP : FRAME;
    size_t at = 0, count = h.refCount[l];
    for (const RefMod &m : h.mods[l]) {
        if (at >= count)
            break;
        int32_t num = m.value;
        if (m.op != 2) {
            int32_t diff = m.value + 1;
            pred = (pred + (m.op ? diff : max - diff)) % max;
            num = pred > current ? pred - max : pred;
        }
        uint8_t fields = same;
        if (h.field) {
            if (!(num & 1))
                fields ^= FRAME;
            num >>= 1;
        }
        Ref found = { PictureRef(), fields };
        for (const PictureRef &p : mDpb) {
            if (m.op == 2 ? (p->longRef & fields) == fields && p->longIndex == num :
                            (p->shortRef & fields) == fields && p->wrap == num)
                found.pic = p;
        }
        if (!found.pic) {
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

    /* frames count if both fields do, for fields any will do */
    std::vector<PictureRef> shorts, longs;
    for (const PictureRef &p : mDpb) {
        if (h.field ? p->shortRef : p->shortRef == FRAME)
            shorts.push_back(p);
        if (h.field ? p->longRef : p->longRef == FRAME)
            longs.push_back(p);
    }
    std::sort(longs.begin(), longs.end(), [](const PictureRef &a, const PictureRef &b) {
        return a->longIndex < b->longIndex;
    });

    RefList lists[2];
    int count = h.type == SLICE_B ? 2 : 1;
    for (int l = 0; l < count; ++l) {
        if (h.type == SLICE_P) {
            std::sort(shorts.begin(), shorts.end(), [](const PictureRef &a, const PictureRef &b) {
                return a->wrap > b->wrap;
            });
        } else {
            /* nearest first: the past for list 0, the future for list 1 */
            std::sort(shorts.begin(), shorts.end(), [=](const PictureRef &a, const PictureRef &b) {
                bool pastA = a->order() <= poc, pastB = b->order() <= poc;
                if (pastA != pastB)
                    return l ? pastB : pastA;
                return pastA ? a->order() > b->order() : a->order() < b->order();
            });
        }
        if (h.field) {
            uint8_t parity = h.bottom ? BOTTOM : TOP;
            addFields(shorts, false, parity, &lists[l]);
            addFields(longs, true, parity, &lists[l]);
        } else {
            for (const auto &frames : { shorts, longs }) {
                for (const PictureRef &p : frames) {
                    Ref r = { p, FRAME };
                    lists[l].push_back(r);
                }
            }
        }
    }
    if (lists[1].size() > 1 && lists[0] == lists[1])
        std::swap(lists[1][0], lists[1][1]);

    for (int l = 0; l < count; ++l) {
        if (lists[l].size() > h.refCount[l])
            lists[l].resize(h.refCount[l]);
        modifyList(h, l, &lists[l]);
        uint8_t ref = H264_NO_REF;
        for (int i = 0; i < 32; ++i) {
            if (i < (int)lists[l].size())
                ref = lists[l][i].pic->slot | (lists[l][i].fields == BOTTOM ? H264_REF_BOTTOM : 0);
            refs[l][i] = ref;
        }
    }
}

void H264Decoder::mark(const SliceHeader &h, Picture *cur)
{
    uint8_t self = h.field ? h.bottom ? BOTTOM : TOP : FRAME;
    if (h.idr) {
        for (const PictureRef &p : mDpb)
            if (p.get() != cur)
                p->shortRef = p->longRef = 0;
        cur->longIndex = 0;
        (h.longTermReference ? cur->longRef : cur->shortRef) |= self;
        return;
    }
    if (!h.adaptiveMarking) {
        /* the second field goes with the first */
        if (!(cur->shortRef & ~self))
            slideWindow();
        cur->shortRef |= self;
        return;
    }
    bool toLong = false;
    int32_t current = h.field ? 2 * h.frameNum + 1 : h.frameNum;
    for (const RefMod &m : h.marking) {
        int32_t value = m.value & 0xffff, num = m.op == 2 ? value : current - (value + 1);
        int index = m.op == 3 ? m.value >> 16 : value;
        /* the fields that operations 1 to 3 are about */
        uint8_t fields = self;
        if (h.field) {
            if (!(num & 1))
                fields ^= FRAME;
            num >>= 1;
        }
        PictureRef target;
        for (const PictureRef &p : mDpb) {
            if (m.op == 2 ? p->longRef & fields && p->longIndex == num :
                            p->shortRef & fields && p->wrap == num)
                target = p;
        }
        switch (m.op) {
        case 1:
            if (target)
                target->shortRef &= ~fields;
            break;
        case 2:
            if (target)
                target->longRef &= ~fields;
            break;
        case 3:
            for (const PictureRef &p : mDpb)
                if (p->longRef && p->longIndex == index && p != target)
                    p->longRef = 0;
            if (target) {
                if (target->longRef && target->longIndex != index)
                    target->longRef = 0;
                target->longIndex = index;
                target->shortRef &= ~fields;
                target->longRef |= fields;
            }
            break;
        case 4:
            for (const PictureRef &p : mDpb)
                if (p->longIndex >= index)
                    p->longRef = 0;
            break;
        case 5:
            for (const PictureRef &p : mDpb)
                p->shortRef = p->longRef = 0;
            break;
        case 6:
            for (const PictureRef &p : mDpb)
                if (p->longRef && p->longIndex == index && p.get() != cur)
                    p->longRef = 0;
            toLong = true;
            cur->longIndex = index;
            break;
        }
    }
    (toLong ? cur->longRef : cur->shortRef) |= self;
    /* a broken stream must not fill all slots */
    unsigned count = 0;
    for (const PictureRef &p : mDpb)
        count += p->reference() && p.get() != cur;
    if (count >= H264_SLOTS)
        slideWindow();
}

/* ---- decoded picture buffer, C.4 ---- */

void H264Decoder::removeUnused()
{
    mDpb.erase(std::remove_if(mDpb.begin(), mDpb.end(), [](const PictureRef &p) {
        return !p->reference() && !p->waiting && !p->open;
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

/* a place in the buffer, and a slot if others may refer to it */
void H264Decoder::makeRoom(const PictureRef &pic)
{
    removeUnused();
    while (mDpb.size() >= mDpbSize) {
        PictureRef next = nextToShow();
        if (!next)
            break;
        /* nobody needs it later, and it is the next one anyway */
        if (!pic->reference() && !pic->open && pic->waiting && pic->order() < next->order())
            break;
        show(next);
        removeUnused();
    }
    pic->slot = -1;
    if (!pic->reference())
        return;
    uint32_t used = 0;
    for (const PictureRef &p : mDpb)
        if (p->slot >= 0 && p->reference())
            used |= 1u << p->slot;
    if ((used & 0xffff) != 0xffff)
        pic->slot = __builtin_ctz(~used);
    else
        pic->shortRef = pic->longRef = 0;
}

void H264Decoder::store(const PictureRef &pic)
{
    mDpb.push_back(pic);
    limitDelay();
}

void H264Decoder::limitDelay()
{
    unsigned waiting = 0;
    for (const PictureRef &p : mDpb)
        waiting += p->waiting;
    for (; waiting > mReorder; --waiting)
        show(nextToShow());
    removeUnused();
}

/* the second field came, or it never will */
void H264Decoder::closeField()
{
    if (!mField)
        return;
    mField->open = false;
    mField->waiting = true;
    mField.reset();
    limitDelay();
}

/* ---- pictures ---- */

void H264Decoder::endPicture()
{
    if (mSlices.empty())
        return;
    std::vector<Slice> slices;
    slices.swap(mSlices);
    const SliceHeader &h = slices[0].header;
    uint8_t self = h.field ? h.bottom ? BOTTOM : TOP : FRAME;

    bool second = mField && h.field && !h.idr && mField->fields == (self ^ FRAME) &&
                  mField->frameNum == h.frameNum && (mField->slot >= 0 || !h.nalRefIdc);
    if (!second)
        closeField();
    if (h.idr || !mSps.valid || !mSps.sameSize(mSpss[h.sps])) {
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
    if (!mStarted) {
        mOpenStart = !h.idr;
        mStartPoc = INT32_MIN;
    }
    if (h.idr)
        mOpenStart = false;
    mStarted = true;

    PictureRef cur = mField;
    if (!second) {
        fillFrameNumGap(h);
        cur = PictureRef(new Picture());
        cur->slot = -1;
        cur->frameNum = cur->wrap = h.frameNum;
        cur->mbaff = h.mbaff;
        cur->time = mTime;
        cur->hw = newMemory();
        if (!cur->hw) {
            ++mErrors;
            return;
        }
    }
    computePoc(h, cur.get());
    updateWraps(h.frameNum);
    int32_t poc = h.field ? cur->poc[h.bottom] : std::min(cur->poc[0], cur->poc[1]);
    if (mOpenStart) {
        if (mStartPoc == INT32_MIN)
            mStartPoc = poc;
        else if (poc < mStartPoc && !h.nalRefIdc && !second)
            return;     /* shown before the first picture, refers to what came before that */
    }

    HwRef refs[H264_SLOTS];
    memset(refs, 0, sizeof(refs));
    for (const PictureRef &p : mDpb) {
        if (!p->reference() || p->slot < 0)
            continue;
        HwRef &r = refs[p->slot];
        r.pic = p->hw.get();
        r.longTerm = p->longRef;
        r.mbaff = p->mbaff;
        r.poc[0] = p->poc[0];
        r.poc[1] = p->poc[1];
    }

    mHw.beginPicture(cur->hw.get(), cur->poc, h.nalRefIdc, refs);
    uint32_t allMbs = mSps.mbWidth * mSps.mbHeight >> (h.field || h.mbaff);
    for (size_t i = 0; i < slices.size(); ++i) {
        const Slice &s = slices[i];
        if (s.header.sps != h.sps || s.header.mbaff != h.mbaff) {
            ++mErrors;
            continue;
        }
        HwSlice hs;
        hs.header = &s.header;
        hs.pps = &mPpss[s.header.pps];
        hs.sps = &mSps;
        hs.nal = &s.nal;
        hs.last = i + 1 == slices.size();
        hs.endMb = hs.last ? allMbs : std::min(allMbs, slices[i + 1].header.firstMb);
        if (hs.endMb <= s.header.firstMb || s.header.firstMb >= allMbs) {
            ++mErrors;
            continue;
        }
        buildLists(s, poc, hs.refs);
        if ((s.header.type != SLICE_I && hs.refs[0][0] == H264_NO_REF) ||
                (s.header.type == SLICE_B && hs.refs[1][0] == H264_NO_REF) ||
                !mHw.decode(hs))
            ++mErrors;
    }
    mHw.endPicture();
    cur->fields |= self;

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
        int32_t base = h.field ? cur->poc[h.bottom] : cur->order();
        cur->poc[0] -= base;
        cur->poc[1] -= base;
        cur->frameNum = 0;
        mPrevPocMsb = 0;
        mPrevPocLsb = h.field && h.bottom ? 0 : cur->poc[0];
    }
    mPrevReset = reset;
    mPrevFrameNum = h.frameNum;
    if (h.nalRefIdc)
        mPrevRefFrameNum = h.frameNum;

    if (second) {
        closeField();
        return;
    }
    cur->open = h.field;
    cur->waiting = !h.field;
    makeRoom(cur);
    if (h.field)
        mField = cur;
    store(cur);
}

void H264Decoder::drain()
{
    endPicture();
    closeField();
    showAll();
    removeUnused();
}

void H264Decoder::flush()
{
    mSlices.clear();
    mHw.wait();
    mField.reset();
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

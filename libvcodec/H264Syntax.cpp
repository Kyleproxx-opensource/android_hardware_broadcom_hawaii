/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "h264dec"

#include <string.h>

#include <cutils/log.h>

#include "H264Syntax.h"

/* ---- bits ---- */

uint32_t BitReader::bits(unsigned count)
{
    uint32_t v = 0;
    while (count) {
        unsigned have = 8 - (mPos & 7), take = count < have ? count : have;
        uint8_t byte = mPos < mBits ? mData[mPos >> 3] : 0;
        v = v << take | ((byte >> (have - take)) & ((1u << take) - 1));
        mPos += take;
        count -= take;
    }
    return v;
}

uint32_t BitReader::ue()
{
    unsigned zeros = 0;
    while (!bit()) {
        if (++zeros > 31 || !ok()) {
            mPos = mBits + 1;
            return 0;
        }
    }
    return (1u << zeros) - 1 + bits(zeros);
}

int32_t BitReader::se()
{
    uint32_t v = ue();
    return v & 1 ? (int32_t)((v >> 1) + 1) : -(int32_t)(v >> 1);
}

bool BitReader::moreData() const
{
    if (mPos >= mBits)
        return false;
    size_t last = mBits / 8 - 1;
    while (last && !mData[last])
        --last;
    if (!mData[last])
        return false;
    return mPos < last * 8 + 7 - __builtin_ctz(mData[last]);
}

void unescapeNal(const uint8_t *nal, size_t size, std::vector<uint8_t> *out)
{
    out->clear();
    out->reserve(size);
    while (size && !nal[size - 1])
        --size;
    size_t from = 0;
    for (size_t i = 2; i < size; ++i) {
        if (nal[i] > 3) {
            i += 2;         /* no 00 00 03 can end before that */
        } else if (nal[i] == 3 && !nal[i - 1] && !nal[i - 2]) {
            out->insert(out->end(), nal + from, nal + i);
            from = i + 1;
            i += 2;
        }
    }
    out->insert(out->end(), nal + from, nal + size);
}

/* ---- scaling lists ---- */

static const uint8_t kDefault4x4[2][16] = {
    { 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 },
    { 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 },
};

static const uint8_t kDefault8x8[2][64] = {
    { 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
      23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
      27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
      31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 },
    { 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
      21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
      24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
      27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 },
};

/* false: use the default list */
static bool scalingList(BitReader &r, uint8_t *list, unsigned size)
{
    int last = 8, next = 8;
    for (unsigned i = 0; i < size; ++i) {
        if (next) {
            next = (last + r.se()) & 0xff;
            if (!i && !next)
                return false;
        }
        list[i] = next ? next : last;
        last = list[i];
    }
    return true;
}

/* fallback: what the first list of each kind is when it is not there */
static void scalingLists(BitReader &r, unsigned count, const ScalingLists &fallback,
                         ScalingLists *lists)
{
    for (unsigned i = 0; i < 8; ++i) {
        bool small = i < 6;
        unsigned k = small ? i : i - 6;
        uint8_t *list = small ? lists->m4x4[k] : lists->m8x8[k];
        size_t size = small ? 16 : 64;
        if (i < count && r.bit()) {
            if (!scalingList(r, list, size))
                memcpy(list, small ? kDefault4x4[k / 3] : kDefault8x8[k], size);
        } else if (small && k % 3) {
            memcpy(list, lists->m4x4[k - 1], size);
        } else {
            memcpy(list, small ? fallback.m4x4[k] : fallback.m8x8[k], size);
        }
    }
}

static void defaultLists(ScalingLists *lists)
{
    for (int i = 0; i < 6; ++i)
        memcpy(lists->m4x4[i], kDefault4x4[i / 3], 16);
    memcpy(lists->m8x8, kDefault8x8, sizeof(lists->m8x8));
}

/* ---- parameter sets ---- */

bool Sps::sameSize(const Sps &o) const
{
    return mbWidth == o.mbWidth && mbHeight == o.mbHeight && maxRefFrames == o.maxRefFrames &&
           cropLeft == o.cropLeft && cropRight == o.cropRight && cropTop == o.cropTop &&
           cropBottom == o.cropBottom && chromaFormat == o.chromaFormat;
}

static void hrd(BitReader &r)
{
    unsigned count = r.ue() + 1;
    r.bits(8);
    for (unsigned i = 0; i < count && r.ok(); ++i) {
        r.ue();
        r.ue();
        r.bit();
    }
    r.bits(20);
}

static void vui(BitReader &r, Sps *s)
{
    if (r.bit() && r.bits(8) == 255)    /* aspect ratio */
        r.bits(32);
    if (r.bit())                        /* overscan */
        r.bit();
    if (r.bit()) {                      /* video signal */
        r.bits(4);
        if (r.bit())
            r.bits(24);
    }
    if (r.bit()) {                      /* chroma location */
        r.ue();
        r.ue();
    }
    if (r.bit()) {                      /* timing */
        r.bits(32);
        r.bits(32);
        r.bit();
    }
    bool nal = r.bit();
    if (nal)
        hrd(r);
    bool vcl = r.bit();
    if (vcl)
        hrd(r);
    if (nal || vcl)
        r.bit();
    r.bit();
    if (!r.bit())                       /* bitstream restriction */
        return;
    r.bit();
    for (int i = 0; i < 4; ++i)
        r.ue();
    uint32_t reorder = r.ue(), buffering = r.ue();
    if (!r.ok() || reorder > 16 || buffering > 16 || reorder > buffering)
        return;
    s->reorderFrames = reorder;
    s->maxDecFrameBuffering = buffering;
}

bool parseSps(const std::vector<uint8_t> &nal, uint8_t *id, Sps *out)
{
    if (nal.size() < 5)
        return false;
    Sps s = Sps();
    BitReader r(&nal[1], nal.size() - 1);
    s.profile = r.bits(8);
    s.constraint3 = r.bits(8) & 0x10;
    s.level = r.bits(8);
    uint32_t n = r.ue();
    if (n > 31)
        return false;
    s.chromaFormat = 1;
    s.bitDepthLuma = s.bitDepthChroma = 8;
    memset(&s.lists, 16, sizeof(s.lists));
    switch (s.profile) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128:
        s.chromaFormat = r.ue();
        if (s.chromaFormat > 1) {
            ALOGE("chroma format %u is not supported", s.chromaFormat);
            return false;
        }
        s.bitDepthLuma += r.ue();
        s.bitDepthChroma += r.ue();
        s.lossless = r.bit();
        if (s.bitDepthLuma != 8 || s.bitDepthChroma != 8 || s.lossless) {
            ALOGE("%u bits are not supported", s.bitDepthLuma);
            return false;
        }
        s.scaling = r.bit();
        if (s.scaling) {
            ScalingLists def;
            defaultLists(&def);
            scalingLists(r, 8, def, &s.lists);
        }
    }
    s.log2MaxFrameNum = r.ue() + 4;
    s.pocType = r.ue();
    if (s.log2MaxFrameNum > 16 || s.pocType > 2)
        return false;
    if (s.pocType == 0) {
        s.log2MaxPocLsb = r.ue() + 4;
        if (s.log2MaxPocLsb > 16)
            return false;
    } else if (s.pocType == 1) {
        s.deltaPicOrderAlwaysZero = r.bit();
        s.offsetForNonRefPic = r.se();
        s.offsetForTopToBottom = r.se();
        uint32_t count = r.ue();
        if (count > 255)
            return false;
        for (uint32_t i = 0; i < count; ++i)
            s.offsetForRefFrame.push_back(r.se());
    }
    uint32_t refs = r.ue();
    s.gapsAllowed = r.bit();
    uint32_t w = r.ue() + 1, h = r.ue() + 1;
    s.frameMbsOnly = r.bit();
    if (!s.frameMbsOnly) {
        s.mbaff = r.bit();
        h *= 2;
    }
    if (!r.ok() || refs > 16 || w > 256 || h > 256)
        return false;
    s.maxRefFrames = refs;
    s.mbWidth = w;
    s.mbHeight = h;
    s.direct8x8 = r.bit();
    if (r.bit()) {
        unsigned ux = s.chromaFormat ? 2 : 1, uy = ux * (s.frameMbsOnly ? 1 : 2);
        uint32_t c[4];
        for (uint32_t &v : c)
            v = r.ue();
        if (c[0] < 4096 && c[1] < 4096 && c[2] < 4096 && c[3] < 4096 &&
                (c[0] + c[1]) * ux < w * 16 && (c[2] + c[3]) * uy < h * 16) {
            s.cropLeft = c[0] * ux;
            s.cropRight = c[1] * ux;
            s.cropTop = c[2] * uy;
            s.cropBottom = c[3] * uy;
        }
    }
    s.reorderFrames = s.maxDecFrameBuffering = -1;
    if (!r.ok())
        return false;
    if (r.bit())
        vui(r, &s);
    s.valid = true;
    *id = n;
    *out = s;
    return true;
}

bool parsePps(const std::vector<uint8_t> &nal, const Sps spss[32], uint8_t *id, Pps *out)
{
    if (nal.size() < 2)
        return false;
    Pps p = Pps();
    BitReader r(&nal[1], nal.size() - 1);
    uint32_t n = r.ue(), sps = r.ue();
    if (n > 255 || sps > 31 || !spss[sps].valid)
        return false;
    p.sps = sps;
    p.cabac = r.bit();
    p.picOrderPresent = r.bit();
    p.sliceGroups = r.ue() + 1;
    if (p.sliceGroups != 1) {
        ALOGE("slice groups are not supported");
        return false;
    }
    uint32_t c0 = r.ue() + 1, c1 = r.ue() + 1;
    if (c0 > 32 || c1 > 32)
        return false;
    p.refCount[0] = c0;
    p.refCount[1] = c1;
    p.weightedPred = r.bit();
    p.weightedBipred = r.bits(2);
    p.initQp = 26 + r.se();
    r.se();
    p.chromaQpOffset[0] = p.chromaQpOffset[1] = r.se();
    p.deblockingControl = r.bit();
    p.constrainedIntra = r.bit();
    p.redundantPicCount = r.bit();
    if (!r.ok())
        return false;
    p.lists = spss[sps].lists;
    p.scaling = spss[sps].scaling;
    if (r.moreData()) {
        p.transform8x8 = r.bit();
        if (r.bit()) {
            ScalingLists def;
            defaultLists(&def);
            scalingLists(r, 6 + 2 * p.transform8x8, p.scaling ? spss[sps].lists : def, &p.lists);
            p.scaling = true;
        }
        p.chromaQpOffset[1] = r.se();
    }
    p.valid = true;
    *id = n;
    *out = p;
    return r.ok();
}

/* ---- slice header ---- */

static bool refMods(BitReader &r, std::vector<RefMod> *mods)
{
    if (!r.bit())
        return true;
    for (int i = 0; i < 67; ++i) {
        RefMod m;
        m.op = r.ue();
        if (m.op == 3)
            return true;
        if (m.op > 3 || !r.ok())
            return false;
        m.value = r.ue();
        mods->push_back(m);
    }
    return false;
}

static void weightTable(BitReader &r, bool chroma, SliceHeader *h)
{
    h->explicitWeights = true;
    h->lumaDenom = r.ue() & 7;
    h->chromaDenom = chroma ? r.ue() & 7 : 0;
    for (int l = 0; l < (h->type == SLICE_B ? 2 : 1); ++l) {
        for (int i = 0; i < h->refCount[l]; ++i) {
            Weight &w = h->weights[l][i];
            w.weight[0] = 1 << h->lumaDenom;
            w.weight[1] = w.weight[2] = 1 << h->chromaDenom;
            if (r.bit()) {
                w.weight[0] = r.se();
                w.offset[0] = r.se();
            }
            if (chroma && r.bit()) {
                for (int c = 1; c < 3; ++c) {
                    w.weight[c] = r.se();
                    w.offset[c] = r.se();
                }
            }
        }
    }
}

static bool refMarking(BitReader &r, SliceHeader *h)
{
    if (h->idr) {
        h->noOutputOfPriorPics = r.bit();
        h->longTermReference = r.bit();
        return true;
    }
    h->adaptiveMarking = r.bit();
    if (!h->adaptiveMarking)
        return true;
    for (int i = 0; i < 67; ++i) {
        RefMod m;
        m.op = r.ue();
        m.value = 0;
        if (!m.op)
            return true;
        if (m.op > 6 || !r.ok())
            return false;
        if (m.op != 5)
            m.value = r.ue() & 0xffff;
        if (m.op == 3)
            m.value |= r.ue() << 16;
        h->marking.push_back(m);
    }
    return false;
}

bool parseSliceHeader(const std::vector<uint8_t> &nal, const Sps spss[32], const Pps *ppss,
                      SliceHeader *out)
{
    if (nal.size() < 3)
        return false;
    SliceHeader h = SliceHeader();
    BitReader r(&nal[0], nal.size());
    r.bit();
    h.nalRefIdc = r.bits(2);
    h.nalType = r.bits(5);
    h.idr = h.nalType == 5;
    h.firstMb = r.ue();
    uint32_t type = r.ue();
    if (type > 9)
        return false;
    type %= 5;
    if (type > SLICE_I) {
        ALOGE("SP and SI slices are not supported");
        return false;
    }
    h.type = type;
    uint32_t id = r.ue();
    if (id > 255 || !ppss[id].valid || !spss[ppss[id].sps].valid)
        return false;
    h.pps = id;
    const Pps &p = ppss[id];
    h.sps = p.sps;
    const Sps &s = spss[p.sps];
    h.frameNum = r.bits(s.log2MaxFrameNum);
    if (!s.frameMbsOnly) {
        h.field = r.bit();
        if (h.field)
            h.bottom = r.bit();
    }
    h.mbaff = s.mbaff && !h.field;
    if (h.firstMb >= ((uint32_t)s.mbWidth * s.mbHeight >> (h.field || h.mbaff)))
        return false;
    if (h.idr)
        h.idrPicId = r.ue();
    if (s.pocType == 0) {
        h.pocLsb = r.bits(s.log2MaxPocLsb);
        if (p.picOrderPresent && !h.field)
            h.deltaPocBottom = r.se();
    } else if (s.pocType == 1 && !s.deltaPicOrderAlwaysZero) {
        h.deltaPoc[0] = r.se();
        if (p.picOrderPresent && !h.field)
            h.deltaPoc[1] = r.se();
    }
    if (p.redundantPicCount)
        h.redundantPicCount = r.ue();
    if (type == SLICE_B)
        h.directSpatial = r.bit();
    if (type != SLICE_I) {
        uint32_t count[2] = { p.refCount[0], p.refCount[1] }, most = h.field ? 32 : 16;
        if (r.bit()) {
            count[0] = r.ue() + 1;
            if (type == SLICE_B)
                count[1] = r.ue() + 1;
        }
        if (type != SLICE_B)
            count[1] = 0;
        if (count[0] > most || count[1] > most)
            return false;
        h.refCount[0] = count[0];
        h.refCount[1] = count[1];
        if (!refMods(r, &h.mods[0]) || (type == SLICE_B && !refMods(r, &h.mods[1])))
            return false;
        if (type == SLICE_P ? p.weightedPred : p.weightedBipred == 1)
            weightTable(r, s.chromaFormat, &h);
    }
    if (h.nalRefIdc && !refMarking(r, &h))
        return false;
    if (p.cabac && type != SLICE_I) {
        uint32_t idc = r.ue();
        if (idc > 2)
            return false;
        h.cabacInitIdc = idc;
    }
    int qp = p.initQp + r.se();
    if (qp < 0 || qp > 51)
        return false;
    h.qp = qp;
    if (p.deblockingControl) {
        h.deblocking = r.ue();
        if (h.deblocking > 2)
            return false;
        if (h.deblocking != 1) {
            h.alphaOffset = r.se();
            h.betaOffset = r.se();
        }
    }
    h.dataBit = r.pos();
    if (!r.ok())
        return false;
    *out = h;
    return true;
}

bool SliceHeader::firstOfPicture(const SliceHeader &p, const Sps &s) const
{
    if (frameNum != p.frameNum || pps != p.pps || field != p.field || bottom != p.bottom ||
            idr != p.idr || !nalRefIdc != !p.nalRefIdc)
        return true;
    if (idr && idrPicId != p.idrPicId)
        return true;
    if (s.pocType == 0)
        return pocLsb != p.pocLsb || deltaPocBottom != p.deltaPocBottom;
    if (s.pocType == 1)
        return deltaPoc[0] != p.deltaPoc[0] || deltaPoc[1] != p.deltaPoc[1];
    return false;
}

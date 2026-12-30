/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * H.264 headers (ITU-T H.264 chapter 7): parameter sets and slice headers.
 */
#ifndef HAWAII_H264_SYNTAX_H
#define HAWAII_H264_SYNTAX_H

#include <stddef.h>
#include <stdint.h>

#include <vector>

/* reads bits of a NAL unit without its emulation prevention bytes */
class BitReader {
public:
    BitReader(const uint8_t *data, size_t size) : mData(data), mBits(size * 8), mPos(0) {}

    uint32_t bits(unsigned count);
    uint32_t bit() { return bits(1); }
    uint32_t ue();
    int32_t se();
    size_t pos() const { return mPos; }
    /* false after reading past the end */
    bool ok() const { return mPos <= mBits; }
    bool moreData() const;

private:
    const uint8_t *mData;
    size_t mBits;
    size_t mPos;
};

struct ScalingLists {
    /* in scan order */
    uint8_t m4x4[6][16];
    uint8_t m8x8[2][64];
};

struct Sps {
    bool valid;
    uint8_t profile, level;
    bool constraint3;
    uint8_t chromaFormat, bitDepthLuma, bitDepthChroma;
    bool lossless;
    bool scaling;
    ScalingLists lists;
    uint8_t log2MaxFrameNum;
    uint8_t pocType;
    uint8_t log2MaxPocLsb;
    bool deltaPicOrderAlwaysZero;
    int32_t offsetForNonRefPic, offsetForTopToBottom;
    std::vector<int32_t> offsetForRefFrame;
    uint8_t maxRefFrames;
    bool gapsAllowed;
    uint16_t mbWidth, mbHeight;         /* of a frame */
    bool frameMbsOnly, mbaff, direct8x8;
    uint16_t cropLeft, cropRight, cropTop, cropBottom;      /* luma samples */
    int reorderFrames;                  /* -1: not told */
    int maxDecFrameBuffering;           /* -1: not told */

    bool sameSize(const Sps &o) const;
};

struct Pps {
    bool valid;
    uint8_t sps;
    bool cabac;
    bool picOrderPresent;
    uint8_t sliceGroups;
    uint8_t refCount[2];
    bool weightedPred;
    uint8_t weightedBipred;
    int8_t initQp;
    int8_t chromaQpOffset[2];
    bool deblockingControl;
    bool constrainedIntra;
    bool redundantPicCount;
    bool transform8x8;
    bool scaling;
    ScalingLists lists;                 /* those of the sequence filled in */
};

enum { SLICE_P, SLICE_B, SLICE_I };

struct RefMod {
    uint8_t op;
    uint32_t value;
};

struct Weight {
    int16_t weight[3];
    int16_t offset[3];
};

struct SliceHeader {
    uint8_t nalType, nalRefIdc;
    uint8_t type;
    uint32_t firstMb;                   /* as coded: of pairs in MBAFF frames */
    uint8_t pps, sps;
    uint16_t frameNum;
    bool field, bottom, mbaff, idr;
    uint16_t idrPicId;
    uint32_t pocLsb;
    int32_t deltaPocBottom;
    int32_t deltaPoc[2];
    uint32_t redundantPicCount;
    bool directSpatial;
    uint8_t refCount[2];
    std::vector<RefMod> mods[2];
    bool explicitWeights;
    uint8_t lumaDenom, chromaDenom;
    Weight weights[2][32];
    bool noOutputOfPriorPics, longTermReference, adaptiveMarking;
    std::vector<RefMod> marking;        /* value: first operand, second operand << 16 */
    uint8_t cabacInitIdc;
    int8_t qp;
    uint8_t deblocking;                 /* disable_deblocking_filter_idc */
    int8_t alphaOffset, betaOffset;     /* halves, as coded */
    size_t dataBit;                     /* where the macroblocks start in the NAL unit */

    bool firstOfPicture(const SliceHeader &prev, const Sps &sps) const;
};

/* takes out the emulation prevention and trailing zero bytes */
void unescapeNal(const uint8_t *nal, size_t size, std::vector<uint8_t> *out);

/* nal starts with the NAL unit header; false for what is broken or not supported */
bool parseSps(const std::vector<uint8_t> &nal, uint8_t *id, Sps *sps);
bool parsePps(const std::vector<uint8_t> &nal, const Sps spss[32], uint8_t *id, Pps *pps);
bool parseSliceHeader(const std::vector<uint8_t> &nal, const Sps spss[32], const Pps *ppss,
                      SliceHeader *sh);

#endif

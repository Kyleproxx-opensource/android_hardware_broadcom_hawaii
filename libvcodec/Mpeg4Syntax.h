/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The headers of MPEG-4 part 2 (ISO/IEC 14496-2) streams.
 */
#ifndef HAWAII_MPEG4_SYNTAX_H
#define HAWAII_MPEG4_SYNTAX_H

#include <stddef.h>
#include <stdint.h>

enum VopType { VOP_I, VOP_P, VOP_B, VOP_S };

struct Vol {
    bool valid;
    uint8_t version;
    bool lowDelay;                  /* the stream says that there are no B pictures */
    uint32_t timeResolution;        /* ticks per second */
    uint8_t timeBits;
    uint16_t width, height;
    bool interlaced;
    bool obmcDisable;
    uint8_t spriteEnable;           /* 2: global motion */
    uint8_t warpingPoints, warpingAccuracy;
    bool brightnessChange;
    uint8_t quantBits;
    bool mpegQuant;
    bool quarterPel;
    bool resyncDisable;
    bool dataPartitioned, reversible;
    bool newPred, reducedResolution, scalable;
    uint8_t intraMatrix[64], interMatrix[64];
};

struct Vop {
    VopType type;
    uint32_t moduloTime, timeIncrement;
    bool coded;                     /* else the same as the picture before */
    bool rounding;
    bool reduced;
    uint8_t intraDcThreshold;       /* as it is coded, 0 to 7 */
    bool topFieldFirst, alternateScan;
    int16_t warp[4][2];             /* the points of global motion, in half pixels */
    uint16_t quant;
    uint8_t forwardCode, backwardCode;
    unsigned headerBits;            /* in front of the first macroblock */
};

/* All take what follows the start code. False: it is not supported or damaged. */
bool parseVol(const uint8_t *data, size_t size, uint8_t version, Vol *vol);
bool parseVop(const uint8_t *data, size_t size, const Vol &vol, Vop *vop);

#endif

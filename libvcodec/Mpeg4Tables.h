/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_MPEG4_TABLES_H
#define HAWAII_MPEG4_TABLES_H

#include <stdint.h>

struct Mpeg4Code {
    uint16_t code;
    uint8_t length;
    uint16_t value;
};

/* value: two bits for the chroma blocks << 4 | type of the macroblock, or this */
#define MCBPC_STUFFING  0xff
extern const Mpeg4Code kMcbpcIntra[], kMcbpcInter[];
/* bits for the luma blocks, of intra macroblocks */
extern const Mpeg4Code kCbpy[];
/* difference + 64, in units of half of 1 << (fcode - 1) pixels */
extern const Mpeg4Code kMotion[];
/* number of bits of the difference */
extern const Mpeg4Code kDcLuma[], kDcChroma[];
/* last << 15 | run << 8 | level; a bit with the sign follows. The escape codes are not here. */
extern const Mpeg4Code kIntra[], kInter[], kReversibleIntra[], kReversibleInter[];

extern const unsigned kMcbpcIntraCount, kMcbpcInterCount, kCbpyCount, kMotionCount, kDcLumaCount,
        kDcChromaCount, kIntraCount, kInterCount, kReversibleIntraCount, kReversibleInterCount;

#endif

/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Reads pictures to help the program of the VCE with what it does not do right.
 */
#ifndef HAWAII_MPEG4_REWRITER_H
#define HAWAII_MPEG4_REWRITER_H

#include <vector>

#include "Mpeg4Warp.h"

/* Puts the parts of a data partitioned I, P or S picture together again. The header stays. data
 * and out start with the last byte of the start code. What is damaged is left out; false if
 * nothing is left. */
bool mergePartitions(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop,
                     std::vector<uint8_t> *out);

/* The vectors are only there if a macroblock has one for each field, or for global motion the
 * average as the first. */
struct MbMotion {
    bool skipped, fields, global;
    uint8_t select[2];              /* which field they refer to */
    int16_t x[2], y[2];
};

/* Of a P or S picture that is not data partitioned. False if it is damaged. For an S picture out
 * may be given: this writes it for a decoder that takes the global motion as 0, but all vectors
 * are still the same. */
bool readMotion(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop,
                std::vector<MbMotion> *motions, std::vector<uint8_t> *out);

/* The program calculates wrong vectors for direct mode if the macroblock at the same place of the
 * next picture has one for each field. This writes them into the B picture. motion is that of
 * the next picture; past and whole are the time from the last picture and between the two, in
 * fields. The range of the vectors in vop may grow. False if there is nothing to change. */
bool writeFieldDirect(const uint8_t *data, size_t size, const Vol &vol, Vop *vop,
                      const std::vector<MbMotion> &motion, int past, int whole,
                      std::vector<uint8_t> *out);

#endif

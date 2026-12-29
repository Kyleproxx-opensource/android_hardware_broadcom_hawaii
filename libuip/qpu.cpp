/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "libuip-qpu"

#include <cutils/log.h>

#include "qpu.h"

namespace qpu {

void Program::end()
{
    nop().sig(UNLOCK_SB);
    nop().sig(END);
    nop();      /* two more are run, and some fetched */
    nop();
    nop();
}

static uint32_t writeAddress(Reg r)
{
    return r.file == Reg::ACC ? 32 + r.n : r.n;
}

bool Program::encode(const Inst &i, uint64_t *out)
{
    const uint32_t FREE = 39;
    uint32_t readA = FREE, readB = FREE, mux[4];
    Sig sig = i.mSig;

    for (int pass = 0; pass < 2; pass++) {              /* what can go to either file comes last */
        for (int s = 0; s < 4; s++) {
            const Reg &r = i.mSrc[s];
            if ((r.file == Reg::EITHER) != (pass == 1))
                continue;
            switch (r.file) {
            case Reg::ACC:
                mux[s] = r.n;
                break;
            case Reg::A:
                if (readA != FREE && readA != r.n)
                    return false;
                readA = r.n;
                mux[s] = 6;
                break;
            case Reg::IMM:
                if (sig != NONE && sig != SMALL_IMM)
                    return false;
                if (readB != FREE && !(sig == SMALL_IMM && readB == r.n))
                    return false;
                sig = SMALL_IMM;
                readB = r.n;
                mux[s] = 7;
                break;
            case Reg::B:
                if (sig == SMALL_IMM || (readB != FREE && readB != r.n))
                    return false;
                readB = r.n;
                mux[s] = 7;
                break;
            case Reg::EITHER:
                if (sig != SMALL_IMM && readB == r.n) {
                    mux[s] = 7;
                } else if (readA == FREE || readA == r.n) {
                    readA = r.n;
                    mux[s] = 6;
                } else if (sig != SMALL_IMM && readB == FREE) {
                    readB = r.n;
                    mux[s] = 7;
                } else {
                    return false;
                }
                break;
            }
        }
    }
    if (i.mUnpack && i.mPack)
        return false;           /* they share a bit that says which kind */

    /* the add ALU writes to file A and mul to B, or the other way round */
    const bool swap = i.mAddDst.file == Reg::B || i.mMulDst.file == Reg::A;
    if (swap && (i.mAddDst.file == Reg::A || i.mMulDst.file == Reg::B))
        return false;

    uint32_t high = sig << 28 | i.mUnpack << 25 | (i.mPack ? 1 << 24 : 0) | i.mPack << 20 |
                    i.mAddCond << 17 | i.mMulCond << 14 | i.mSetFlags << 13 | swap << 12 |
                    writeAddress(i.mAddDst) << 6 | writeAddress(i.mMulDst);
    uint32_t low = i.mMul << 29 | i.mAdd << 24 | readA << 18 | readB << 12 |
                   mux[0] << 9 | mux[1] << 6 | mux[2] << 3 | mux[3];
    *out = (uint64_t)high << 32 | low;
    return true;
}

bool Program::assemble(std::vector<uint64_t> *code) const
{
    code->clear();
    for (size_t n = 0; n < mInsts.size(); n++) {
        const Inst &i = mInsts[n];
        uint64_t word;
        bool ok = encode(i, &word);
        /* registers of the files can be read from the second instruction after a write */
        if (n) {
            const Reg written[] = { mInsts[n - 1].mAddDst, mInsts[n - 1].mMulDst };
            for (const Reg &w : written)
                for (const Reg &r : i.mSrc)
                    if ((w.file == Reg::A || w.file == Reg::B) && r.file == w.file && r.n == w.n)
                        ok = false;
        }
        if (!ok) {
            ALOGE("bad instruction %zu", n);
            return false;
        }
        code->push_back(word);
    }
    return true;
}

}

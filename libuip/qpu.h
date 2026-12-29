/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * A small assembler for the shader cores (QPUs) of the VideoCore IV 3D block. See "VideoCore IV
 * 3D Architecture Reference Guide", chapter 3, for the instruction set.
 *
 *   p.add(FADD, r0, ra(1), UNIF).mul(FMUL, r1, r1, r2).sig(LDTMU0);
 *
 * is one instruction: both ALUs run at the same time and see the registers as they were before.
 * Reading UNIF takes the next uniform; one instruction can take only one.
 */
#ifndef LIBUIP_QPU_H
#define LIBUIP_QPU_H

#include <stdint.h>

#include <vector>

namespace qpu {

enum AddOp { ANOP, FADD, FSUB, FTOI = 7, ITOF, ADD = 12, SUB, SHR, ASR, ROR, SHL, AND = 20, OR,
             XOR, NOT };
enum MulOp { MNOP, FMUL, MUL24, V8MULD, V8MIN, V8MAX, V8ADDS, V8SUBS };
enum Cond { NEVER, ALWAYS, ZS, ZC };
enum Sig { NONE = 1, THRSW, END, WAIT_SB, UNLOCK_SB, LAST_THRSW, COLOR_LOAD = 8, LDTMU0 = 10,
           SMALL_IMM = 13 };
/* parts of a register: as float in 0 to 1 for float operations, integer for others */
enum Part { WHOLE, REP_D = 3, BYTE_A, BYTE_B, BYTE_C, BYTE_D };

struct Reg {
    enum File { ACC, A, B, EITHER, IMM } file;
    uint8_t n;
};

const Reg r0 = { Reg::ACC, 0 }, r1 = { Reg::ACC, 1 }, r2 = { Reg::ACC, 2 }, r3 = { Reg::ACC, 3 },
          r4 = { Reg::ACC, 4 };         /* r4: results of TMU and tile buffer reads */
inline Reg ra(uint8_t n) { return Reg { Reg::A, n }; }
inline Reg rb(uint8_t n) { return Reg { Reg::B, n }; }
inline Reg imm(uint8_t n) { return Reg { Reg::IMM, n }; }       /* 0 to 15 */
const Reg UNIF = { Reg::EITHER, 32 };
const Reg XCOORD = { Reg::A, 41 }, YCOORD = { Reg::B, 41 };     /* of the pixel */
/* only to write */
const Reg NOWHERE = { Reg::EITHER, 39 }, TLB_COLOR = { Reg::EITHER, 46 },
          TMU_S = { Reg::EITHER, 56 }, TMU_T = { Reg::EITHER, 57 };

class Inst {
public:
    Inst &add(AddOp op, Reg dst, Reg a, Reg b, Cond c = ALWAYS) {
        mAdd = op; mAddDst = dst; mSrc[0] = a; mSrc[1] = b; mAddCond = c;
        return *this;
    }
    Inst &mul(MulOp op, Reg dst, Reg a, Reg b, Cond c = ALWAYS) {
        mMul = op; mMulDst = dst; mSrc[2] = a; mSrc[3] = b; mMulCond = c;
        return *this;
    }
    /* moves with either ALU */
    Inst &mov(Reg dst, Reg a, Cond c = ALWAYS) { return add(OR, dst, a, a, c); }
    Inst &mmov(Reg dst, Reg a, Cond c = ALWAYS) { return mul(V8MIN, dst, a, a, c); }
    Inst &sig(Sig s) { mSig = s; return *this; }
    Inst &setFlags() { mSetFlags = true; return *this; }        /* from the add ALU */
    /* What is read from file A, uniforms included if they come that way: they do so only if no
     * register of file A is read. Not together with packMul(). */
    Inst &unpackA(Part p) { mUnpack = p; return *this; }
    Inst &packMul(Part p) { mPack = p; return *this; }          /* float to byte, others stay */

private:
    friend class Program;
    AddOp mAdd = ANOP;
    MulOp mMul = MNOP;
    Reg mAddDst = NOWHERE, mMulDst = NOWHERE;
    Reg mSrc[4] = { r0, r0, r0, r0 };
    Cond mAddCond = NEVER, mMulCond = NEVER;
    Sig mSig = NONE;
    bool mSetFlags = false;
    Part mUnpack = WHOLE, mPack = WHOLE;
};

class Program {
public:
    Inst &add(AddOp op, Reg dst, Reg a, Reg b, Cond c = ALWAYS) { return next().add(op, dst, a, b, c); }
    Inst &mul(MulOp op, Reg dst, Reg a, Reg b, Cond c = ALWAYS) { return next().mul(op, dst, a, b, c); }
    Inst &mov(Reg dst, Reg a, Cond c = ALWAYS) { return next().mov(dst, a, c); }
    Inst &mmov(Reg dst, Reg a, Cond c = ALWAYS) { return next().mmov(dst, a, c); }
    Inst &nop() { return next(); }
    /* gives up the lock on the pixels and ends the thread */
    void end();
    /* false if an instruction cannot be encoded or uses a register too early */
    bool assemble(std::vector<uint64_t> *code) const;

private:
    Inst &next() { mInsts.push_back(Inst()); return mInsts.back(); }
    static bool encode(const Inst &i, uint64_t *out);

    std::vector<Inst> mInsts;
};

}

#endif

/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Mpeg4Rewriter.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include "Mpeg4Tables.h"

namespace {

class Reader {
public:
    Reader(const uint8_t *data, size_t size) : mData(data), mSize(size), mAt(0) {}

    /* up to 25 bits; zeros behind the end */
    uint32_t peek(unsigned count) const {
        const size_t byte = mAt / 8;
        uint32_t v = 0;
        for (size_t i = byte; i < byte + 4; ++i)
            v = v << 8 | (i < mSize ? mData[i] : 0);
        return count ? v << (mAt & 7) >> (32 - count) : 0;
    }
    uint32_t get(unsigned count) {
        const uint32_t v = peek(count);
        mAt += count;
        return v;
    }
    void skip(unsigned count) { mAt += count; }
    size_t at() const { return mAt; }
    void seek(size_t at) { mAt = at; }
    bool over() const { return mAt > mSize * 8; }

private:
    const uint8_t *mData;
    size_t mSize, mAt;
};

class Writer {
public:
    explicit Writer(std::vector<uint8_t> *out) : mOut(out), mWord(0), mCount(0) {}

    void put(uint32_t v, unsigned count) {      /* up to 32 bits */
        mWord = mWord << count | v;
        mCount += count;
        while (mCount >= 8) {
            mCount -= 8;
            mOut->push_back(mWord >> mCount);
        }
        mWord &= 0xff;
    }
    void copy(Reader r, size_t from, size_t count) {
        r.seek(from);
        for (; count > 24; count -= 24)
            put(r.get(24), 24);
        put(r.get(count), count);
    }
    /* next_start_code() */
    void stuff() {
        const unsigned left = 8 - mCount;
        put((1u << (left - 1)) - 1, left);
    }

private:
    std::vector<uint8_t> *mOut;
    uint64_t mWord;
    unsigned mCount;
};

class Codes {
public:
    Codes(const Mpeg4Code *codes, unsigned count) : mBits(0) {
        for (unsigned i = 0; i < count; ++i)
            mBits = std::max<unsigned>(mBits, codes[i].length);
        mEntries.resize(1 << mBits);
        for (unsigned i = 0; i < count; ++i) {
            const unsigned free = mBits - codes[i].length;
            const Entry e = { codes[i].value, codes[i].length };
            std::fill_n(mEntries.begin() + (codes[i].code << free), 1 << free, e);
        }
    }
    /* -1 if it is not one of the codes */
    int get(Reader *r) const {
        const Entry &e = mEntries[r->peek(mBits)];
        r->skip(e.length);
        return e.length ? e.value : -1;
    }

private:
    struct Entry {
        uint16_t value;
        uint8_t length;
    };
    unsigned mBits;
    std::vector<Entry> mEntries;
};

/* the codes of coefficients by value */
class CodesOf {
public:
    CodesOf(const Mpeg4Code *codes, unsigned count) : mCodes(1 << 13) {
        for (unsigned i = 0; i < count; ++i)
            mCodes[index(codes[i].value)] = &codes[i];
    }
    const Mpeg4Code *find(uint32_t last, uint32_t run, uint32_t level) const {
        return level < 64 ? mCodes[last << 12 | run << 6 | level] : NULL;
    }

private:
    static unsigned index(uint16_t v) { return v >> 15 << 12 | (v >> 8 & 63) << 6 | (v & 63); }
    std::vector<const Mpeg4Code *> mCodes;
};

struct Tables {
    Codes mcbpcIntra, mcbpcInter, cbpy, motion, dcLuma, dcChroma;
    Codes coefficients[2];          /* inter, intra */
    Codes reversible[2];
    CodesOf codesOf[2];

    Tables() :
        mcbpcIntra(kMcbpcIntra, kMcbpcIntraCount), mcbpcInter(kMcbpcInter, kMcbpcInterCount),
        cbpy(kCbpy, kCbpyCount), motion(kMotion, kMotionCount), dcLuma(kDcLuma, kDcLumaCount),
        dcChroma(kDcChroma, kDcChromaCount),
        coefficients { { kInter, kInterCount }, { kIntra, kIntraCount } },
        reversible { { kReversibleInter, kReversibleInterCount },
                     { kReversibleIntra, kReversibleIntraCount } },
        codesOf { { kInter, kInterCount }, { kIntra, kIntraCount } } {}
};

const Tables &tables()
{
    static const Tables t;
    return t;
}

enum { MB_INTER, MB_INTER_Q, MB_INTER4V, MB_INTRA, MB_INTRA_Q };

struct Span {
    size_t at;
    unsigned length;
};

struct Macroblock {
    bool skipped;
    uint8_t type, cbpc;
    bool global;                    /* mcsel */
    bool acPrediction;
    uint8_t cbpy;                   /* as in the stream, that is inverted for inter */
    uint8_t dquant;
    bool dcCoded;                   /* with its own code */
    Span vectors, dc[6];

    bool intra() const { return type >= MB_INTRA; }
    bool changesQuant() const { return type == MB_INTER_Q || type == MB_INTRA_Q; }
    /* for blocks 0 to 5 from bit 5 down */
    unsigned coded() const { return (intra() ? cbpy : 15 - cbpy) << 2 | cbpc; }
};

/* what is the same for all ways to read a picture */
class PictureReader {
protected:
    PictureReader(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop) :
        t(tables()), r(data, size), mVol(vol), mVop(vop), mQuant(vop.quant),
        mExtended(false) {
        mTotal = ((vol.width + 15) / 16) * ((vol.height + 15) / 16);
        mNumberBits = mTotal > 1 ? 32 - __builtin_clz(mTotal - 1) : 1;
        mPrefix = prefix(vop);
    }

    static unsigned prefix(const Vop &vop) {
        const unsigned code = std::max(vop.forwardCode, vop.backwardCode);
        return vop.type == VOP_I ? 17 : vop.type == VOP_P || vop.type == VOP_S ? 16 + code :
                                        std::max(16 + code, 18u);
    }

    /* only stuffing up to a resync marker? */
    bool atMarker() {
        const size_t at = r.at();
        const unsigned left = 8 - at % 8;
        if (r.peek(left) != (1u << (left - 1)) - 1)
            return false;
        r.skip(left);
        const bool found = r.peek(mPrefix) == 1;
        r.seek(at);
        return found;
    }

    /* coded difference of a component of a vector */
    bool difference(unsigned code, int *d) {
        const int v = t.motion.get(&r) - 64;
        if (v < -32)
            return false;
        *d = v;
        if (v) {
            const unsigned bits = code - 1;
            const int length = ((abs(v) - 1) << bits) + r.get(bits) + 1;
            *d = v < 0 ? -length : length;
        }
        return true;
    }

    static void putDifference(Writer *w, int d, unsigned code) {
        const int bits = code - 1, range = 32 << bits;
        if (d < -range)
            d += 2 * range;
        else if (d > range)
            d -= 2 * range;
        const int size = abs(d) - 1;
        const int v = d ? (size >> bits) + 1 : 0;
        for (unsigned i = 0; i < kMotionCount; ++i) {
            if (kMotion[i].value == 64 + (d < 0 ? -v : v)) {
                w->put(kMotion[i].code, kMotion[i].length);
                break;
            }
        }
        if (d)
            w->put(size & ((1 << bits) - 1), bits);
    }

    /* the sum of prediction and difference, in the range of vectors */
    static int inRange(int v, unsigned code) {
        const int range = 32 << (code - 1);
        return v < -range ? v + 2 * range : v >= range ? v - 2 * range : v;
    }

    bool packetHeader(unsigned *first) {
        r.skip(mPrefix);
        *first = r.get(mNumberBits);
        mExtended = false;
        mQuant = std::max(r.get(mVol.quantBits), 1u);
        if (r.get(1)) {
            while (r.get(1) && !r.over())
                ;
            r.skip(1 + mVol.timeBits + 1 + 2);
            if (mVop.type == VOP_S)
                return false;           /* with the global motion again: nobody does that */
            r.skip(3);
            if (mVop.type != VOP_I)
                r.skip(mVop.type == VOP_B ? 6 : 3);
            mExtended = true;
        }
        return *first < mTotal && !r.over();
    }

    /* returns the code */
    unsigned readQuant() {
        static const int8_t kChange[4] = { -1, -2, 1, 2 };
        const unsigned code = r.get(2);
        mQuant = std::min(std::max(mQuant + kChange[code], 1), (1 << mVol.quantBits) - 1);
        return code;
    }

    /* the quantizer is that of the macroblock before */
    bool usesDcCode() const {
        return mVop.intraDcThreshold == 0 ||
               (mVop.intraDcThreshold < 7 && mQuant < 11 + 2 * mVop.intraDcThreshold);
    }

    static Span since(size_t at, const Reader &r) {
        const Span s = { at, (unsigned)(r.at() - at) };
        return s;
    }

    /* goes behind a block */
    bool skipBlock(bool intra) {
        for (unsigned count = 0; count < 64; ++count) {
            if (r.peek(7) == 3) {
                r.skip(7);
                if (r.peek(2) == 3) {
                    r.skip(2);
                    const bool last = r.get(1);
                    r.skip(20);
                    if (last)
                        return true;
                    continue;
                }
                r.skip(r.peek(1) ? 2 : 1);
            }
            const int v = t.coefficients[intra].get(&r);
            if (v < 0)
                return false;
            r.skip(1);
            if (v >> 15)
                return true;
        }
        return false;
    }

    const Tables &t;
    Reader r;
    const Vol &mVol;
    const Vop &mVop;
    unsigned mTotal;                /* macroblocks */
    unsigned mNumberBits;           /* of the number of a macroblock */
    unsigned mPrefix;               /* bits of a resync marker */
    int mQuant;
    bool mExtended;                 /* the last packet header repeats that of the picture */
};

class Merger : private PictureReader {
public:
    Merger(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop) :
        PictureReader(data, size, vol, vop), mEnd(0) {}

    bool run(std::vector<uint8_t> *out) {
        Writer w(out);
        const size_t header = 8 + mVop.headerBits;
        w.copy(r, 0, header);
        r.seek(header);
        bool any = false;
        unsigned first = 0;
        for (;;) {
            const size_t start = r.at();
            const bool good = packet(mTotal - first);
            if (good) {
                write(&w);
                any = true;
            }
            /* to the next one */
            r.seek(good ? mEnd / 8 * 8 + 8 : (start / 8 + 1) * 8);
            while (r.peek(mPrefix) != 1 && !r.over())
                r.skip(8);
            if (r.over())
                break;
            const size_t marker = r.at();
            if (!packetHeader(&first))
                break;
            w.stuff();
            w.copy(r, marker, r.at() - marker);
        }
        w.stuff();
        return any;
    }

private:
    bool vector() {
        for (int i = 0; i < 2; ++i) {
            const int v = t.motion.get(&r);
            if (v < 0)
                return false;
            if (v != 64)
                r.skip(mVop.forwardCode - 1);
        }
        return true;
    }

    bool dc(Macroblock *mb) {
        for (int i = 0; i < 6; ++i) {
            const size_t at = r.at();
            const int size = (i < 4 ? t.dcLuma : t.dcChroma).get(&r);
            if (size < 0)
                return false;
            r.skip(size + (size > 8));
            mb->dc[i] = since(at, r);
        }
        return true;
    }

    /* everything up to the coefficients */
    bool packet(unsigned most) {
        const bool i = mVop.type == VOP_I;
        const unsigned markerBits = i ? 19 : 17;
        const uint32_t marker = i ? 0x6b001 : 0x1f001;
        mMbs.clear();
        while (r.peek(markerBits) != marker) {
            Macroblock mb = {};
            if (r.over())
                return false;
            mb.skipped = !i && r.get(1);
            if (!mb.skipped) {
                const int v = (i ? t.mcbpcIntra : t.mcbpcInter).get(&r);
                if (v < 0)
                    return false;
                if (v == MCBPC_STUFFING)
                    continue;
                mb.type = v & 15;
                mb.cbpc = v >> 4;
                if (i) {
                    mb.dcCoded = usesDcCode();
                    if (mb.changesQuant())
                        mb.dquant = readQuant();
                    if (mb.dcCoded && !dc(&mb))
                        return false;
                } else if (!mb.intra()) {
                    if (mVop.type == VOP_S && mb.type != MB_INTER4V)
                        mb.global = r.get(1);
                    const size_t at = r.at();
                    for (int k = mb.global ? 0 : mb.type == MB_INTER4V ? 4 : 1; k; --k)
                        if (!vector())
                            return false;
                    mb.vectors = since(at, r);
                }
            }
            if (mMbs.size() == most)
                return false;
            mMbs.push_back(mb);
        }
        r.skip(markerBits);
        for (Macroblock &mb : mMbs) {
            if (mb.skipped)
                continue;
            if (mb.intra())
                mb.acPrediction = r.get(1);
            const int v = t.cbpy.get(&r);
            if (v < 0)
                return false;
            mb.cbpy = v;
            if (!i) {
                mb.dcCoded = mb.intra() && usesDcCode();
                if (mb.changesQuant())
                    mb.dquant = readQuant();
                if (mb.dcCoded && !dc(&mb))
                    return false;
            }
        }
        /* and the coefficients, already in the right order */
        mBlocks.clear();
        mTexture.clear();
        Writer w(&mTexture);
        size_t bits = 0;
        for (const Macroblock &mb : mMbs) {
            for (int k = 0; k < 6; ++k) {
                Span s = { mVol.reversible ? bits : r.at(), 0 };
                if (!mb.skipped && mb.coded() >> (5 - k) & 1) {
                    if (mVol.reversible) {
                        if (!recode(mb.intra(), &w, &s.length))
                            return false;
                        bits += s.length;
                    } else {
                        if (!skipBlock(mb.intra()))
                            return false;
                        s.length = r.at() - s.at;
                    }
                }
                mBlocks.push_back(s);
            }
        }
        w.put(0, 7);
        mEnd = r.at();
        return !mMbs.empty() && !r.over();
    }

    /* reads a block of reversible codes and writes it with the usual ones */
    bool recode(bool intra, Writer *w, unsigned *length) {
        for (unsigned count = 0; count < 64; ) {
            uint32_t last, run, level, sign;
            if (r.peek(5) == 1) {
                r.skip(5);
                last = r.get(1);
                run = r.get(6);
                r.skip(1);
                level = r.get(11);
                r.skip(1 + 4);
                sign = r.get(1);
                if (!level)
                    return false;
            } else {
                const int v = t.reversible[intra].get(&r);
                if (v < 0)
                    return false;
                last = v >> 15;
                run = v >> 8 & 63;
                level = v & 255;
                sign = r.get(1);
            }
            count += run + 1;
            if (const Mpeg4Code *c = t.codesOf[intra].find(last, run, level)) {
                w->put(c->code << 1 | sign, c->length + 1);
                *length += c->length + 1;
            } else {
                w->put(3 << 2 | 3, 9);
                w->put(last << 6 | run, 7);
                w->put(1 << 13 | ((sign ? -level : level) & 0xfff) << 1 | 1, 14);
                *length += 30;
            }
            if (last)
                return count <= 64;
        }
        return false;
    }

    void write(Writer *w) {
        const bool i = mVop.type == VOP_I;
        const Reader texture = mVol.reversible ? Reader(mTexture.data(), mTexture.size()) : r;
        const Span *block = mBlocks.data();
        for (const Macroblock &mb : mMbs) {
            if (!i)
                w->put(mb.skipped, 1);
            if (!mb.skipped) {
                put(w, i ? kMcbpcIntra : kMcbpcInter, i ? kMcbpcIntraCount : kMcbpcInterCount,
                    mb.cbpc << 4 | mb.type);
                if (mVop.type == VOP_S && mb.type < MB_INTER4V)
                    w->put(mb.global, 1);
                if (mb.intra())
                    w->put(mb.acPrediction, 1);
                put(w, kCbpy, kCbpyCount, mb.cbpy);
                if (mb.changesQuant())
                    w->put(mb.dquant, 2);
                w->copy(r, mb.vectors.at, mb.vectors.length);
                for (int k = 0; k < 6; ++k) {
                    w->copy(r, mb.dc[k].at, mb.dc[k].length);
                    w->copy(texture, block[k].at, block[k].length);
                }
            }
            block += 6;
        }
    }

    static void put(Writer *w, const Mpeg4Code *codes, unsigned count, unsigned value) {
        for (unsigned i = 0; i < count; ++i) {
            if (codes[i].value == value) {
                w->put(codes[i].code, codes[i].length);
                return;
            }
        }
    }

    size_t mEnd;                    /* of the packet, without the stuffing */
    std::vector<Macroblock> mMbs;
    std::vector<Span> mBlocks;      /* 6 per macroblock, in the stream or in mTexture */
    std::vector<uint8_t> mTexture;
};

typedef MotionVector Vector;

/* Reads the motion of a P or S picture. With global motion it can also write the picture for a
 * decoder that takes the vector of a macroblock with it as 0, which its neighbours are predicted
 * from. */
class MotionReader : private PictureReader {
public:
    MotionReader(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop,
                 std::vector<MbMotion> *motions, std::vector<uint8_t> *out) :
        PictureReader(data, size, vol, vop), mWidth((vol.width + 15) / 16), mWarp(vol, vop),
        mFirst(0), mVectors(mTotal * 4), mMotions(motions), mWriter(out), mWrite(out), mCopied(0) {
        if (mWrite)
            mTheirs = mVectors;
    }

    bool run() {
        if (mVop.type == VOP_S && !mWarp.valid())
            return false;
        r.seek(8 + mVop.headerBits);
        unsigned number = 0;
        while (number < mTotal) {
            if (!macroblock(&number))
                return false;
            if (number < mTotal && atMarker()) {
                copy();
                mCopied = (r.at() / 8 + 1) * 8;
                r.seek(mCopied);
                unsigned next;
                if (!packetHeader(&next) || next != number)
                    return false;
                if (mWrite)
                    mWriter.stuff();
                mFirst = number;
            }
        }
        copy();
        if (mWrite)
            mWriter.stuff();
        return !r.over();
    }

private:
    static int median(int a, int b, int c) {
        return std::max(std::min(a, b), std::min(std::max(a, b), c));
    }

    /* what was read since the last time */
    void copy() {
        if (mWrite)
            mWriter.copy(r, mCopied, r.at() - mCopied);
        mCopied = r.at();
    }

    /* scale is 2 for the vector of a field */
    bool vector(unsigned number, unsigned block, int scale, Vector *v) {
        const unsigned code = mVop.forwardCode;
        const Vector p = predict(mVectors, number, block);
        copy();
        int dx, dy;
        if (!difference(code, &dx) || !difference(code, &dy))
            return false;
        v->x = inRange(p.x + dx, code);
        v->y = inRange(p.y / scale + dy, code);
        if (mWrite) {
            const Vector theirs = predict(mTheirs, number, block);
            putDifference(&mWriter, v->x - theirs.x, code);
            putDifference(&mWriter, v->y - theirs.y / scale, code);
            mCopied = r.at();
        }
        return true;
    }

    void setGlobal(unsigned number) {
        MbMotion &m = (*mMotions)[number];
        const Vector v = mWarp.average(number % mWidth, number / mWidth);
        m.global = true;
        m.x[0] = v.x;
        m.y[0] = v.y;
        std::fill_n(&mVectors[number * 4], 4, v);
    }

    Vector predict(const std::vector<Vector> &vectors, unsigned number, unsigned block) const {
        const unsigned x = number % mWidth;
        const int left = x && number - 1 >= mFirst ? number - 1 : -1;
        const int above = number >= mFirst + mWidth ? number - mWidth : -1;
        const int right = x + 1 < mWidth && number + 1 >= mFirst + mWidth ?
                          number + 1 - mWidth : -1;
        /* macroblock and block of the three neighbours */
        const int from[4][3][2] = {
            { { left, 1 }, { above, 2 }, { right, 2 } },
            { { (int)number, 0 }, { above, 3 }, { right, 2 } },
            { { left, 3 }, { (int)number, 0 }, { (int)number, 1 } },
            { { (int)number, 2 }, { (int)number, 0 }, { (int)number, 1 } },
        };
        Vector v[3] = {};
        int count = 0, only = 0;
        for (int i = 0; i < 3; ++i) {
            const int *f = from[block][i];
            if (f[0] < 0)
                continue;
            v[i] = vectors[f[0] * 4 + f[1]];
            ++count;
            only = i;
        }
        if (count == 1)
            return v[only];
        const Vector m = { median(v[0].x, v[1].x, v[2].x), median(v[0].y, v[1].y, v[2].y) };
        return m;
    }

    bool macroblock(unsigned *number) {
        if (r.over())
            return false;
        MbMotion &motion = (*mMotions)[*number];
        Vector *vectors = &mVectors[*number * 4];
        if (r.get(1)) {
            if (mVop.type == VOP_S)
                setGlobal(*number);
            else
                motion.skipped = true;
            ++*number;
            return true;
        }
        const int v = t.mcbpcInter.get(&r);
        if (v < 0)
            return false;
        if (v == MCBPC_STUFFING)
            return true;
        const unsigned type = v & 15;
        const bool intra = type >= MB_INTRA;
        const bool global = mVop.type == VOP_S && type < MB_INTER4V && r.get(1);
        if (intra)
            r.skip(1);
        const int cbpy = t.cbpy.get(&r);
        if (cbpy < 0)
            return false;
        const unsigned coded = (intra ? cbpy : 15 - cbpy) << 2 | v >> 4;
        const bool dcCoded = intra && usesDcCode();
        if (type == MB_INTER_Q || type == MB_INTRA_Q)
            readQuant();
        if (mVol.interlaced && (intra || coded))
            r.skip(1);              /* dct_type */
        if (global) {
            setGlobal(*number);
        } else if (mVol.interlaced && type < MB_INTER4V && r.get(1)) {
            motion.fields = true;
            motion.select[0] = r.get(1);
            motion.select[1] = r.get(1);
            Vector sum = {};
            for (int i = 0; i < 2; ++i) {
                Vector field;
                if (!vector(*number, 0, 2, &field))
                    return false;
                motion.x[i] = field.x;
                motion.y[i] = field.y;
                sum.x += field.x;
                sum.y += field.y;
            }
            sum.x = sum.x >> 1 | (sum.x & 1);
            std::fill_n(vectors, 4, sum);
        } else if (!intra) {
            for (int i = 0; i < 4; ++i) {
                if (i && type != MB_INTER4V)
                    vectors[i] = vectors[0];
                else if (!vector(*number, i, 1, &vectors[i]))
                    return false;
                if (mWrite)
                    mTheirs[*number * 4 + i] = vectors[i];  /* for the next block */
            }
        }
        if (mWrite && !global)
            std::copy_n(vectors, 4, &mTheirs[*number * 4]);
        for (int k = 0; k < 6; ++k) {
            if (dcCoded) {
                const int size = (k < 4 ? t.dcLuma : t.dcChroma).get(&r);
                if (size < 0)
                    return false;
                r.skip(size + (size > 8));
            }
            if (coded >> (5 - k) & 1 && !skipBlock(intra))
                return false;
        }
        ++*number;
        return true;
    }

    const unsigned mWidth;
    const GlobalMotion mWarp;
    unsigned mFirst;                /* of the packet */
    std::vector<Vector> mVectors;   /* four per macroblock, also if they are the same */
    std::vector<Vector> mTheirs;    /* as the other decoder has them */
    std::vector<MbMotion> *mMotions;
    Writer mWriter;
    const bool mWrite;
    size_t mCopied;                 /* up to here */
};

/* Writes the vectors of blocks in direct mode where they would be calculated from vectors for
 * fields. All vectors have to be coded again, for each depends on the one before. */
class DirectWriter : private PictureReader {
public:
    DirectWriter(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop,
                 const std::vector<MbMotion> &motion, int past, int whole) :
        PictureReader(data, size, vol, vop), mWidth((vol.width + 15) / 16), mMotion(motion),
        mPast(past), mWhole(whole), mChanged(false) {}

    bool run(std::vector<uint8_t> *out, Vop *newVop) {
        if (!read() || !mChanged)
            return false;
        Vop vop = mVop;
        vop.forwardCode = codeFor(0, mVop.forwardCode);
        vop.backwardCode = codeFor(1, mVop.backwardCode);
        if (vop.forwardCode > 7 || vop.backwardCode > 7)
            return false;
        const unsigned codes = vop.forwardCode << 3 | vop.backwardCode;
        Writer w(out);
        w.copy(r, 0, 8 + mVop.headerBits - 6);
        w.put(codes, 6);
        Vector last[2][2] = {};
        for (const Block &b : mBlocks) {
            if (b.header.length) {
                w.stuff();
                w.put(1, prefix(vop));
                const unsigned rest = b.extended ? 6 : 0;
                w.copy(r, b.header.at, b.header.length - rest);
                if (rest)
                    w.put(codes, rest);
            }
            if (b.header.length || b.number % mWidth == 0)
                memset(last, 0, sizeof(last));
            write(&w, b, vop, last);
        }
        w.stuff();
        *newVop = vop;
        return true;
    }

private:
    enum { DIRECT, BOTH, BACKWARD, FORWARD };

    struct Block {
        unsigned number;
        Span header;                /* of the packet that starts here, without the marker */
        bool extended;
        bool none;                  /* nothing is in the stream */
        bool shortest;              /* direct, and nothing else */
        uint8_t type, coded;
        Span quant;
        bool dctFields, fields;
        uint8_t select[2][2];
        Vector v[2][2];             /* forward and backward, for each field */
        Vector delta;               /* of direct mode */
        Span texture;
    };

    bool uses(const Block &b, int direction) const {
        return b.type == BOTH || b.type == (direction ? BACKWARD : FORWARD);
    }

    bool read() {
        r.seek(8 + mVop.headerBits);
        Vector last[2][2] = {};
        Block b = {};
        for (unsigned number = 0; number < mTotal; ) {
            if (number % mWidth == 0)
                memset(last, 0, sizeof(last));
            b.number = number;
            if (!macroblock(&b, last))
                return false;
            mBlocks.push_back(b);
            b = Block();
            if (++number < mTotal && atMarker()) {
                r.seek((r.at() / 8 + 1) * 8);
                const size_t at = r.at() + mPrefix;
                unsigned next;
                if (!packetHeader(&next) || next < number)
                    return false;
                for (; number < next; ++number) {
                    /* those of which nothing is in the stream may come before the marker */
                    if (!mMotion[number].skipped)
                        return false;
                    b.number = number;
                    b.none = true;
                    mBlocks.push_back(b);
                    b = Block();
                }
                b.header = since(at, r);
                b.extended = mExtended;
                memset(last, 0, sizeof(last));
            }
        }
        return true;
    }

    bool macroblock(Block *b, Vector last[2][2]) {
        const MbMotion &next = mMotion[b->number];
        if (r.over())
            return false;
        if (next.skipped) {
            b->none = true;
            return true;
        }
        b->shortest = r.get(1);
        if (!b->shortest) {
            const bool nothingCoded = r.get(1);
            while (!r.get(1))
                if (++b->type > FORWARD)
                    return false;
            b->coded = nothingCoded ? 0 : r.get(6);
            size_t at = r.at();
            if (b->type != DIRECT && b->coded && r.get(1))
                r.skip(1);
            b->quant = since(at, r);
            b->dctFields = b->coded && r.get(1);
            b->fields = b->type != DIRECT && r.get(1);
            for (int d = 0; d < 2; ++d)
                for (int i = 0; b->fields && uses(*b, d) && i < 2; ++i)
                    b->select[d][i] = r.get(1);
            for (int d = 0; d < 2; ++d) {
                const unsigned code = d ? mVop.backwardCode : mVop.forwardCode;
                for (int i = 0; uses(*b, d) && i < (b->fields ? 2 : 1); ++i) {
                    int dx, dy;
                    if (!difference(code, &dx) || !difference(code, &dy))
                        return false;
                    b->v[d][i].x = inRange(last[d][i].x + dx, code);
                    b->v[d][i].y = inRange(last[d][i].y / (b->fields ? 2 : 1) + dy, code);
                }
                if (uses(*b, d))
                    keep(*b, d, last[d]);
            }
            if (b->type == DIRECT && (!difference(1, &b->delta.x) || !difference(1, &b->delta.y)))
                return false;
            at = r.at();
            for (int k = 0; k < 6; ++k)
                if (b->coded >> (5 - k) & 1 && !skipBlock(false))
                    return false;
            b->texture = since(at, r);
        }
        if (b->type == DIRECT && next.fields)
            calculate(b, next);
        return true;
    }

    /* as the prediction for the next macroblock */
    static void keep(const Block &b, int d, Vector last[2]) {
        for (int i = 0; i < 2; ++i) {
            last[i] = b.v[d][b.fields ? i : 0];
            if (b.fields)
                last[i].y *= 2;
        }
    }

    /* 7.6.9.5.2: direct mode from fields */
    void calculate(Block *b, const MbMotion &next) {
        b->type = BOTH;
        b->shortest = false;
        b->fields = true;
        for (int i = 0; i < 2; ++i) {
            const int shift = mVop.topFieldFirst ? i - next.select[i] : next.select[i] - i;
            const int past = mPast + shift, whole = std::max(mWhole + shift, 1);
            const int x = next.x[i], y = next.y[i];
            b->select[0][i] = next.select[i];
            b->select[1][i] = i;
            b->v[0][i].x = x * past / whole + b->delta.x;
            b->v[0][i].y = y * past / whole + b->delta.y;
            b->v[1][i].x = b->delta.x ? b->v[0][i].x - x : x * (past - whole) / whole;
            b->v[1][i].y = b->delta.y ? b->v[0][i].y - y : y * (past - whole) / whole;
        }
        mChanged = true;
    }

    /* the smallest one for the range of all vectors, but not less than now */
    unsigned codeFor(int d, unsigned code) const {
        for (const Block &b : mBlocks) {
            for (int i = 0; uses(b, d) && i < (b.fields ? 2 : 1); ++i) {
                for (int v : { b.v[d][i].x, b.v[d][i].y * (b.fields ? 2 : 1) })
                    while (code < 8 && (v < -(32 << (code - 1)) || v >= 32 << (code - 1)))
                        ++code;
            }
        }
        return code;
    }

    void write(Writer *w, const Block &b, const Vop &vop, Vector last[2][2]) const {
        if (b.none)
            return;
        w->put(b.shortest, 1);
        if (b.shortest)
            return;
        w->put(!b.coded, 1);
        w->put(1, b.type + 1);
        if (b.coded)
            w->put(b.coded, 6);
        if (b.quant.length)
            w->copy(r, b.quant.at, b.quant.length);
        else if (b.type != DIRECT && b.coded)
            w->put(0, 1);           /* it was a block in direct mode, which has none */
        if (b.coded)
            w->put(b.dctFields, 1);
        if (b.type != DIRECT)
            w->put(b.fields, 1);
        for (int d = 0; d < 2; ++d)
            if (b.fields && uses(b, d))
                w->put(b.select[d][0] << 1 | b.select[d][1], 2);
        for (int d = 0; d < 2; ++d) {
            if (!uses(b, d))
                continue;
            const unsigned code = d ? vop.backwardCode : vop.forwardCode;
            for (int i = 0; i < (b.fields ? 2 : 1); ++i) {
                putDifference(w, b.v[d][i].x - last[d][i].x, code);
                putDifference(w, b.v[d][i].y - last[d][i].y / (b.fields ? 2 : 1), code);
            }
            keep(b, d, last[d]);
        }
        if (b.type == DIRECT) {
            putDifference(w, b.delta.x, 1);
            putDifference(w, b.delta.y, 1);
        }
        w->copy(r, b.texture.at, b.texture.length);
    }

    const unsigned mWidth;
    const std::vector<MbMotion> &mMotion;
    const int mPast, mWhole;
    bool mChanged;
    std::vector<Block> mBlocks;
};

}  // namespace

bool mergePartitions(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop,
                     std::vector<uint8_t> *out)
{
    out->clear();
    out->reserve(size + size / 4 + 64);
    return Merger(data, size, vol, vop).run(out);
}

bool readMotion(const uint8_t *data, size_t size, const Vol &vol, const Vop &vop,
                std::vector<MbMotion> *motions, std::vector<uint8_t> *out)
{
    motions->assign(((vol.width + 15) / 16) * ((vol.height + 15) / 16), MbMotion());
    if (out)
        out->clear();
    return MotionReader(data, size, vol, vop, motions, out).run();
}

bool writeFieldDirect(const uint8_t *data, size_t size, const Vol &vol, Vop *vop,
                      const std::vector<MbMotion> &motion, int past, int whole,
                      std::vector<uint8_t> *out)
{
    out->clear();
    return DirectWriter(data, size, vol, *vop, motion, past, whole).run(out, vop);
}

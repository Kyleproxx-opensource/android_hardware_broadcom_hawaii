/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The image signal processor, used from memory to memory: converts YUV and RGBX, crops, and
 * scales down. A job is a list of register writes, one of which points to a table of tiles. The
 * block has line buffers for 256 pixels only and works through that table without the CPU.
 */
#define LOG_TAG "libuip-isp"

#include <pthread.h>
#include <string.h>

#include <vector>

#include <cutils/log.h>

#include "formats.h"
#include "mm.h"
#include "pool.h"

#define JOB_ISP     0x65000101
#define JOB_DONE    8
#define MAX_REGS    70
#define MAX_TILES   650
#define ONE         4096        /* 1.0 in the scaler's fixed point */

/* numbering of the hardware; formats from ISP_YUV420P up are YUV */
enum {
    ISP_RGB565 = 1, ISP_RGBX = 3,
    ISP_YUV420P = 6, ISP_YUV420SP = 7,
    ISP_YUV422 = 8,             /* to 11, one per byte order */
    ISP_YUV420SP_LINEAR = 12,   /* 7 with stripes off */
};

enum { FRAME_INPUT = 1, FRAME_TO_RGB = 2, FRAME_TO_YUV = 8, FRAME_CROP = 0x200,
       FRAME_SCALE = 0x800, FRAME_OUTPUT = 0x2000 };

enum { TILE_LAST = 0x2, TILE_NO_CROPPED = 0x200, TILE_NO_OUTPUT = 0x400, TILE_NARROW = 0x80,
       TILE_ROW_END = 0x800 };

/* what the hardware reads, 0x60 bytes */
struct Tile {
    uint32_t inOffset[2];                                       /* luma or packed, chroma */
    struct Area {
        uint16_t x, y;
        uint32_t w : 9, h : 12, pad : 6, : 5;
    };
    Area raw;                                                   /* pad: left */
    uint32_t padRight : 6, padTop : 6, padBottom : 6, : 14;
    Area bayer, yuv;                                            /* as raw, for us */
    struct { uint16_t x, y; uint32_t w : 9, h : 12, padLeft : 6, : 5; } cropIn;
    uint32_t cropPhaseX : 12, cropPhaseY : 12, cropPadRight : 6, : 2;
    struct { uint16_t x, y, w, h; } cropOut;
    uint32_t cropPadTop : 6, cropPadBottom : 6, : 8, flags : 12;
    struct { uint16_t x, y, w, h; } out;
    uint32_t hiresOffset[2];
    uint32_t outOffset[2];
    uint32_t outInStripe : 8, : 6, inStripeLeft : 8, : 10;
    uint32_t phaseX : 12, phaseY : 12, : 8;
    uint32_t reserved;
};
static_assert(sizeof(Tile) == 0x60, "size of Tile");

/* memory a job uses, released when the hardware is done */
struct Job {
    HwMemHandle *mem[3];

    Job() { memset(mem, 0, sizeof(mem)); }
    ~Job() {
        for (HwMemHandle *m : mem)
            if (m)
                m->release();
    }
};

struct Plane {
    uint32_t format;                    /* ISP_* */
    uint32_t width, height;
    uint32_t left, top, w, h;           /* the part in use */
    bool stripes;
    uint32_t stripeCode;                /* 0: 32 bytes wide ... 3: 256 */
    uint32_t addr[3], stride[2], pitch[2], end[3];

    uint32_t stripeWidth() const { return 32u << stripeCode; }
    bool yuv() const { return format >= ISP_YUV420P; }
};

struct Registers {
    uint32_t reg[MAX_REGS][2];
    uint32_t count;

    void add(uint32_t address, uint32_t value) {
        reg[count][0] = address;
        reg[count++][1] = value;
    }
};
static_assert(sizeof(Registers) == 0x234, "size of Registers");

static uint32_t ispFormat(uint32_t format, uint32_t layout)
{
    switch (format) {
    case 0x01: return ISP_RGBX;
    case 0x05: return ISP_RGB565;
    case FMT_YUV420SP: case FMT_YUV420SP + 1:
        return layout == LAYOUT_LINEAR ? ISP_YUV420SP_LINEAR : ISP_YUV420SP;
    case FMT_YUV420P: return ISP_YUV420P;
    case FMT_YUV422: return ISP_YUV422 + 2;
    case 0x19: return ISP_YUV422 + 3;
    case 0x1a: return ISP_YUV422;
    case 0x1b: return ISP_YUV422 + 1;
    }
    return 0;
}

/* fills in everything but the part in use */
static bool describe(HwImgBuf *img, bool input, Plane *p, HwMemHandle **handle)
{
    uint32_t format, layout, arg, phys, size;
    void *virt;
    memset(p, 0, sizeof(*p));
    img->getFormat(&format, &layout, &arg);
    img->getGeometry(&p->width, &p->height);
    img->getMemHandle(handle);
    if (!*handle)
        return false;
    (*handle)->lock(&phys, &virt, &size);
    (*handle)->unlock();

    const uint32_t w = p->width, h = p->height, luma = w * h;
    uint32_t bytes = 0, chroma = 0, chroma2 = 0;
    p->format = ispFormat(format, layout);
    switch (p->format) {
    case ISP_RGB565:
        if (input)
            return false;
        p->stride[0] = p->stride[1] = w * 2;
        break;
    case ISP_RGBX:
        p->stride[0] = w * 4;
        p->stride[1] = input ? w * 4 : 0;
        bytes = luma * 4;
        break;
    case ISP_YUV422: case ISP_YUV422 + 1: case ISP_YUV422 + 2: case ISP_YUV422 + 3:
        p->stride[0] = w * 2;
        p->stride[1] = input ? w * 2 : w;
        bytes = luma * 2;
        break;
    case ISP_YUV420P:
        p->stride[0] = w;
        p->stride[1] = w / 2;
        chroma = luma;
        chroma2 = luma + luma / 4;
        bytes = chroma2 + luma / 4;
        break;
    case ISP_YUV420SP_LINEAR:
        p->stride[0] = p->stride[1] = w;
        chroma = chroma2 = luma;
        bytes = luma * 3 / 2;
        break;
    case ISP_YUV420SP: {
        if (layout < LAYOUT_STRIPE32 || layout > LAYOUT_STRIPE256)
            return false;
        p->stripes = true;
        p->stripeCode = layout - LAYOUT_STRIPE32;
        const uint32_t column = p->stripeWidth();
        p->stride[0] = p->stride[1] = column;
        p->pitch[0] = p->pitch[1] = stripeSize(column, h);
        chroma = stripeLuma(column, h);
        if (input && h > 1344) {
            /* the decoder's layout for large pictures: all luma stripes, then all chroma */
            uint32_t l, t, r, b;
            img->getCropRect(&l, &t, &r, &b);
            p->pitch[0] = p->pitch[1] = chroma | 4096;
            chroma = ((r - l - 1) / column + 1) * p->pitch[0];
        }
        chroma2 = chroma;
        break;
    }
    default:
        ALOGE("format 0x%x, layout %u not supported", format, layout);
        return false;
    }
    p->addr[0] = phys;
    p->addr[1] = phys + chroma;
    p->addr[2] = phys + chroma2;
    if (p->stripes) {
        p->end[0] = p->end[1] = p->end[2] = phys + size;
    } else {
        p->end[0] = phys + (p->yuv() && chroma ? chroma : bytes);
        p->end[1] = phys + (p->format == ISP_YUV420P ? chroma2 : bytes);
        p->end[2] = phys + bytes;
    }
    return p->stride[0] % 32 == 0;
}

/* --- tiles --- */

/* one axis of a tile */
struct Span {
    uint32_t in, inLen;                 /* read from the source */
    uint32_t crop, cropLen;             /* what of it is inside the part in use */
    uint32_t pos, len;                  /* the same relative to that part */
    uint32_t padBefore, padAfter;       /* read as well, for the filters */
};

struct Axis {
    int size;                           /* of the source */
    bool cropped;
    int offset, used;                   /* the part in use */
    int step;                           /* source pixels per output pixel, 0: not scaled */
};

/* Splits an axis into tiles that read at most "max" pixels. */
static bool split(const Axis &a, int max, uint32_t limit, std::vector<Span> *spans)
{
    int in = 0, inLen = 0, pos = 0, len = 0;
    bool producing = !a.cropped;
    spans->clear();
    while (spans->size() < limit) {
        const bool first = spans->empty();
        const bool complete = a.cropped && pos + len == a.used;
        if (producing) {
            pos = (pos + len) & 0xffff;
            in = (a.cropped ? pos + a.offset : pos) & 0xffff;
        } else {
            in = first ? 0 : (in + inLen) & 0xffff;
            pos = 0;
        }
        int n = max & 0xffff;
        if (a.size < in + n)
            n = (a.size - in) & 0xffff;
        /* leave no less than 8 pixels for the last tile */
        if (in + n < a.size && a.size - (in + n) < 8 && a.size - in > 15)
            n = (a.size - 8 - in) & 0xffff;

        bool more = producing;
        if (!a.cropped) {
            len = n;
        } else if (complete) {
            pos = a.used;
            len = 0;
        } else {
            int end;
            for (;;) {
                end = in + n - a.offset;
                int now = end - pos, left = a.used - end;
                if (now > 2)
                    now &= ~1;
                if (left > 8 || left < 1 || now <= left || now < 9)
                    break;
                n = (n - (8 - left) - 2) & 0xffff;
            }
            if (end > a.used)
                end = a.used;
            if (end < 1) {
                more = end == 0;
                len = 0;
            } else if (!producing && end <= 7 && !first) {
                more = true;            /* too little to begin with */
                len = 0;
                end = 0;
            } else {
                more = true;
                len = (end - pos) & 0xffff;
            }
            if (end >= a.used)
                more = false;
        }
        if (len && pos + len != a.used) {
            if (a.step) {
                /* up to where a whole number of output pixels ends */
                int64_t whole = (int64_t)(pos + len) * ONE / a.step;
                len = (int)(((whole * a.step + ONE - 1) >> 12) - pos) & 0xffff;
            } else {
                len &= ~1;
            }
        }
        if (!a.cropped)
            n = len;
        else if (more)
            n = (pos + len + a.offset - in) & 0xffff;

        Span s = {};
        s.in = in;
        s.inLen = inLen = n;
        s.pos = pos;
        s.len = len;
        if (len) {
            int from = a.cropped ? pos + a.offset : pos, to = from + len;
            if (a.cropped && to > a.size)
                to = a.size;
            s.crop = from;
            s.cropLen = (to - from) & 0xffff;
        }
        spans->push_back(s);
        if (in + n == a.size && pos + len >= a.used)
            return true;
        producing = more;
    }
    return false;
}

/* Keeps the tiles inside the source, returns the size of the largest. */
static int clip(std::vector<Span> *spans, uint32_t size, uint32_t min, uint32_t mask)
{
    uint32_t largest = 0;
    for (Span &s : *spans) {
        uint32_t end = s.in + s.inLen;                  /* 0 and up */
        uint32_t last = end ? end - 1 : 0;
        if (s.in >= size)
            s.in = size - 1;
        s.inLen = (last + 1 - s.in) & mask;
        if (s.in + s.inLen > size)
            s.inLen = (size - s.in) & mask;
        if (s.inLen < min) {
            if (s.in > min)
                s.in = s.in + s.inLen - min;
            s.inLen = min;
        }
        if (s.inLen > largest)
            largest = s.inLen;
    }
    return largest;
}

/* reads start and end at multiples of 4 */
static void pad(std::vector<Span> *spans, uint32_t size)
{
    for (Span &s : *spans) {
        s.padBefore = s.in & 3;
        s.padAfter = -(s.in + s.inLen) & 3;
        if (s.in + s.inLen + s.padAfter > size)
            s.padAfter = size - s.in - s.inLen;
    }
}

static void inputOffsets(const Plane &p, uint32_t x, uint32_t y, Tile *t)
{
    uint32_t luma = y * p.stride[0], chroma = 0, stripeLeft = 0;
    switch (p.format) {
    case ISP_RGBX:
        luma += x * 4;
        break;
    case ISP_YUV420P:
        luma += x;
        chroma = x / 2 + y / 2 * p.stride[1];
        break;
    case ISP_YUV420SP_LINEAR:
        luma += x;
        chroma = (x & ~1) + y / 2 * p.stride[1];
        break;
    case ISP_YUV420SP: {
        uint32_t in = x % p.stripeWidth(), stripe = x / p.stripeWidth();
        luma += in + stripe * p.pitch[0];
        chroma = (in & ~1) + y / 2 * p.stride[1] + stripe * p.pitch[1];
        stripeLeft = p.stripeWidth() - in;
        break;
    }
    default:
        luma += x * 2;
        break;
    }
    /* planes are taken as ring buffers */
    if (p.end[0] != p.addr[0])
        luma %= p.end[0] - p.addr[0];
    if (p.end[1] != p.addr[1])
        chroma %= p.end[1] - p.addr[1];
    t->inOffset[0] = luma;
    t->inOffset[1] = chroma;
    t->inStripeLeft = stripeLeft;
}

static void outputOffsets(const Plane &p, uint32_t x, uint32_t y, Tile *t)
{
    uint32_t luma = y * p.stride[0], chroma;
    const uint32_t chromaRow = (y + 1) / 2 * p.stride[1];
    switch (p.format) {
    case ISP_RGB565:
        luma += x * 2;
        chroma = x + y * p.stride[1];
        break;
    case ISP_RGBX:
        luma += x * 4;
        chroma = x;
        break;
    case ISP_YUV420P:
        luma += x;
        chroma = (x + 1) / 2 + chromaRow;
        break;
    case ISP_YUV420SP_LINEAR:
        luma += x;
        chroma = ((x + 1) & ~1) + chromaRow;
        break;
    case ISP_YUV420SP: {
        uint32_t in = x % p.stripeWidth(), stripe = x / p.stripeWidth();
        t->outInStripe = in;
        luma += in + stripe * p.pitch[0];
        /* the chroma of an odd last column is in the next stripe */
        if (in == p.stripeWidth() - 1)
            chroma = (stripe + 1) * p.pitch[1];
        else
            chroma = ((in + 1) & ~1) + stripe * p.pitch[1];
        chroma += chromaRow;
        break;
    }
    default:
        luma += x * 2;
        chroma = x + y * p.stride[1];
        break;
    }
    t->outOffset[0] = luma;
    t->outOffset[1] = chroma;
}

static bool makeTiles(const Plane &src, const Plane &dst, bool cropped, int stepX, int stepY,
                      std::vector<Tile> *tiles)
{
    const Axis ax = { (int)src.width, cropped, (int)src.left, (int)src.w, stepX };
    const Axis ay = { (int)src.height, cropped, (int)src.top, (int)src.h, stepY };
    const int maxW = 256;
    int maxH = 512;
    /* the line buffers hold half of a small picture at most */
    uint32_t rows = (src.end[0] - src.addr[0]) / src.stride[0];
    if (rows && rows / 2 <= (uint32_t)maxH)
        maxH = rows / 2;

    std::vector<Span> xs, ys;
    int w = maxW - 7, h = maxH - 7;
    for (;;) {
        if (!split(ax, w, MAX_TILES, &xs) || !split(ay, h, MAX_TILES / xs.size() + 1, &ys) ||
                xs.size() * ys.size() > MAX_TILES)
            return false;
        const int needW = clip(&xs, src.width, 8, 0x1ff) + 6;
        const int needH = clip(&ys, src.height, 0, 0xfff) + 6;
        if (needW < maxW && needH < maxH)
            break;
        if (needW >= maxW)
            w = w * maxW / needW - (w >> 3);
        if (needH >= maxH)
            h = h * maxH / needH - (h >> 3);
        if (w < 32 || h < 32)
            return false;
    }
    pad(&xs, src.width);
    pad(&ys, src.height);

    tiles->clear();
    for (const Span &y : ys) {
        for (const Span &x : xs) {
            if (!x.len || !y.len)
                continue;               /* nothing of it is used */
            Tile t = {};
            Tile::Area a = {};
            a.x = x.in - x.padBefore;
            a.y = y.in - y.padBefore;
            a.w = x.inLen + x.padBefore + x.padAfter;
            a.h = y.inLen + y.padBefore + y.padAfter;
            t.raw = t.bayer = t.yuv = a;
            t.raw.pad = x.padBefore;
            t.padRight = x.padAfter;
            t.padTop = y.padBefore;
            t.padBottom = y.padAfter;

            t.cropIn.x = x.crop;
            t.cropIn.y = y.crop;
            t.cropIn.w = x.cropLen;
            t.cropIn.h = y.cropLen;
            t.cropOut.x = x.pos;
            t.cropOut.y = y.pos;
            t.cropOut.w = x.len;
            t.cropOut.h = y.len;
            if (!cropped) {
                /* the padding goes through the first stage as well */
                t.cropOut.x -= x.padBefore;
                t.cropOut.y -= y.padBefore;
                t.cropOut.w += x.padBefore + x.padAfter;
                t.cropOut.h += y.padBefore + y.padAfter;
                t.cropIn.padLeft = x.padBefore;
                t.cropPadRight = x.padAfter;
                t.cropPadTop = y.padBefore;
                t.cropPadBottom = y.padAfter;
            }

            t.out.x = x.pos;
            t.out.y = y.pos;
            t.out.w = x.len;
            t.out.h = y.len;
            if (stepX) {
                t.out.x = x.pos * ONE / stepX;
                t.out.y = y.pos * ONE / stepY;
                t.phaseX = x.pos * ONE % stepX;
                t.phaseY = y.pos * ONE % stepY;
                t.out.w = (t.phaseX + x.len * ONE) / stepX;
                t.out.h = (t.phaseY + y.len * ONE) / stepY;
                if (!t.out.w && !t.out.h)
                    t.flags |= TILE_NO_OUTPUT;
            }
            if (a.w <= 128)
                t.flags |= TILE_NARROW;
            inputOffsets(src, a.x, a.y, &t);
            outputOffsets(dst, dst.left + t.out.x, dst.top + t.out.y, &t);
            tiles->push_back(t);
        }
        if (!tiles->empty())
            tiles->back().flags |= TILE_ROW_END;
    }
    if (tiles->empty())
        return false;
    tiles->back().flags |= TILE_LAST;
    return true;
}

/* --- jobs --- */

/* source pixels per output pixel, 0 if the scaler cannot do it */
static uint32_t scaleStep(uint32_t in, uint32_t out)
{
    if (!out || in > 0xffff)
        return 0;
    uint32_t step = in * ONE / out;
    if (step <= in * ONE - out * step)
        step++;
    return step >= ONE && step < 64 * ONE ? step : 0;
}

class IspComposer : public HwComposer {
public:
    IspComposer() : mMm(NULL) { pthread_mutex_init(&mLock, NULL); }
    ~IspComposer() {
        if (mMm) {
            mm_sync(mMm);
            mm_close(mMm);
        }
        pthread_mutex_destroy(&mLock);
    }

    bool init() {
        pthread_mutex_lock(&mLock);
        if (!mMm)
            mMm = mm_open(MM_ISP, done, this);
        pthread_mutex_unlock(&mLock);
        ALOGE_IF(!mMm, "cannot open the device");
        return mMm != NULL;
    }

    int barrier() const { mm_sync(mMm); return 0; }
    int begin(HwImgBuf *, uint32_t) { return 1; }
    int draw(HwImgBuf *, HwImgOp *) { return 1; }
    int end(uint32_t) { return 1; }
    mm_context *getInterlock() { return mMm; }

    int imgProcess(HwImgBuf *src, HwImgBuf *dst, HwImgOp *op, uint32_t sync) {
        if (!src || !dst || !op)
            return 1;
        pthread_mutex_lock(&mLock);
        bool ok = submit(src, dst, op);
        pthread_mutex_unlock(&mLock);
        if (!ok) {
            ALOGE("conversion failed");
            src->dump(1);
            dst->dump(1);
            op->dump(1);
            return 2;
        }
        if (sync)
            barrier();
        return 0;
    }

private:
    static void done(void *, uint32_t type, uint32_t id, void *) {
        if (type == JOB_DONE)
            delete (Job *)id;
    }
    bool submit(HwImgBuf *srcBuf, HwImgBuf *dstBuf, HwImgOp *op);

    mm_context *mMm;
    pthread_mutex_t mLock;
};

bool IspComposer::submit(HwImgBuf *srcBuf, HwImgBuf *dstBuf, HwImgOp *op)
{
    Plane src, dst;
    HwMemHandle *srcMem, *dstMem;
    uint32_t left, top, right, bottom;
    if (!describe(srcBuf, true, &src, &srcMem) || !describe(dstBuf, false, &dst, &dstMem))
        return false;
    srcBuf->getCropRect(&left, &top, &right, &bottom);
    src.left = left;
    src.top = top;
    src.w = right - left;
    src.h = bottom - top;
    op->getRect(&left, &top, &right, &bottom);
    /* chroma has half the resolution */
    dst.left = left & ~1u;
    dst.top = top & ~1u;
    dst.w = right - left;
    dst.h = bottom - top;
    if (!src.w || !src.h || src.w > src.width || src.h > src.height ||
            dst.w > dst.width - dst.left)
        return false;

    const bool cropped = src.w != src.width || src.h != src.height;
    const bool scaled = src.w != dst.w || src.h != dst.h;
    uint32_t stepX = 0, stepY = 0;
    if (scaled) {
        stepX = scaleStep(src.w, dst.w);
        stepY = scaleStep(src.h, dst.h);
        if (!stepX || !stepY)
            return false;
    }

    std::vector<Tile> tiles;
    if (!makeTiles(src, dst, cropped, stepX, stepY, &tiles))
        return false;

    /* the block reads ahead, hence the extra page */
    const uint32_t bytes = tiles.size() * sizeof(Tile);
    HwMemHandle *list = poolAlloc(bytes + 4096, 12, POOL_WRITETHROUGH | POOL_USER_MAP | 8);
    if (!list)
        return false;
    uint32_t listPhys, listSize;
    void *listVirt;
    list->lock(&listPhys, &listVirt, &listSize);
    memcpy(listVirt, &tiles[0], bytes);
    list->unlock();

    Registers r;
    memset(&r, 0, sizeof(r));
    r.add(0x30, src.height << 16 | src.width);
    r.add(0x34, 0);
    r.add(0x38, 0);
    r.add(0x3c, FRAME_INPUT | FRAME_OUTPUT | (cropped ? FRAME_CROP : 0) |
                (scaled ? FRAME_SCALE : 0) | (src.yuv() && !dst.yuv() ? FRAME_TO_RGB : 0) |
                (!src.yuv() && dst.yuv() ? FRAME_TO_YUV : 0));
    for (uint32_t reg = 0x40; reg <= 0x4c; reg += 4)
        r.add(reg, 0);

    uint32_t format;
    if (src.format == ISP_RGBX) {
        format = 1 << 4;
    } else if (src.format == ISP_YUV420P) {
        format = 3;
    } else if (src.format == ISP_YUV420SP || src.format == ISP_YUV420SP_LINEAR) {
        format = 3 | 5 << 4;
    } else {
        static const uint32_t order[] = { 0, 1, 2, 4 };
        format = 2 | 2 << 4 | order[src.format - ISP_YUV422] << 7;
    }
    r.add(0x700, 0);
    r.add(0x700, format | src.stripes << 12 | src.stripeCode << 24);
    for (int i = 0; i < 3; i++)
        r.add(0x704 + i * 4, src.addr[i]);
    r.add(0x710, src.stride[0]);
    r.add(0x714, src.stride[1]);
    r.add(0x718, src.pitch[0]);
    r.add(0x71c, src.pitch[1]);
    for (int i = 0; i < 3; i++)
        r.add(0x720 + i * 4, src.end[i]);

    /* weights to get luma from RGB */
    r.add(0xd0, 0);
    r.add(0xc8, 0);
    r.add(0xcc, 0);
    r.add(0xd4, 0);
    r.add(0xd0, 0x4cd01d3);
    r.add(0xc8, 0x400);
    r.add(0xcc, 0x400);
    r.add(0xd4, 0x9710b33);
    if (src.yuv() && !dst.yuv()) {
        /* BT.601 matrix (1.12 fixed point), offsets */
        static const uint32_t matrix[] = { 0x0000129f, 0x129f1989, 0xf2fef9bf, 0x2049129f, 0,
                                           0xfffff909, 0x0000043c, 0xfffff759 };
        for (uint32_t i = 0; i < sizeof(matrix) / sizeof(matrix[0]); i++)
            r.add(0x750 + i * 4, matrix[i]);
    }

    uint32_t weights[2] = { 0, 0 }, shift = 0;
    if (scaled) {
        /* 1 / pixels averaged, for blocks of nx or nx + 1 times ny or ny + 1 */
        const uint32_t nx = stepX / ONE, ny = stepY / ONE;
        const uint32_t w = nx * ny == 1 ? 0xffff : 0x10000 / (nx * ny);
        weights[0] = w | (0x10000 / ((nx + 1) * ny) & 0xffff) << 16;
        weights[1] = (0x10000 / (nx * (ny + 1)) & 0xffff) | 0x10000 / ((nx + 1) * (ny + 1)) << 16;
        shift = 5 | (dst.format == ISP_RGB565 ? 0x100 : 0);
    }
    /* the scaler comes first if it is off, and after the output if not */
    for (int step = 0; step < 2; step++) {
        if (step == (int)scaled) {
            r.add(0xb30, 0);
            r.add(0xb34, 0);
            r.add(0xb30, stepX << 4);
            r.add(0xb34, stepY << 4);
            r.add(0xb38, weights[0]);
            r.add(0xb3c, weights[1]);
            r.add(0xb40, shift);
        } else {
            const uint32_t out = dst.format == ISP_YUV420SP_LINEAR ? ISP_YUV420SP : dst.format;
            const bool same = !scaled;
            r.add(0xdc0, 0);
            r.add(0xdc0, dst.stripes << 12 | (same ? 3 : 8) << 17 | dst.stripeCode << 24 |
                         (out & 7) << 9 | (out >> 3) << 15);
            r.add(0xdc4, dst.pitch[0]);
            r.add(0xdc8, dst.pitch[1]);
            for (int i = 0; i < 3; i++)
                r.add(0xdcc + i * 4, dst.addr[i]);
            r.add(0xdd8, dst.stride[0]);
            r.add(0xddc, dst.stride[1]);
        }
    }
    if (cropped) {
        r.add(0xa50, 3);
        r.add(0xa54, 1 << 16);          /* 1:1 */
        r.add(0xa58, 1 << 16);
        r.add(0xa5c, ONE << 16 | ONE);
    }
    r.add(0x00, 4);
    r.add(0x290, 0);
    r.add(0x294, 0);
    r.add(0x298, 0);
    r.add(0x1c, listPhys);
    r.add(0x10, tiles.size());

    Job *job = new Job();
    job->mem[0] = srcMem;
    job->mem[1] = dstMem;
    job->mem[2] = list;
    srcMem->acquire();
    dstMem->acquire();
    if (mm_write(mMm, NULL, NULL, (uint32_t)job, JOB_ISP, sizeof(r), &r)) {
        ALOGE("job refused");
        delete job;
        return false;
    }
    return true;
}

HwComposer *getISPComposer()
{
    static IspComposer composer;
    return composer.init() ? &composer : NULL;
}

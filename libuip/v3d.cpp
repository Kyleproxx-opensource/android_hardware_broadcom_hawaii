/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * 2D work on the VideoCore IV 3D block: composition for the display, colour conversion, and
 * changes of layout. Each operation draws rectangles with a shader that computes everything from
 * the position of the pixel. The interface of the block is described in "VideoCore IV 3D
 * Architecture Reference Guide"; the shaders are at the end of this file.
 */
#define LOG_TAG "libuip-v3d"

#include <pthread.h>
#include <string.h>

#include <vector>

#include <cutils/log.h>
#include <hardware/hardware.h>

#include "formats.h"
#include "mm.h"
#include "pool.h"
#include "qpu.h"

#define JOB_BIN_RENDER  0x66000001
#define JOB_RENDER      0x66000002
#define TILE            64          /* pixels in the tile buffer, each way */
#define TILE_STATE      48          /* bytes the binner needs for each tile */
#define TILE_LIST       32          /* first block of a tile's list */
#define BIN_LIST_SIZE   4096
#define RECORD_SIZE     256         /* one rectangle: shader record, vertices, uniforms */
#define RECORD_VERTICES 16
#define RECORD_UNIFORMS 64
#define BLOCK_SIZE      4096
#define MAX_COORD       4095
#define MAX_TEXTURE     2048
#define MEM_FLAGS       (POOL_UNCACHED | POOL_USER_MAP | 8)

/* struct v3d_version_info_t in the kernel's drivers/char/broadcom/mm/v3d/v3d_bin_render.h */
struct V3dInfo {
    uint32_t technology, vpmSize, hdr, semaphores, tmus, qpus, slices, revision, tlbDouble,
             tlbSize, vriSize;
    uint32_t binAddr, binSize;      /* memory for tile lists, shared by all jobs */
};

/* 1 and 2 have the order of colours of HAL_PIXEL_FORMAT_*, as have 3 and 4, and 5 and 6 */
enum { FMT_RGBA = 1, FMT_BGRA, FMT_RGBX_, FMT_BGRX, FMT_RGB565, FMT_BGR565, FMT_RGBA5551,
       FMT_RGBA4444 };

/* control list instructions */
enum {
    CL_HALT = 0, CL_FLUSH = 4, CL_START_BINNING = 6, CL_INC_SEMAPHORE = 7, CL_WAIT_SEMAPHORE = 8,
    CL_NOP = 1, CL_BRANCH_SUB = 17, CL_STORE = 24, CL_STORE_END = 25, CL_STORE_GENERAL = 28,
    CL_LOAD_GENERAL = 29, CL_DRAW_ARRAYS = 33, CL_PRIMITIVE_FORMAT = 56, CL_NV_SHADER = 65,
    CL_CONFIG_BITS = 96, CL_CLIP_WINDOW = 102, CL_VIEWPORT_OFFSET = 103, CL_BINNING_CONFIG = 112,
    CL_RENDER_CONFIG = 113, CL_CLEAR_COLORS = 114, CL_TILE_COORDS = 115,
};

/* texture types; those above 15 are linear in memory */
enum { TEX_RGBA = 0, TEX_RGBX = 1, TEX_RGBA4444 = 2, TEX_RGBA5551 = 3, TEX_RGB565 = 4, TEX_L8 = 5,
       TEX_LA8 = 7, TEX_RGBA_LINEAR = 16, TEX_YUYV_LINEAR = 17 };

/* the shaders, some in two variants: source turned by 90 degrees or not */
enum { SH_OPAQUE, SH_BLEND = 2, SH_TILED_YUV = 4, SH_YUYV = 6, SH_SCALE_422 = 8, SH_LINEAR_SP = 10,
       SH_LINEAR_P, SH_LINEAR_422, SH_SWAP, SH_TILE_LUMA, SH_TILE_CHROMA, SH_COUNT };

static bool makeShader(int which, qpu::Program *p);

static uint32_t bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static bool is420(uint32_t format) { return format >= FMT_YUV420SP && format < FMT_YUV420SP + 4; }
static bool is422(uint32_t format) { return format >= FMT_YUV422 && format < FMT_YUV422 + 4; }
static bool is16(uint32_t format) { return format >= FMT_RGB565 && format <= FMT_RGBA4444; }
/* blue in the lowest bits */
static bool blueFirst(uint32_t format)
{
    return format == FMT_BGRA || format == FMT_BGRX || format == FMT_BGR565;
}

struct Rect {
    int left, top, right, bottom;
    int width() const { return right - left; }
    int height() const { return bottom - top; }
};

/* what a HwImgBuf says */
struct Image {
    HwMemHandle *mem;
    uint32_t phys, width, height, format, layout;
    Rect crop;

    bool read(HwImgBuf *buf) {
        uint32_t arg, size;
        void *virt;
        mem = NULL;
        buf->getMemHandle(&mem);
        buf->getGeometry(&width, &height);
        buf->getFormat(&format, &layout, &arg);
        buf->getCropRect((uint32_t *)&crop.left, (uint32_t *)&crop.top,
                         (uint32_t *)&crop.right, (uint32_t *)&crop.bottom);
        if (!mem || !width || !height)
            return false;
        mem->lock(&phys, &virt, &size);
        mem->unlock();
        return phys != 0;
    }
};

/* memory in use by the hardware, released when the job is done */
class Job {
public:
    ~Job() {
        for (HwMemHandle *m : mMem)
            m->release();
    }
    void use(HwMemHandle *mem) {
        mem->acquire();
        mMem.push_back(mem);
    }
    /* what is returned belongs to the job */
    uint8_t *alloc(uint32_t bytes, uint32_t align, uint32_t *phys) {
        HwMemHandle *mem = poolAlloc(bytes, align, MEM_FLAGS);
        if (!mem)
            return NULL;
        mMem.push_back(mem);
        void *virt;
        uint32_t size;
        mem->lock(phys, &virt, &size);
        mem->unlock();
        return (uint8_t *)virt;
    }

private:
    std::vector<HwMemHandle *> mMem;
};

/* writes a control list */
class List {
public:
    void start(uint8_t *at) { mStart = mAt = at; }
    uint32_t size() const { return mAt - mStart; }
    List &u8(uint32_t v) { *mAt++ = v; return *this; }
    List &u16(uint32_t v) { return u8(v).u8(v >> 8); }
    List &u32(uint32_t v) { return u16(v).u16(v >> 16); }
    List &zero(int n) { while (n--) u8(0); return *this; }

private:
    uint8_t *mStart, *mAt;
};

struct Shader {
    uint32_t phys;
    bool threaded;
};

/* Texture coordinates along x and y of the output: value at 0, and difference between pixels */
struct Mapping {
    float x, y, stepX, stepY;
};

/* One pass over an image: rectangles are added, then it is sent to the hardware. */
class Pass {
public:
    Pass(const V3dInfo &info, const Shader *shaders)
        : mInfo(info), mShaders(shaders), mJob(new Job), mRecords(NULL), mUsed(0) {}
    ~Pass() { delete mJob; }

    bool begin(HwMemHandle *mem, uint32_t phys, uint32_t width, uint32_t height, uint32_t bytes,
               bool tiled) {
        mPhys = phys;
        mWidth = width;
        mHeight = height;
        mBytes = bytes;
        mTiled = tiled;
        mTilesX = (width + TILE - 1) / TILE;
        mTilesY = (height + TILE - 1) / TILE;
        const uint32_t state = mTilesX * mTilesY * TILE_STATE;
        if (!width || !height || width > MAX_COORD || height > MAX_COORD ||
                state + mTilesX * mTilesY * TILE_LIST > mInfo.binSize)
            return false;
        mJob->use(mem);
        uint8_t *list = mJob->alloc(BIN_LIST_SIZE, 8, &mBinPhys);
        if (!list)
            return false;
        mBin.start(list);
        mBin.u8(CL_BINNING_CONFIG).u32(mInfo.binAddr).u32(mInfo.binSize - state)
            .u32(mInfo.binAddr + mInfo.binSize - state).u8(mTilesX).u8(mTilesY)
            .u8(4 /* the block clears the state */);
        mBin.u8(CL_START_BINNING);
        mBin.u8(CL_PRIMITIVE_FORMAT).u8(0x12 /* triangles, 16 bit indices */);
        mBin.u8(CL_CLIP_WINDOW).u16(0).u16(0).u16(width).u16(height);
        mBin.u8(CL_CONFIG_BITS).u8(3 /* both sides */).u8(0).u8(2 /* early z updates */);
        mBin.u8(CL_VIEWPORT_OFFSET).u16(0).u16(0);
        return true;
    }

    void use(HwMemHandle *mem) { mJob->use(mem); }

    bool draw(const Rect &r, int shader, const std::vector<uint32_t> &uniforms) {
        const int left = clamp(r.left, mWidth), right = clamp(r.right, mWidth);
        const int top = clamp(r.top, mHeight), bottom = clamp(r.bottom, mHeight);
        if (left >= right || top >= bottom)
            return true;                    /* nothing to see */
        if (mBin.size() + 32 > BIN_LIST_SIZE ||
                RECORD_UNIFORMS + uniforms.size() * 4 > RECORD_SIZE)
            return false;
        if (!mRecords || mUsed + RECORD_SIZE > BLOCK_SIZE) {
            mRecords = mJob->alloc(BLOCK_SIZE, 8, &mRecordsPhys);
            mUsed = 0;
            if (!mRecords)
                return false;
        }
        uint8_t *record = mRecords + mUsed;
        const uint32_t phys = mRecordsPhys + mUsed;
        mUsed += RECORD_SIZE;

        List l;
        l.start(record);
        l.u8(mShaders[shader].threaded ? 0 : 1).u8(12 /* bytes per vertex */).u8(0).u8(0);
        l.u32(mShaders[shader].phys).u32(phys + RECORD_UNIFORMS).u32(phys + RECORD_VERTICES);
        const int corners[4][2] = { { left, top }, { right, top }, { right, bottom },
                                    { left, bottom } };
        for (int i = 0; i < 4; i++)         /* position in 1/16 pixels, z, 1/w */
            l.u16(corners[i][0] * 16).u16(corners[i][1] * 16).u32(bits(1)).u32(bits(1));
        memcpy(record + RECORD_UNIFORMS, uniforms.data(), uniforms.size() * 4);

        mBin.u8(CL_NV_SHADER).u32(phys);
        mBin.u8(CL_DRAW_ARRAYS).u8(6 /* triangle fan */).u32(4).u32(0);
        return true;
    }

    /* Finishes the lists and queues the job. With "load", it starts with the pixels of that image,
     * else with zeros. */
    bool submit(mm_context *mm, const Image *load = NULL) {
        mBin.u8(CL_INC_SEMAPHORE).u8(5 /* flush all state */).u8(CL_NOP);

        uint32_t phys;
        uint8_t *list = mJob->alloc(64 + mTilesX * mTilesY * 20, 8, &phys);
        if (!list)
            return false;
        List l;
        l.start(list);
        l.u8(CL_CLEAR_COLORS).zero(13);
        l.u8(CL_RENDER_CONFIG).u32(mPhys).u16(mWidth).u16(mHeight)
            .u8((mBytes == 4 ? 1 << 2 : 2 << 2) | (mTiled ? 1 << 6 : 0)).u8(0);
        /* a store to nowhere, for the clear colours to take effect */
        l.u8(CL_TILE_COORDS).u8(0).u8(0);
        l.u8(CL_STORE_GENERAL).zero(6);
        l.u8(CL_NOP).u8(CL_NOP);
        l.u8(CL_WAIT_SEMAPHORE);
        l.u8(2 /* marker */);
        for (uint32_t y = 0; y < mTilesY; y++) {
            for (uint32_t x = 0; x < mTilesX; x++) {
                if (load)
                    l.u8(CL_LOAD_GENERAL).u8(load->layout == LAYOUT_TILED ? 0x11 : 0x01)
                        .u8(mBytes == 4 ? 0 : 2).u32(load->phys);
                l.u8(CL_TILE_COORDS).u8(x).u8(y);
                l.u8(CL_PRIMITIVE_FORMAT).u8(0x12);
                l.u8(CL_BRANCH_SUB).u32(mInfo.binAddr + (y * mTilesX + x) * TILE_LIST);
                l.u8(x == mTilesX - 1 && y == mTilesY - 1 ? CL_STORE_END : CL_STORE);
            }
        }
        uint32_t args[4] = { mBinPhys, mBinPhys + mBin.size(), phys, phys + l.size() };
        __sync_synchronize();
        Job *job = mJob;
        mJob = NULL;                    /* from here the callback deletes it */
        mm_write(mm, NULL, NULL, (uint32_t)job, JOB_BIN_RENDER, sizeof(args), args);
        return true;
    }

    uint32_t width() const { return mWidth; }
    uint32_t height() const { return mHeight; }

private:
    static int clamp(int v, int max) { return v < 0 ? 0 : v > max ? max : v; }

    const V3dInfo &mInfo;
    const Shader *mShaders;
    Job *mJob;
    uint32_t mPhys, mWidth, mHeight, mBytes, mTilesX, mTilesY;
    bool mTiled;
    List mBin;
    uint32_t mBinPhys;
    uint8_t *mRecords;
    uint32_t mRecordsPhys, mUsed;
};

/* --- uniforms, in the order the shaders at the end read them --- */

typedef std::vector<uint32_t> Uniforms;

/* from the centre of the first pixel of the source to the centre of the last */
static void along(float from, float to, float size, bool flip, int pos, int len, float *start,
                  float *step)
{
    float first = (from + 0.5f) / size, last = (to - 0.5f) / size;
    if (flip) {
        float f = first;
        first = last;
        last = f;
    }
    *step = (last - first) / (len > 1 ? len - 1 : 1);
    *start = first - pos * *step;
}

/* "scale" is the size of the plane, relative to the image, in both directions or only x */
static Mapping mapping(const Image &src, const Rect &dst, uint32_t transform, float scaleX = 1,
                       float scaleY = 1)
{
    const float l = src.crop.left * scaleX, r = src.crop.right * scaleX,
                t = src.crop.top * scaleY, b = src.crop.bottom * scaleY;
    const float w = src.width * scaleX, h = src.height * scaleY;
    const bool flipH = transform & HAL_TRANSFORM_FLIP_H, flipV = transform & HAL_TRANSFORM_FLIP_V;
    Mapping m;
    if (transform & HAL_TRANSFORM_ROT_90) {     /* clockwise, after the flips */
        along(t, b, h, !flipV, dst.left, dst.width(), &m.x, &m.stepX);
        along(l, r, w, flipH, dst.top, dst.height(), &m.y, &m.stepY);
    } else {
        along(l, r, w, flipH, dst.left, dst.width(), &m.x, &m.stepX);
        along(t, b, h, flipV, dst.top, dst.height(), &m.y, &m.stepY);
    }
    return m;
}

static void putTexture(Uniforms *u, const Mapping &m, uint32_t phys, uint32_t type, uint32_t width,
                       uint32_t height, bool nearest)
{
    u->push_back(bits(m.x));
    u->push_back(bits(m.y));
    u->push_back(bits(m.stepX));
    u->push_back(bits(m.stepY));
    u->push_back(phys | (type & 15) << 4);
    u->push_back((type >> 4) << 31 | (height & 2047) << 20 | (width & 2047) << 8 |
                 (nearest ? 0x90 : 0) | 5 /* clamp to the edges */);
}

/* BT.601, 16 to 235. "blueLow" also says which chroma is the first the shader takes. */
static void putMatrix(Uniforms *u, bool blueLow)
{
    const float y = 1.164f, rv = 1.596f, bu = 2.018f, gu = -0.391f, gv = -0.813f;
    const float black = -y * 16 / 255, zero = -128 / 255.f;
    const float first = blueLow ? bu : rv, second = blueLow ? rv : bu;
    const float values[] = { y, first, second, blueLow ? gu : gv, blueLow ? gv : gu,
                             black + zero * first, black + zero * second,
                             black + zero * (gu + gv) };
    for (float v : values)
        u->push_back(bits(v));
    u->push_back(0xff000000);
}

/* where the two chroma values are, as shifts */
static void putChroma(Uniforms *u, uint32_t shiftU, uint32_t shiftV, bool blueLow)
{
    u->push_back(blueLow ? shiftU : shiftV);
    u->push_back(blueLow ? shiftV : shiftU);
}

/* Draws "src" from a texture. Returns the shader, or -1 if there is none for the format. */
static int fromTexture(const Image &src, const Rect &dst, uint32_t transform, uint32_t dstFormat,
                       Uniforms *u)
{
    const bool linear = src.layout == LAYOUT_LINEAR, blueLow = blueFirst(dstFormat);
    const int turned = transform & HAL_TRANSFORM_ROT_90 ? 1 : 0;
    const Mapping m = mapping(src, dst, transform);
    const bool unscaled = src.crop.width() == (turned ? dst.height() : dst.width()) &&
                          src.crop.height() == (turned ? dst.width() : dst.height());
    if (src.width > MAX_TEXTURE || src.height > MAX_TEXTURE ||
            (!linear && src.layout != LAYOUT_TILED))
        return -1;

    if (src.format == FMT_YUV420SP || src.format == FMT_YUV420SP + 1) {
        if (linear)
            return -1;
        putTexture(u, m, src.phys, TEX_L8, src.width, src.height, false);
        putTexture(u, mapping(src, dst, transform, 0.5f, 0.5f),
                   src.phys + src.width * src.height, TEX_LA8, src.width / 2, src.height / 2,
                   false);
        const bool vFirst = src.format != FMT_YUV420SP;
        putChroma(u, vFirst ? 24 : 0, vFirst ? 0 : 24, blueLow);
        putMatrix(u, blueLow);
        return SH_TILED_YUV + turned;
    }
    if (src.format == FMT_YUV422 + 2 || src.format == FMT_YUV422 + 3) {
        if (!linear)
            return -1;
        putTexture(u, m, src.phys, TEX_YUYV_LINEAR, src.width, src.height, unscaled);
        const bool vFirst = src.format == FMT_YUV422 + 3;
        putChroma(u, vFirst ? 16 : 8, vFirst ? 8 : 16, blueLow);
        putMatrix(u, blueLow);
        return SH_YUYV + turned;
    }

    uint32_t type;
    bool blend = false;
    switch (src.format) {
    case FMT_RGBA:
    case FMT_BGRA:
        type = linear ? TEX_RGBA_LINEAR : TEX_RGBA;
        blend = true;
        break;
    case FMT_RGBX_:
    case FMT_BGRX:
        type = linear ? TEX_RGBA_LINEAR : TEX_RGBX;
        break;
    case FMT_RGB565:
    case FMT_BGR565:
        type = TEX_RGB565;
        break;
    case FMT_RGBA5551:
        type = TEX_RGBA5551;
        blend = true;
        break;
    case FMT_RGBA4444:
        type = TEX_RGBA4444;
        blend = true;
        break;
    default:
        return -1;
    }
    if (linear && type != TEX_RGBA_LINEAR)
        return -1;                      /* the block reads no others */
    putTexture(u, m, src.phys, type, src.width, src.height, unscaled);
    u->push_back(0x00ff00ff);
    u->push_back(0xff00ff00);
    u->push_back(blueFirst(src.format) != blueLow ? 16 : 0);
    return (blend ? SH_BLEND : SH_OPAQUE) + turned;
}

/* The same for YUV that is not tiled: pixels are read from memory one to one, starting with the
 * first of the source at 0, 0. "column" is where a stripe goes. */
static int fromMemory(const Image &src, uint32_t luma, uint32_t chroma, uint32_t stride,
                      uint32_t column, uint32_t dstFormat, Uniforms *u)
{
    const bool blueLow = blueFirst(dstFormat);
    const bool vFirst = (src.format & 1) != 0;          /* true for all of them */
    if (is422(src.format)) {
        const bool yuyv = src.format >= FMT_YUV422 + 2;
        const uint32_t first = yuyv ? 8 : 0, second = first + 16;
        u->push_back(stride);
        u->push_back(luma);
        u->push_back(yuyv ? 0 : 8);
        putChroma(u, vFirst ? second : first, vFirst ? first : second, blueLow);
        putMatrix(u, blueLow);
        return SH_LINEAR_422;
    }
    u->push_back(stride);
    u->push_back(luma - column);
    if (src.format < FMT_YUV420P) {
        u->push_back(stride);
        u->push_back(~1u);
        u->push_back(chroma - column);
        putChroma(u, vFirst ? 8 : 0, vFirst ? 0 : 8, blueLow);
        putMatrix(u, blueLow);
        return SH_LINEAR_SP;
    }
    const uint32_t other = chroma + stride / 2 * (src.height / 2);
    const uint32_t cb = vFirst ? other : chroma, cr = vFirst ? chroma : other;
    u->push_back(stride / 2);
    u->push_back(blueLow ? cb : cr);
    u->push_back(blueLow ? cr : cb);
    putMatrix(u, blueLow);
    return SH_LINEAR_P;
}

/* --- the composer --- */

class V3dComposer : public HwComposer {
public:
    V3dComposer() : mMm(NULL), mCode(NULL), mPass(NULL) { pthread_mutex_init(&mLock, NULL); }
    ~V3dComposer() {
        delete mPass;
        if (mMm) {
            mm_sync(mMm);
            mm_close(mMm);
        }
        if (mCode)
            mCode->release();
        pthread_mutex_destroy(&mLock);
    }

    bool init() {
        pthread_mutex_lock(&mLock);
        bool ok = mMm != NULL || open();
        pthread_mutex_unlock(&mLock);
        return ok;
    }

    int barrier() const { mm_sync(mMm); return 0; }
    mm_context *getInterlock() { return mMm; }

    int begin(HwImgBuf *dst, uint32_t) {
        pthread_mutex_lock(&mLock);
        delete mPass;
        mPass = NULL;
        bool ok = dst && mTarget.read(dst) && mTarget.format >= FMT_RGBA &&
                  mTarget.format <= FMT_BGR565;
        if (ok) {
            mPass = new Pass(mInfo, mShaders);
            ok = mPass->begin(mTarget.mem, mTarget.phys, mTarget.width, mTarget.height,
                              is16(mTarget.format) ? 2 : 4, mTarget.layout == LAYOUT_TILED);
            if (!ok) {
                delete mPass;
                mPass = NULL;
            }
        }
        pthread_mutex_unlock(&mLock);
        ALOGE_IF(!ok, "cannot draw to this buffer");
        return ok ? 0 : 1;
    }

    int draw(HwImgBuf *src, HwImgOp *op) {
        Image img;
        Rect rect;
        uint32_t transform;
        if (!src || !op || !img.read(src))
            return 1;
        readOp(op, &rect, &transform);
        pthread_mutex_lock(&mLock);
        bool ok = mPass && layer(img, rect, transform);
        pthread_mutex_unlock(&mLock);
        if (!ok) {
            ALOGE("cannot draw this layer");
            src->dump(1);
            op->dump(1);
        }
        return ok ? 0 : 2;
    }

    int end(uint32_t sync) {
        pthread_mutex_lock(&mLock);
        bool ok = mPass && mPass->submit(mMm);
        delete mPass;
        mPass = NULL;
        pthread_mutex_unlock(&mLock);
        if (ok && sync)
            barrier();
        return ok ? 0 : 1;
    }

    int imgProcess(HwImgBuf *src, HwImgBuf *dst, HwImgOp *op, uint32_t sync) {
        Image in, out;
        Rect rect;
        uint32_t transform;
        if (!src || !dst || !op || !in.read(src) || !out.read(dst))
            return 1;
        readOp(op, &rect, &transform);
        pthread_mutex_lock(&mLock);
        bool ok = convert(in, out, rect, transform);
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
    static void done(void *, uint32_t, uint32_t id, void *) { delete (Job *)id; }
    static void readOp(HwImgOp *op, Rect *r, uint32_t *transform) {
        op->getRect((uint32_t *)&r->left, (uint32_t *)&r->top, (uint32_t *)&r->right,
                    (uint32_t *)&r->bottom);
        *transform = 0;
        op->getTransform(transform);
    }
    bool open();
    bool layer(Image img, const Rect &rect, uint32_t transform);
    bool convert(const Image &in, const Image &out, const Rect &rect, uint32_t transform);
    bool yuvToRgb(const Image &in, const Image &out, const Rect &rect);
    bool copy(const Image &in, const Image &out);
    bool tile420(const Image &in, const Image &out);
    bool scale422(const Image &in, const Image &out, const Rect &rect, uint32_t transform);
    /* one rectangle, or a copy if "shader" is negative, to "bytes" per pixel */
    bool single(const Image &in, const Image &out, uint32_t width, uint32_t bytes,
                const Rect &rect, int shader, const Uniforms &u, bool load);

    mm_context *mMm;
    V3dInfo mInfo;
    HwMemHandle *mCode;
    Shader mShaders[SH_COUNT];
    Pass *mPass;            /* composition in progress */
    Image mTarget;
    pthread_mutex_t mLock;
};

bool V3dComposer::open()
{
    std::vector<uint64_t> code[SH_COUNT];
    uint32_t bytes = 0, phys, size;
    for (int i = 0; i < SH_COUNT; i++) {
        qpu::Program p;
        mShaders[i].threaded = makeShader(i, &p);
        if (!p.assemble(&code[i])) {
            ALOGE("shader %d is broken", i);
            return false;
        }
        bytes += code[i].size() * 8;
    }
    mCode = poolAlloc(bytes, 8, MEM_FLAGS);
    if (!mCode)
        return false;
    void *virt;
    mCode->lock(&phys, &virt, &size);
    uint8_t *at = (uint8_t *)virt;
    for (int i = 0; i < SH_COUNT; i++) {
        mShaders[i].phys = phys + (at - (uint8_t *)virt);
        memcpy(at, code[i].data(), code[i].size() * 8);
        at += code[i].size() * 8;
    }
    mCode->unlock();

    mMm = mm_open(MM_V3D, done, this);
    memset(&mInfo, 0, sizeof(mInfo));
    mm_version_info info = { sizeof(mInfo), &mInfo };
    if (mMm && (mm_get_version_info(mMm, &info) || !mInfo.binSize)) {
        mm_close(mMm);
        mMm = NULL;
    }
    if (!mMm) {
        ALOGE("cannot open the device");
        mCode->release();
        mCode = NULL;
    }
    return mMm != NULL;
}

/* where the pixels of each stripe are; false if the image has none */
struct Stripes {
    uint32_t width, count, size, chroma;

    bool read(const Image &img) {
        if (img.format != FMT_YUV420SP && img.format != FMT_YUV420SP + 1)
            return false;
        if (img.layout < LAYOUT_STRIPE32 || img.layout > LAYOUT_STRIPE256)
            return false;
        width = 32 << (img.layout - LAYOUT_STRIPE32);
        count = (img.width + width - 1) / width;
        chroma = stripeLuma(width, img.height);
        size = stripeSize(width, img.height);
        if (img.height > 1344) {                /* all the chroma comes after all the luma */
            size = chroma | 4096;
            chroma = size * count;
        }
        return true;
    }
};

bool V3dComposer::single(const Image &in, const Image &out, uint32_t width, uint32_t bytes,
                         const Rect &rect, int shader, const Uniforms &u, bool load)
{
    Pass pass(mInfo, mShaders);
    if (!pass.begin(out.mem, out.phys, width, out.height, bytes, out.layout == LAYOUT_TILED))
        return false;
    pass.use(in.mem);
    if (shader >= 0 && !pass.draw(rect, shader, u))
        return false;
    return pass.submit(mMm, load ? &in : NULL);
}

bool V3dComposer::yuvToRgb(const Image &in, const Image &out, const Rect &rect)
{
    Pass pass(mInfo, mShaders);
    if (!pass.begin(out.mem, out.phys, out.width, out.height, 4, out.layout == LAYOUT_TILED))
        return false;
    pass.use(in.mem);
    Stripes s;
    if (s.read(in)) {
        for (uint32_t i = 0; i < s.count; i++) {
            Uniforms u;
            const Rect column = { (int)(i * s.width), 0, (int)((i + 1) * s.width),
                                  (int)in.height };
            int shader = fromMemory(in, in.phys + i * s.size, in.phys + s.chroma + i * s.size,
                                    s.width, column.left, out.format, &u);
            if (!pass.draw(column, shader, u))
                return false;
        }
    } else {
        if (in.layout != LAYOUT_LINEAR)
            return false;
        Uniforms u;
        int shader = fromMemory(in, in.phys, in.phys + in.width * in.height,
                                is422(in.format) ? in.width * 2 : in.width, 0, out.format, &u);
        if (!pass.draw(rect, shader, u))
            return false;
    }
    return pass.submit(mMm);
}

/* all pixels, only the layout may change */
bool V3dComposer::copy(const Image &in, const Image &out)
{
    if (in.width != out.width)
        return false;                   /* the block takes one width for both */
    Image dst = out;
    if (dst.height > in.height)
        dst.height = in.height;
    const bool half = is16(in.format) || is422(in.format);
    return single(in, dst, half ? out.width / 2 : out.width, 4, Rect(), -1, Uniforms(), true);
}

/* Stripes to tiles, 8 bits luma and 16 bits chroma. The tiles are drawn with 32 bits per pixel:
 * the smallest unit of tiled images has 64 bytes in any format. */
bool V3dComposer::tile420(const Image &in, const Image &out)
{
    Stripes s;
    if (!s.read(in) || in.format != out.format)
        return false;
    for (int plane = 0; plane < 2; plane++) {
        const uint32_t width = plane ? out.width / 4 : out.width / 2;
        const uint32_t phys = out.phys + (plane ? out.width * out.height : 0);
        const int column = plane ? s.width / 4 : s.width / 2;
        Pass pass(mInfo, mShaders);
        if (!pass.begin(out.mem, phys, width, out.height / 2, 4, true))
            return false;
        pass.use(in.mem);
        for (uint32_t i = 0; i < s.count; i++) {
            const Rect r = { column * (int)i, 0, column * (int)(i + 1), (int)in.height / 2 };
            Uniforms u;
            u.push_back(s.width);
            u.push_back(in.phys + i * s.size + (plane ? s.chroma : 0) - i * s.width);
            if (!pass.draw(r, plane ? SH_TILE_CHROMA : SH_TILE_LUMA, u))
                return false;
        }
        if (!pass.submit(mMm))
            return false;
    }
    return true;
}

/* 4:2:2, two pixels in 32 bits, which is what is drawn. Luma and chroma come from the same memory,
 * taken as a texture of 16 and one of 32 bits per pixel. */
bool V3dComposer::scale422(const Image &in, const Image &out, const Rect &rect, uint32_t transform)
{
    if (in.width > MAX_TEXTURE || in.height > MAX_TEXTURE)
        return false;
    HwImgBuf *buf = HwImgBuf::create(in.width / 2, in.height, FMT_RGBA, LAYOUT_TILED, 1);
    Image tmp;
    if (!buf || !tmp.read(buf) || !single(in, tmp, tmp.width, 4, Rect(), -1, Uniforms(), true)) {
        delete buf;
        return false;
    }
    Image all = in;
    all.phys = tmp.phys;
    all.mem = tmp.mem;
    all.layout = LAYOUT_TILED;

    const bool turned = transform & HAL_TRANSFORM_ROT_90, yuyv = in.format >= FMT_YUV422 + 2;
    const Rect half = { rect.left / 2, rect.top, rect.right / 2, rect.bottom };
    Uniforms u;
    putTexture(&u, mapping(all, half, transform, 0.5f), all.phys, TEX_RGBA, in.width / 2,
               in.height, false);
    Mapping m = mapping(all, rect, transform);
    const float next = m.stepX;
    m.stepX *= 2;
    putTexture(&u, m, all.phys, TEX_LA8, in.width, in.height, false);
    m.x += next;
    putTexture(&u, m, all.phys, TEX_LA8, in.width, in.height, false);
    u.push_back(yuyv ? 0xff00ff00 : 0x00ff00ff);
    for (int i = 0; i < 2; i++) {
        u.push_back(yuyv ? 0 : 24);
        u.push_back(0xff);
        u.push_back(i * 16 + (yuyv ? 0 : 8));
    }
    bool ok = single(all, out, out.width / 2, 4, half, SH_SCALE_422 + turned, u, false);
    delete buf;         /* the jobs keep the memory */
    return ok;
}

bool V3dComposer::convert(const Image &in, const Image &out, const Rect &rect, uint32_t transform)
{
    Uniforms u;
    const bool linear = in.layout == LAYOUT_LINEAR, toLinear = out.layout == LAYOUT_LINEAR;
    if ((!toLinear && out.layout != LAYOUT_TILED) || (transform & ~7u))
        return false;

    if (out.format >= FMT_RGBA && out.format <= FMT_BGRX) {
        if (is420(in.format) || is422(in.format)) {
            if (in.layout != LAYOUT_TILED)
                return yuvToRgb(in, out, rect);
            int shader = fromTexture(in, rect, transform, out.format, &u);
            return shader >= 0 && single(in, out, out.width, 4, rect, shader, u, false);
        }
        if (in.format == out.format && in.format == FMT_RGBA && linear && toLinear) {
            /* the only one that scales */
            int shader = fromTexture(in, rect, transform, out.format, &u);
            return shader >= 0 && single(in, out, out.width, 4, rect, shader, u, false);
        }
    }
    if (is420(in.format))
        return toLinear ? false : tile420(in, out);
    if (is422(in.format))
        return in.format == out.format && linear && toLinear &&
               scale422(in, out, rect, transform);
    if (in.format < FMT_RGBA || in.format > FMT_RGBA4444)
        return false;
    if (in.format == out.format)
        return copy(in, out);
    /* red and blue change places */
    if (in.format > FMT_BGR565 || ((in.format - 1) ^ 1) != out.format - 1 ||
            in.width != out.width || in.height != out.height)
        return false;
    u.push_back(0x00ff00ff);
    u.push_back(0xff00ff00);
    u.push_back(16);
    return single(in, out, out.width, is16(in.format) ? 2 : 4, rect, SH_SWAP, u, true);
}

bool V3dComposer::layer(Image img, const Rect &rect, uint32_t transform)
{
    HwImgBuf *buf = NULL;
    if (transform & ~7u)
        return false;
    if (img.layout != LAYOUT_TILED && (is420(img.format) || img.format == FMT_YUV422 ||
                                       img.format == FMT_YUV422 + 1)) {
        /* cannot be used as a texture */
        Image tmp;
        const Rect all = { 0, 0, (int)img.width, (int)img.height };
        buf = HwImgBuf::create(ALIGN_UP(img.width, 32), ALIGN_UP(img.height, 32), FMT_RGBA,
                               LAYOUT_TILED, 1);
        if (!buf || !tmp.read(buf) || !yuvToRgb(img, tmp, all)) {
            delete buf;
            return false;
        }
        tmp.crop = img.crop;
        tmp.format = FMT_RGBX_;                 /* opaque */
        img = tmp;
    }
    Uniforms u;
    int shader = fromTexture(img, rect, transform, mTarget.format, &u);
    bool ok = shader >= 0 && mPass->draw(rect, shader, u);
    if (ok)
        mPass->use(img.mem);
    delete buf;
    return ok;
}

HwComposer *getV3DComposer()
{
    static V3dComposer composer;
    return composer.init() ? &composer : NULL;
}

/* --- shaders ---
 *
 * They run on 16 pixels at a time. Two threads share a core: around its reads from memory a
 * thread gives way to the other, which costs it the contents of r0 to r3. There is room for the
 * results of two reads per thread. */

using namespace qpu;

/* Asks for a pixel of a texture. Takes the six uniforms of putTexture(), two of them for the
 * texture unit. Uses ra0 and ra1. */
static void sample(Program &p, bool turned, Sig sig)
{
    p.add(ITOF, r0, XCOORD, XCOORD).mmov(ra(0), UNIF);
    p.add(ITOF, r1, YCOORD, YCOORD).mmov(ra(1), UNIF);
    p.mul(FMUL, r0, r0, UNIF);
    p.add(FADD, r0, r0, ra(0)).mul(FMUL, r1, r1, UNIF).sig(sig);
    /* a switch of threads happens after these two; the second write starts the read */
    if (turned) {
        p.mov(TMU_T, r0);
        p.add(FADD, TMU_S, r1, ra(1));
    } else {
        p.add(FADD, TMU_T, r1, ra(1));
        p.mov(TMU_S, r0);
    }
}

/* Converts and writes a pixel from the low bytes of ra0 (luma), ra1 and ra2 (chroma). The last must
 * have been written before the previous instruction. Uniforms: putMatrix(). */
static void writeYuv(Program &p)
{
    p.mul(FMUL, r0, ra(0), UNIF).unpackA(BYTE_A);
    p.mul(FMUL, r1, ra(1), UNIF).unpackA(BYTE_A);
    p.add(FADD, r1, r1, r0).mul(FMUL, r2, ra(2), UNIF).unpackA(BYTE_A);
    p.add(FADD, r2, r2, r0).mul(FMUL, r3, ra(1), UNIF).unpackA(BYTE_A);
    p.add(FADD, r0, r0, r3).mul(FMUL, r3, ra(2), UNIF).unpackA(BYTE_A);
    p.add(FADD, r0, r0, r3);
    p.add(FADD, r1, r1, UNIF);
    p.add(FADD, r2, r2, UNIF).mmov(r3, r1).packMul(BYTE_A);
    p.add(FADD, r0, r0, UNIF).mmov(r3, r2).packMul(BYTE_C);
    p.mmov(r3, r0).packMul(BYTE_B);
    p.add(OR, TLB_COLOR, r3, UNIF).sig(WAIT_SB);
    p.end();
}

/* r4 to r0, with or without exchange of red and blue */
static void order(Program &p, Reg out)
{
    p.add(AND, r1, r4, UNIF);
    p.add(AND, r0, r4, UNIF);
    p.add(ROR, r1, r1, UNIF);
    p.add(OR, out, r1, r0);
}

static void rgb(Program &p, bool turned, bool blend)
{
    sample(p, turned, LAST_THRSW);
    p.nop().sig(LDTMU0);
    if (!blend) {
        order(p, r0);
        p.mov(TLB_COLOR, r0).sig(WAIT_SB);
    } else {
        /* colours are multiplied by alpha already */
        order(p, r0);
        p.mov(ra(0), r0);
        p.nop().sig(WAIT_SB);
        p.add(NOT, r1, ra(0), ra(0)).unpackA(REP_D).sig(COLOR_LOAD);
        p.mul(V8MULD, r1, r1, r4);
        p.mul(V8ADDS, TLB_COLOR, r1, r0);
    }
    p.end();
}

static void tiledYuv(Program &p, bool turned)
{
    sample(p, turned, NONE);
    sample(p, turned, LAST_THRSW);
    p.nop().sig(LDTMU0);
    p.mov(ra(0), r4).sig(LDTMU0);
    p.add(SHR, ra(1), r4, UNIF);
    p.add(SHR, ra(2), r4, UNIF);
    writeYuv(p);
}

static void yuyv(Program &p, bool turned)
{
    sample(p, turned, LAST_THRSW);
    p.nop().sig(LDTMU0);
    p.mov(ra(0), r4);
    p.add(SHR, ra(1), r4, UNIF);
    p.add(SHR, ra(2), r4, UNIF);
    writeYuv(p);
}

static void scale422(Program &p, bool turned)
{
    sample(p, turned, THRSW);
    p.nop().sig(LDTMU0);
    p.mov(ra(4), r4);
    sample(p, turned, NONE);
    sample(p, turned, LAST_THRSW);
    p.nop().sig(LDTMU0);
    p.add(AND, r0, ra(4), UNIF);        /* chroma, then the two pixels */
    for (int i = 0; i < 2; i++) {
        Inst &first = p.add(SHR, r1, r4, UNIF);
        if (i == 0)
            first.sig(LDTMU0);
        p.add(AND, r1, r1, UNIF);
        p.add(SHL, r1, r1, UNIF);
        p.add(OR, r0, r0, r1);
    }
    p.mov(TLB_COLOR, r0).sig(WAIT_SB);
    p.end();
}

/* Memory is read in words of 32 bits, whatever the low bits of the address. Shifts take the low 5
 * bits: that of 8 times the address brings the byte down. */

/* address of the luma to r0, uniforms: stride, address */
static void lumaAddress(Program &p)
{
    p.mov(r1, YCOORD).mul(MUL24, r0, YCOORD, UNIF);
    p.add(ADD, r0, r0, XCOORD);
    p.add(ADD, r0, r0, UNIF);
    p.add(SHL, ra(4), r0, imm(3));
}

static void linearSp(Program &p)
{
    lumaAddress(p);
    p.add(SHR, r1, r1, imm(1));
    p.mul(MUL24, r1, r1, UNIF);
    p.add(AND, r2, XCOORD, UNIF);
    p.add(ADD, r1, r1, r2);
    p.add(ADD, r1, r1, UNIF);
    p.add(SHL, r2, r1, imm(3));
    p.add(ADD, ra(5), r2, UNIF);
    p.add(ADD, ra(6), r2, UNIF).sig(LAST_THRSW);
    p.mov(TMU_S, r0);
    p.mov(TMU_S, r1);
    p.nop().sig(LDTMU0);
    p.add(SHR, ra(0), r4, ra(4)).sig(LDTMU0);
    p.add(SHR, ra(1), r4, ra(5));
    p.add(SHR, ra(2), r4, ra(6));
    writeYuv(p);
}

static void linearP(Program &p)
{
    lumaAddress(p);
    p.add(SHR, r1, r1, imm(1));
    p.mul(MUL24, r1, r1, UNIF);
    p.add(SHR, r2, XCOORD, imm(1));
    p.add(ADD, r2, r2, r1);
    p.add(ADD, r1, r2, UNIF);
    p.add(ADD, r2, r2, UNIF);
    p.add(SHL, ra(5), r1, imm(3));
    p.mov(ra(6), r2).sig(THRSW);
    p.mov(TMU_S, r0);
    p.mov(TMU_S, r1);
    p.nop().sig(LDTMU0);
    p.add(SHR, ra(0), r4, ra(4)).sig(LDTMU0);
    p.add(SHR, ra(1), r4, ra(5)).sig(LAST_THRSW);
    p.mov(TMU_S, ra(6));
    p.add(SHL, ra(6), ra(6), imm(3));
    p.nop().sig(LDTMU0);
    p.nop();
    p.add(SHR, ra(2), r4, ra(6));
    writeYuv(p);
}

static void linear422(Program &p)
{
    p.mul(MUL24, r0, YCOORD, UNIF);
    p.add(ADD, r1, XCOORD, XCOORD);
    p.add(ADD, r0, r0, r1);
    p.add(ADD, r0, r0, UNIF);
    p.add(SHL, r1, r1, imm(3));         /* 16 for every other pixel */
    p.add(ADD, ra(4), r1, UNIF).sig(LAST_THRSW);
    p.mov(TMU_S, r0);
    p.nop();
    p.nop().sig(LDTMU0);
    p.add(SHR, ra(0), r4, ra(4));
    p.add(SHR, ra(1), r4, UNIF);
    p.add(SHR, ra(2), r4, UNIF);
    writeYuv(p);
}

/* works on what was loaded into the tile buffer */
static void swap(Program &p)
{
    p.nop();
    p.nop();
    p.nop();                            /* no waiting in the first two */
    p.nop().sig(WAIT_SB);
    p.nop().sig(COLOR_LOAD);
    order(p, TLB_COLOR);
    p.end();
}

/* The units of 64 bytes have 8 rows of 8 pixels with 8 bits each, or 4 rows of 4 with 32: two of
 * the former side by side are above each other in the latter. Uniforms: stride, address. */
static void tileLuma(Program &p)
{
    p.add(SHR, r0, XCOORD, imm(1));
    p.add(AND, r0, r0, imm(1));
    p.add(ADD, r1, YCOORD, YCOORD);
    p.add(ADD, r0, r0, r1);
    p.mul(MUL24, r0, r0, UNIF);
    p.add(SHR, r1, XCOORD, imm(2));
    p.add(SHL, r1, r1, imm(3));
    p.add(ADD, r0, r0, r1);
    p.add(AND, r1, XCOORD, imm(1));
    p.add(SHL, r1, r1, imm(2));
    p.add(ADD, r0, r0, r1).sig(LAST_THRSW);
    p.add(ADD, TMU_S, r0, UNIF);
    p.nop();
    p.nop().sig(LDTMU0);
    p.mov(TLB_COLOR, r4).sig(WAIT_SB);
    p.end();
}

/* here rows are the same */
static void tileChroma(Program &p)
{
    p.mul(MUL24, r0, YCOORD, UNIF);
    p.add(SHL, r1, XCOORD, imm(2));
    p.add(ADD, r0, r0, r1).sig(LAST_THRSW);
    p.add(ADD, TMU_S, r0, UNIF);
    p.nop();
    p.nop().sig(LDTMU0);
    p.mov(TLB_COLOR, r4).sig(WAIT_SB);
    p.end();
}

/* returns whether it can share a core */
static bool makeShader(int which, Program *p)
{
    switch (which) {
    case SH_OPAQUE:         rgb(*p, false, false); break;
    case SH_OPAQUE + 1:     rgb(*p, true, false); break;
    case SH_BLEND:          rgb(*p, false, true); break;
    case SH_BLEND + 1:      rgb(*p, true, true); break;
    case SH_TILED_YUV:      tiledYuv(*p, false); break;
    case SH_TILED_YUV + 1:  tiledYuv(*p, true); break;
    case SH_YUYV:           yuyv(*p, false); break;
    case SH_YUYV + 1:       yuyv(*p, true); break;
    case SH_SCALE_422:      scale422(*p, false); break;
    case SH_SCALE_422 + 1:  scale422(*p, true); break;
    case SH_LINEAR_SP:      linearSp(*p); break;
    case SH_LINEAR_P:       linearP(*p); break;
    case SH_LINEAR_422:     linear422(*p); break;
    case SH_TILE_LUMA:      tileLuma(*p); break;
    case SH_TILE_CHROMA:    tileChroma(*p); break;
    case SH_SWAP:           swap(*p); return false;
    }
    return true;
}

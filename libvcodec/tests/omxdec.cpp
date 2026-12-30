/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * omxdec <component> <file.264> <frames.yuv|-> [trace file]
 *
 * Decodes an H.264 stream (with start codes) with an OpenMAX component, without Android's media
 * service. Writes the visible part of the frames as planar YUV 4:2:0, to be compared with what
 * another decoder makes of the same stream. With a trace file, it also writes there all jobs for
 * the video hardware.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <deque>
#include <vector>

#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_Video.h>

struct mm_context;

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gCond = PTHREAD_COND_INITIALIZER;
static std::deque<OMX_BUFFERHEADERTYPE *> gInput, gOutput;
static int gCommands, gSettings, gError;
static FILE *gTrace;

/* --- the jobs --- */

/* This program comes before libuip in the search for symbols */
extern "C" __attribute__((visibility("default")))
ssize_t mm_write(mm_context *mm, mm_context *after, mm_context *before, uint32_t id, uint32_t type,
                 uint32_t size, void *data)
{
    typedef ssize_t (*Write)(mm_context *, mm_context *, mm_context *, uint32_t, uint32_t, uint32_t,
                             void *);
    static Write next;
    static void *(*unaddr)(uint32_t);
    if (!next) {
        void *lib = dlopen("libuip.so", RTLD_NOW);
        next = (Write)dlsym(lib, "mm_write");
        unaddr = (void *(*)(uint32_t))dlsym(lib, "rtos_hw_unaddr");
    }
    if (gTrace && size && data) {
        pthread_mutex_lock(&gLock);
        /* all entries: type, id, number of bytes, bytes */
        uint32_t head[3] = { type, id, size };
        fwrite(head, 4, 3, gTrace);
        fwrite(data, 1, size, gTrace);
        const uint32_t *job = (const uint32_t *)data;
        /* the memory of the VCE and the commands of the CABAC unit are not part of the job */
        uint32_t phys[2] = {}, bytes[2] = {};
        if (type >= 0x67030001 && type <= 0x67030003) {
            phys[0] = job[1];
            bytes[0] = job[0];
        } else if (type == 0x67020001 || type == 0x67020002) {
            phys[0] = job[3];
            bytes[0] = 4096;
            phys[1] = job[1];
            bytes[1] = 2048;
        }
        for (int i = 0; i < 2; i++) {
            void *virt = phys[i] && unaddr ? unaddr(phys[i]) : NULL;
            if (!virt)
                continue;
            uint32_t extra[3] = { 0xffff0000u + i, phys[i], bytes[i] };
            fwrite(extra, 4, 3, gTrace);
            fwrite(virt, 1, bytes[i], gTrace);
        }
        pthread_mutex_unlock(&gLock);
    }
    return next(mm, after, before, id, type, size, data);
}

/* --- OpenMAX --- */

static OMX_ERRORTYPE onEvent(OMX_HANDLETYPE, OMX_PTR, OMX_EVENTTYPE event, OMX_U32 a, OMX_U32 b,
                             OMX_PTR)
{
    pthread_mutex_lock(&gLock);
    if (event == OMX_EventCmdComplete)
        gCommands++;
    else if (event == OMX_EventPortSettingsChanged && (b == 0 || b == OMX_IndexParamPortDefinition))
        gSettings++;
    else if (event == OMX_EventError)
        gError = a;
    pthread_cond_broadcast(&gCond);
    pthread_mutex_unlock(&gLock);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE onEmpty(OMX_HANDLETYPE, OMX_PTR, OMX_BUFFERHEADERTYPE *b)
{
    pthread_mutex_lock(&gLock);
    gInput.push_back(b);
    pthread_cond_broadcast(&gCond);
    pthread_mutex_unlock(&gLock);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE onFill(OMX_HANDLETYPE, OMX_PTR, OMX_BUFFERHEADERTYPE *b)
{
    pthread_mutex_lock(&gLock);
    gOutput.push_back(b);
    pthread_cond_broadcast(&gCond);
    pthread_mutex_unlock(&gLock);
    return OMX_ErrorNone;
}

/* with the lock; false after 5 seconds */
static bool sleepABit()
{
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += 5;
    return pthread_cond_timedwait(&gCond, &gLock, &t) == 0;
}

static void waitCommands(int count)
{
    pthread_mutex_lock(&gLock);
    while (gCommands < count && !gError && sleepABit())
        ;
    if (gCommands < count)
        fprintf(stderr, "command %d not done, error 0x%x\n", count, gError);
    pthread_mutex_unlock(&gLock);
}

template <class T> static void init(T *t)
{
    memset(t, 0, sizeof(*t));
    t->nSize = sizeof(*t);
    t->nVersion.s.nVersionMajor = 1;
}

static OMX_PARAM_PORTDEFINITIONTYPE definition(OMX_HANDLETYPE h, int port)
{
    OMX_PARAM_PORTDEFINITIONTYPE def;
    init(&def);
    def.nPortIndex = port;
    OMX_GetParameter(h, OMX_IndexParamPortDefinition, &def);
    return def;
}

static std::vector<OMX_BUFFERHEADERTYPE *> allocate(OMX_HANDLETYPE h, int port)
{
    OMX_PARAM_PORTDEFINITIONTYPE def = definition(h, port);
    std::vector<OMX_BUFFERHEADERTYPE *> all;
    for (unsigned i = 0; i < def.nBufferCountActual; i++) {
        OMX_BUFFERHEADERTYPE *b = NULL;
        OMX_ERRORTYPE err = OMX_AllocateBuffer(h, &b, port, NULL, def.nBufferSize);
        if (err != OMX_ErrorNone) {
            fprintf(stderr, "port %d buffer %u of %u: 0x%x\n", port, i,
                    (unsigned)def.nBufferSize, err);
            break;
        }
        all.push_back(b);
    }
    return all;
}

/* --- the stream --- */

struct Unit { size_t start, size; };

/* one entry for each picture, with the parameter sets that come before it */
static std::vector<Unit> split(const std::vector<uint8_t> &d)
{
    std::vector<Unit> units;
    size_t begin = 0, nal = 0;
    bool picture = false;
    for (size_t i = 0; i + 4 < d.size(); i++) {
        if (d[i] || d[i + 1] || d[i + 2] != 1)
            continue;
        int type = d[i + 3] & 31;
        nal = i && !d[i - 1] ? i - 1 : i;
        bool slice = type == 1 || type == 5;
        /* first_mb_in_slice is 0 */
        bool first = slice && (d[i + 4] & 0x80);
        if (picture && (first || (type >= 6 && type <= 9))) {
            units.push_back(Unit { begin, nal - begin });
            begin = nal;
            picture = false;
        }
        picture |= slice;
        i += 3;
    }
    units.push_back(Unit { begin, d.size() - begin });
    return units;
}

static int gFrames;

static void save(FILE *f, OMX_HANDLETYPE h, const OMX_BUFFERHEADERTYPE *b)
{
    if (!b->nFilledLen)
        return;
    gFrames++;
    if (!f)
        return;
    static int shown;
    OMX_PARAM_PORTDEFINITIONTYPE def = definition(h, 1);
    OMX_CONFIG_RECTTYPE crop;
    init(&crop);
    crop.nPortIndex = 1;
    if (OMX_GetConfig(h, OMX_IndexConfigCommonOutputCrop, &crop) != OMX_ErrorNone || !crop.nWidth) {
        crop.nLeft = crop.nTop = 0;
        crop.nWidth = def.format.video.nFrameWidth;
        crop.nHeight = def.format.video.nFrameHeight;
    }
    const unsigned stride = def.format.video.nStride, rows = def.format.video.nSliceHeight;
    if (!shown++)
        fprintf(stderr, "%ux%u of stride %u, %u rows, format 0x%x, %u of %u bytes\n",
                (unsigned)crop.nWidth, (unsigned)crop.nHeight, stride, rows,
                def.format.video.eColorFormat, (unsigned)b->nFilledLen, (unsigned)b->nAllocLen);
    const uint8_t *p = b->pBuffer + b->nOffset;
    for (unsigned y = 0; y < crop.nHeight; y++)
        fwrite(p + (crop.nTop + y) * stride + crop.nLeft, 1, crop.nWidth, f);
    p += stride * rows;
    for (int plane = 0; plane < 2; plane++, p += stride / 2 * (rows / 2))
        for (unsigned y = 0; y < crop.nHeight / 2; y++)
            fwrite(p + (crop.nTop / 2 + y) * (stride / 2) + crop.nLeft / 2, 1, crop.nWidth / 2, f);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "omxdec <component> <file.264> <frames.yuv|-> [trace file]\n");
        return 2;
    }
    std::vector<uint8_t> d;
    FILE *in = fopen(argv[2], "rb");
    if (!in) {
        perror(argv[2]);
        return 1;
    }
    uint8_t part[65536];
    for (size_t n; (n = fread(part, 1, sizeof(part), in)) > 0; )
        d.insert(d.end(), part, part + n);
    fclose(in);
    const std::vector<Unit> units = split(d);
    FILE *out = strcmp(argv[3], "-") ? fopen(argv[3], "wb") : NULL;
    if (argc > 4)
        gTrace = fopen(argv[4], "wb");

    void *lib = dlopen("libBrcmOMX_Core.so", RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    OMX_ERRORTYPE (*start)() = (OMX_ERRORTYPE (*)())dlsym(lib, "OMX_Init");
    OMX_ERRORTYPE (*get)(OMX_HANDLETYPE *, OMX_STRING, OMX_PTR, OMX_CALLBACKTYPE *) =
        (OMX_ERRORTYPE (*)(OMX_HANDLETYPE *, OMX_STRING, OMX_PTR, OMX_CALLBACKTYPE *))
        dlsym(lib, "OMX_GetHandle");
    OMX_ERRORTYPE (*release)(OMX_HANDLETYPE) = (OMX_ERRORTYPE (*)(OMX_HANDLETYPE))
        dlsym(lib, "OMX_FreeHandle");
    start();
    OMX_CALLBACKTYPE callbacks = { onEvent, onEmpty, onFill };
    OMX_HANDLETYPE h = NULL;
    OMX_ERRORTYPE err = get(&h, argv[1], NULL, &callbacks);
    if (err != OMX_ErrorNone) {
        fprintf(stderr, "%s: 0x%x\n", argv[1], err);
        return 1;
    }

    OMX_PARAM_PORTDEFINITIONTYPE def = definition(h, 0);
    def.nBufferSize = 1280 * 720 * 3 / 2;
    def.format.video.nFrameWidth = 1280;
    def.format.video.nFrameHeight = 720;
    err = OMX_SetParameter(h, OMX_IndexParamPortDefinition, &def);
    if (err != OMX_ErrorNone)
        fprintf(stderr, "input port: 0x%x\n", err);
    OMX_VIDEO_PARAM_PORTFORMATTYPE format;
    init(&format);
    format.nPortIndex = 1;
    format.eColorFormat = OMX_COLOR_FormatYUV420Planar;
    err = OMX_SetParameter(h, OMX_IndexParamVideoPortFormat, &format);
    if (err != OMX_ErrorNone)
        fprintf(stderr, "output format: 0x%x\n", err);

    int commands = 0;
    OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateIdle, NULL);
    std::vector<OMX_BUFFERHEADERTYPE *> input = allocate(h, 0), output = allocate(h, 1);
    waitCommands(++commands);
    OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateExecuting, NULL);
    waitCommands(++commands);
    for (OMX_BUFFERHEADERTYPE *b : output)
        OMX_FillThisBuffer(h, b);
    gInput.assign(input.begin(), input.end());

    timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    size_t next = 0;
    bool sentEos = false, eos = false;
    int settings = 0;
    size_t held = 0;    /* output buffers that the component does not have */
    while (!eos && !gError) {
        pthread_mutex_lock(&gLock);
        OMX_BUFFERHEADERTYPE *i = NULL, *o = NULL;
        bool changed = gSettings != settings;
        if (!gOutput.empty()) {
            o = gOutput.front();
            gOutput.pop_front();
        } else if (!changed && !gInput.empty() && !sentEos) {
            i = gInput.front();
            gInput.pop_front();
        } else if (!changed && !sleepABit()) {
            fprintf(stderr, "nothing happens, %zu of %zu sent\n", next, units.size());
            pthread_mutex_unlock(&gLock);
            break;
        }
        pthread_mutex_unlock(&gLock);
        if (o) {
            save(out, h, o);
            eos = o->nFlags & OMX_BUFFERFLAG_EOS;
            o->nFilledLen = 0;
            o->nFlags = 0;
            if (!eos && !changed)
                OMX_FillThisBuffer(h, o);
            else
                held++;
        } else if (changed) {
            settings = gSettings;
            OMX_SendCommand(h, OMX_CommandPortDisable, 1, NULL);
            /* the component gives all buffers back first */
            pthread_mutex_lock(&gLock);
            while (gOutput.size() < output.size() - held && sleepABit())
                ;
            for (OMX_BUFFERHEADERTYPE *b : gOutput)
                if (b->nFilledLen)
                    fprintf(stderr, "%u bytes came in a buffer of the old size\n",
                            (unsigned)b->nFilledLen);
            gOutput.clear();
            pthread_mutex_unlock(&gLock);
            held = 0;
            for (OMX_BUFFERHEADERTYPE *b : output)
                OMX_FreeBuffer(h, 1, b);
            waitCommands(++commands);
            OMX_SendCommand(h, OMX_CommandPortEnable, 1, NULL);
            output = allocate(h, 1);
            waitCommands(++commands);
            for (OMX_BUFFERHEADERTYPE *b : output)
                OMX_FillThisBuffer(h, b);
        } else if (i) {
            i->nOffset = 0;
            i->nFlags = OMX_BUFFERFLAG_ENDOFFRAME;
            i->nFilledLen = 0;
            if (next < units.size()) {
                const Unit &u = units[next];
                if (u.size > i->nAllocLen) {
                    fprintf(stderr, "picture of %zu bytes is too large\n", u.size);
                    break;
                }
                memcpy(i->pBuffer, &d[u.start], u.size);
                i->nFilledLen = u.size;
                i->nTimeStamp = next * 33333;
                next++;
            } else {
                i->nFlags = OMX_BUFFERFLAG_EOS;
                sentEos = true;
            }
            OMX_EmptyThisBuffer(h, i);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double s = t1.tv_sec - t0.tv_sec + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    fprintf(stderr, "%zu pictures in, %d frames out, %.1f frames per second, error 0x%x\n",
            units.size(), gFrames, gFrames / s, gError);
    if (out)
        fclose(out);
    if (gTrace)
        fflush(gTrace);
    OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateIdle, NULL);
    waitCommands(++commands);
    OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateLoaded, NULL);
    for (OMX_BUFFERHEADERTYPE *b : input)
        OMX_FreeBuffer(h, 0, b);
    for (OMX_BUFFERHEADERTYPE *b : output)
        OMX_FreeBuffer(h, 1, b);
    waitCommands(++commands);
    release(h);
    return gError ? 1 : 0;
}

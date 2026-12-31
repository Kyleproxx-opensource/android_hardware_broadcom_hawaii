/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * omxenc <component> <width> <height> <frames.yuv> <file.264|-> [-t trace file] [-b bits/s]
 *        [-g I picture interval] [-f frames/s]
 *
 * Encodes planar YUV 4:2:0 frames with an OpenMAX component, without Android's media service.
 * With a trace file, it also writes there all jobs for the video hardware.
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
static int gCommands, gError;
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
        if (type == 0x67030002) {
            /* two words for the program, which it gets as its last argument */
            phys[1] = job[20];
            bytes[1] = 64;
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

static OMX_ERRORTYPE onEvent(OMX_HANDLETYPE, OMX_PTR, OMX_EVENTTYPE event, OMX_U32 a, OMX_U32,
                             OMX_PTR)
{
    pthread_mutex_lock(&gLock);
    if (event == OMX_EventCmdComplete)
        gCommands++;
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

static void check(const char *what, OMX_ERRORTYPE err)
{
    if (err != OMX_ErrorNone)
        fprintf(stderr, "%s: 0x%x\n", what, err);
}

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr, "omxenc <component> <width> <height> <frames.yuv> <file.264|-> "
                "[-t trace] [-b bits/s] [-g interval] [-f frames/s]\n");
        return 2;
    }
    const unsigned width = atoi(argv[2]), height = atoi(argv[3]);
    unsigned bitrate = 2000000, interval = 30, rate = 30;
    for (int i = 6; i + 1 < argc; i += 2) {
        switch (argv[i][1]) {
        case 't': gTrace = fopen(argv[i + 1], "wb"); break;
        case 'b': bitrate = atoi(argv[i + 1]); break;
        case 'g': interval = atoi(argv[i + 1]); break;
        case 'f': rate = atoi(argv[i + 1]); break;
        }
    }
    FILE *in = fopen(argv[4], "rb");
    if (!in) {
        perror(argv[4]);
        return 1;
    }
    FILE *out = strcmp(argv[5], "-") ? fopen(argv[5], "wb") : NULL;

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

    OMX_VIDEO_PARAM_PORTFORMATTYPE format;
    for (int port = 0; port < 2; port++) {
        for (unsigned i = 0; ; i++) {
            init(&format);
            format.nPortIndex = port;
            format.nIndex = i;
            if (OMX_GetParameter(h, OMX_IndexParamVideoPortFormat, &format) != OMX_ErrorNone)
                break;
            fprintf(stderr, "port %d: coding %d, format 0x%x\n", port, format.eCompressionFormat,
                    format.eColorFormat);
            if (i > 20)
                break;
        }
    }
    OMX_PARAM_PORTDEFINITIONTYPE def = definition(h, 0);
    def.nBufferSize = width * height * 3 / 2;
    def.format.video.nFrameWidth = def.format.video.nStride = width;
    def.format.video.nFrameHeight = def.format.video.nSliceHeight = height;
    def.format.video.xFramerate = rate << 16;
    def.format.video.eCompressionFormat = OMX_VIDEO_CodingUnused;
    def.format.video.eColorFormat = OMX_COLOR_FormatYUV420Planar;
    check("input port", OMX_SetParameter(h, OMX_IndexParamPortDefinition, &def));
    def = definition(h, 1);
    def.format.video.nFrameWidth = width;
    def.format.video.nFrameHeight = height;
    def.format.video.nBitrate = bitrate;
    def.format.video.xFramerate = rate << 16;
    def.format.video.eCompressionFormat = OMX_VIDEO_CodingAVC;
    def.format.video.eColorFormat = OMX_COLOR_FormatUnused;
    check("output port", OMX_SetParameter(h, OMX_IndexParamPortDefinition, &def));
    OMX_VIDEO_PARAM_AVCTYPE avc;
    init(&avc);
    avc.nPortIndex = 1;
    check("get AVC", OMX_GetParameter(h, OMX_IndexParamVideoAvc, &avc));
    fprintf(stderr, "default: profile 0x%x level 0x%x, P %u, B %u, refs %u, CABAC %d, 8x8 %d, "
            "loop filter %d\n", avc.eProfile, avc.eLevel, (unsigned)avc.nPFrames,
            (unsigned)avc.nBFrames, (unsigned)avc.nRefFrames, avc.bEntropyCodingCABAC,
            avc.bDirect8x8Inference, avc.eLoopFilterMode);
    avc.nPFrames = interval - 1;
    avc.nBFrames = 0;
    check("set AVC", OMX_SetParameter(h, OMX_IndexParamVideoAvc, &avc));
    OMX_VIDEO_PARAM_BITRATETYPE bits;
    init(&bits);
    bits.nPortIndex = 1;
    check("get bit rate", OMX_GetParameter(h, OMX_IndexParamVideoBitrate, &bits));
    fprintf(stderr, "default: control %d, %u bits/s\n", bits.eControlRate,
            (unsigned)bits.nTargetBitrate);
    bits.eControlRate = OMX_Video_ControlRateVariable;
    bits.nTargetBitrate = bitrate;
    check("set bit rate", OMX_SetParameter(h, OMX_IndexParamVideoBitrate, &bits));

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
    const size_t size = width * height * 3 / 2;
    int sent = 0, received = 0;
    size_t bytes = 0;
    bool sentEos = false, eos = false;
    while (!eos && !gError) {
        pthread_mutex_lock(&gLock);
        OMX_BUFFERHEADERTYPE *i = NULL, *o = NULL;
        if (!gOutput.empty()) {
            o = gOutput.front();
            gOutput.pop_front();
        } else if (!gInput.empty() && !sentEos) {
            i = gInput.front();
            gInput.pop_front();
        } else if (!sleepABit()) {
            fprintf(stderr, "nothing happens, %d sent, %d received\n", sent, received);
            pthread_mutex_unlock(&gLock);
            break;
        }
        pthread_mutex_unlock(&gLock);
        if (o) {
            eos = o->nFlags & OMX_BUFFERFLAG_EOS;
            if (o->nFilledLen) {
                if (out)
                    fwrite(o->pBuffer + o->nOffset, 1, o->nFilledLen, out);
                bytes += o->nFilledLen;
                received += !(o->nFlags & OMX_BUFFERFLAG_CODECCONFIG);
            }
            o->nFilledLen = 0;
            o->nFlags = 0;
            if (!eos)
                OMX_FillThisBuffer(h, o);
        } else if (i) {
            i->nOffset = 0;
            i->nFlags = OMX_BUFFERFLAG_ENDOFFRAME;
            i->nFilledLen = 0;
            i->nTimeStamp = sent * 1000000LL / rate;
            if (i->nAllocLen >= size && fread(i->pBuffer, 1, size, in) == size) {
                i->nFilledLen = size;
                sent++;
            } else {
                i->nFlags = OMX_BUFFERFLAG_EOS;
                sentEos = true;
            }
            OMX_EmptyThisBuffer(h, i);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double s = t1.tv_sec - t0.tv_sec + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    fprintf(stderr, "%d frames in, %d out, %zu bytes, %.1f frames per second, error 0x%x\n", sent,
            received, bytes, received / s, gError);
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

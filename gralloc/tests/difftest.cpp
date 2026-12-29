/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Drives a gralloc module and prints everything observable about it. The output
 * for the vendor binary and for the open implementation must be identical.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "../gralloc_priv.h"

static void (*reset)(); static void (*fail)(int, int); static void (*name)(const void *, const char *);
static const char *(*nm)(const void *); static HwImgBuf *(*img)();

static void dump(const char *what, buffer_handle_t b) {
    const int *d = (const int *)b;
    printf("%s ver=%d fds=%d ints=%d\n ", what, b->version, b->numFds, b->numInts);
    for (int o = 0xc; o <= 0x78; o += 4) {
        /* never initialised by the vendor code */
        if (o == 0x1c || o == 0x20 || o == 0x28 || o == 0x2c) continue;
        if (o == 0x14 || o == 0x18) printf(" %x:%s", o, nm((void *)d[o / 4]));
        else printf(" %x:%x", o, d[o / 4]);
    }
    printf("\n");
}
static u_int32_t sum(const uint8_t *p, size_t n) {
    u_int32_t h = 2166136261u;
    const u_int32_t *w = (const u_int32_t *)p;
    for (size_t i = 0; i < n / 4; i++) h = (h ^ w[i]) * 16777619u;
    return h;
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    void *u = dlopen("libuip.so", RTLD_NOW), *g = dlopen(argv[1], RTLD_NOW);
    if (!u || !g) { printf("dlopen: %s\n", dlerror()); return 1; }
    *(void **)&reset = dlsym(u, "mock_reset"); *(void **)&fail = dlsym(u, "mock_fail");
    *(void **)&name = dlsym(u, "mock_name"); *(void **)&nm = dlsym(u, "mock_nm");
    *(void **)&img = dlsym(u, "mock_img");
    if (!reset || !img) { printf("not the mock libuip\n"); return 1; }
    private_module_t *m = (private_module_t *)dlsym(g, "HMI");
    hw_module_t *c = &m->base.common;
    printf("module %x %d %d %s | %s\n", c->tag, c->version_major, c->version_minor, c->id, c->name);
    hw_device_t *hd = 0;
    printf("open fb0 %d\n", c->methods->open(c, "fb0", &hd));
    printf("open gpu0 %d\n", c->methods->open(c, "gpu0", &hd));
    alloc_device_t *dev = (alloc_device_t *)hd;
    printf("dev %x %d %d\n", hd->tag, hd->version, hd->module == c);

    static const int formats[] = { -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 0x10, 0x11, 0x14, 0x15, 0x22, 0x32315659 };
    static const unsigned priv[] = { 0, 1, 2, 4, 8, 3, 5, 6, 9, 0xa, 0xc, 0xe };
    static const unsigned low[] = { 0, 0x100, 0x4133, 0x10000, 0x10100 };
    static const int dims[][2] = { {1,1}, {2,2}, {7,5}, {16,16}, {33,31}, {64,64}, {65,63}, {176,144},
        {321,241}, {480,800}, {800,480}, {640,481}, {0,0}, {0,16} };
    int cases = 0;
    for (size_t f = 0; f < sizeof(formats) / 4; f++) for (size_t p = 0; p < sizeof(priv) / 4; p++)
    for (size_t l = 0; l < sizeof(low) / 4; l++) for (size_t s = 0; s < sizeof(dims) / 8; s++) {
        unsigned usage = priv[p] << 28 | low[l];
        /* the vendor code crashes when both are set (negative memset) */
        if ((priv[p] & 5) == 5 && !(low[l] & 0x10000)) continue;
        reset();
        buffer_handle_t h = 0; int stride = -7, w = dims[s][0], ht = dims[s][1];
        printf("## fmt=%x usage=%x %dx%d\n", formats[f], usage, w, ht);
        int r = dev->alloc(dev, w, ht, formats[f], usage, &h, &stride);
        printf("alloc=%d stride=%d handle=%d\n", r, stride, h != 0);
        cases++;
        if (r) continue;
        private_handle_t *ph = (private_handle_t *)h;
        dump("alloc", h);
        printf("mem %x\n", sum(ph->rgb_virt, ph->total_size));
        void *va = 0;
        printf("lock=%d", m->base.lock(&m->base, h, 0, 0, 0, w, ht, &va)); printf(" %p\n", va);
        printf("unlock=%d\n", m->base.unlock(&m->base, h));

        int fm; uint32_t a = 0, b = 0, d = 0, e = 0; uint8_t *v = 0;
        r = m->getRgbInfo(h ? ph : 0, &fm, &a, &b, &d, &e); printf("rgbInfo %d %x %u %u %u %u\n", r, fm, a, b, d, e);
        m->getImgInfo(ph, &fm, &a, &b, &d, &e); printf("imgInfo %x %u %u %u %u\n", fm, a, b, d, e);
        r = m->getImgBuffer(ph, &a, &v, &b); printf("imgBuffer %x %x %p %x\n", r, a, v, b);
        static int wbuf; mm_context *waiter = (mm_context *)&wbuf; name(waiter, "waiter");
        for (int k = 0; k < 2; k++) {
            m->getRgbBuffer(ph, k ? waiter : 0, &a, &v, &b); printf("rgbBuffer %x %p %x\n", a, v, b);
        }
        m->bufferWritten(ph, waiter); m->bufferWritten(ph, 0);
        HwImgBuf *x = img(); uint32_t single = 5;
        m->setupImgBuf(ph, waiter, &x, &single); printf("single %x\n", single);
        m->setupImgBuf(ph, 0, &x, &single);
        /* the vendor code fails for BGRA (5), ours goes through the GPU first */
        if (ph->format != 5) { m->renderRgb(ph, waiter, &x); m->renderRgb(ph, 0, &x); }
        dump("used", h);

        /* same buffer, as seen from another process */
        native_handle_t *h2 = native_handle_create(h->numFds, h->numInts);
        for (int i = 0; i < h->numFds; i++) h2->data[i] = dup(h->data[i]);
        memcpy(h2->data + h->numFds, h->data + h->numFds, h->numInts * 4);
        printf("register=%d\n", m->base.registerBuffer(&m->base, h2)); dump("registered", h2);
        printf("unregister=%d\n", m->base.unregisterBuffer(&m->base, h2));
        fail(0, 1); printf("register fail=%d\n", m->base.registerBuffer(&m->base, h2)); fail(0, 0);
        native_handle_close(h2); native_handle_delete(h2);
        printf("free=%d\n", dev->free(dev, h));
    }
    reset(); fail(1, 0);
    buffer_handle_t h = 0; int st = 0;
    printf("alloc fail=%d\n", dev->alloc(dev, 64, 64, 1, 0, &h, &st));
    printf("null %d %d %d %d %d %d\n", dev->free(dev, 0), dev->alloc(dev, 1, 1, 1, 0, 0, &st),
            m->base.lock(&m->base, 0, 0, 0, 0, 0, 0, 0), m->base.unlock(&m->base, 0),
            m->base.registerBuffer(&m->base, 0), m->base.unregisterBuffer(&m->base, 0));
    uint32_t xr = 9, yr = 9; m->getDisplaySize(&xr, &yr); printf("display %u %u\n", xr, yr);
    printf("cases %d\n", cases);
    return 0;
}

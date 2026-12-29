/*
 * Runs conversions on the ISP through the vendor's libuip.so and through ours, on the same
 * picture, and compares every byte of the results and of the memory behind them.
 * uip_isp_difftest /system/lib/libuip.so [count] [seed]
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../gralloc/WrapMemHandle.h"

struct Lib { HwImgBuf *(*buf)(unsigned, unsigned, unsigned, unsigned, unsigned); HwImgOp *(*op)(); HwComposer *isp; };
struct Fmt { unsigned f, l; };
static const Fmt IN[] = {{0x10,1},{0x10,3},{0x10,4},{0x10,5},{0x10,6},{0x11,5},{0x12,1},{0x18,1},{0x19,1},{0x1a,1},{0x1b,1},{1,1}};
static const Fmt OUT[] = {{0x10,1},{0x10,3},{0x10,4},{0x10,5},{0x10,6},{0x12,1},{0x18,1},{0x19,1},{0x1a,1},{0x1b,1},{1,1},{5,1}};
static const uint32_t SIZE = 16 << 20;
static unsigned rnd(unsigned lo, unsigned hi) { return lo + lrand48() % (hi - lo + 1); }
static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static int run(Lib &lib, ion_buffer *s, ion_buffer *d, const Fmt &fi, const Fmt &fo, const unsigned *p, double *ms)
{
    HwImgBuf *a = lib.buf(0, 0, 0, 0, 0), *b = lib.buf(0, 0, 0, 0, 0);
    HwImgOp *op = lib.op();
    HwMemHandle *ma = new WrapMemHandle(s->phys, s->virt, s->size), *mb = new WrapMemHandle(d->phys, d->virt, d->size);
    a->setMemHandle(ma); b->setMemHandle(mb);
    a->setFormat(fi.f, fi.l, 3); a->setGeometry(p[0], p[1]); a->setCropRect(p[2], p[3], p[4], p[5]);
    b->setFormat(fo.f, fo.l, 3); b->setGeometry(p[6], p[7]);
    op->setRect(0, 0, p[8], p[9]); op->setTransform(0);
    double t = now();
    int ret = lib.isp->imgProcess(a, b, op, 1);
    *ms += now() - t;
    delete a; delete b; delete op;
    lib.isp->barrier();
    if (ma->refCount() != 1 || mb->refCount() != 1) { usleep(20000); }
    if (ma->refCount() != 1 || mb->refCount() != 1) { printf("memory still held: %d %d\n", ma->refCount(), mb->refCount()); ret |= 0x100; }
    ma->release(); mb->release();
    return ret;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    void *h = argc > 1 ? dlopen(argv[1], RTLD_NOW | RTLD_LOCAL) : NULL;
    if (!h) { printf("%s\n", dlerror()); return 2; }
    int count = argc > 2 ? atoi(argv[2]) : 300;
    srand48(argc > 3 ? atoi(argv[3]) : 1);
    ((int (*)())dlsym(h, "mem_init"))();
    Lib v, o = { HwImgBuf::create, HwImgOp::create, getISPComposer() };
    v.buf = (HwImgBuf *(*)(unsigned, unsigned, unsigned, unsigned, unsigned))dlsym(h, "_ZN8HwImgBuf6createEjjjjj");
    v.op = (HwImgOp *(*)())dlsym(h, "_ZN7HwImgOp6createEv");
    v.isp = ((HwComposer *(*)())dlsym(h, "_Z14getISPComposerv"))();
    const uint32_t flags = ION_FLAG_HEAP_SELECT | ION_FLAG_256M | ION_FLAG_WRITECOMBINE | ION_FLAG_USER_MAP;
    ion_buffer *src = ion_alloc_buffer(SIZE, 0, 0, flags);
    ion_buffer *d1 = ion_alloc_buffer(SIZE, 0, 0, flags), *d2 = ion_alloc_buffer(SIZE, 0, 0, flags);
    if (!v.isp || !o.isp || !src || !d1 || !d2) { printf("setup failed\n"); return 2; }
    ion_buffer *all[] = { src, d1, d2 };
    for (ion_buffer *b : all) { ion_clean_cache(b->handle, 0, SIZE); ion_invalidate_cache(b->handle, 0, SIZE); }
    uint8_t *c1 = (uint8_t *)malloc(SIZE), *c2 = (uint8_t *)malloc(SIZE), *pat = (uint8_t *)malloc(SIZE);
    /* smooth areas and noise */
    for (uint32_t i = 0; i < SIZE; i++) pat[i] = (i >> 15) & 1 ? lrand48() >> 7 : (i * 7 >> 5) + (i >> 9);
    memcpy(src->virt, pat, SIZE);
    int same = 0, differ = 0, refused = 0, unchanged = 0; double tv = 0, to = 0;
    for (int n = 0; n < count; n++) {
        const Fmt &fi = IN[rnd(0, 11)], &fo = OUT[rnd(0, 11)];
        unsigned p[10];
        p[0] = rnd(1, 60) * 32; p[1] = rnd(16, 1300) & ~1;
        p[2] = p[3] = 0; p[4] = p[0]; p[5] = p[1];
        if (n % 2) { p[2] = rnd(0, p[0] / 2) & ~1; p[3] = rnd(0, p[1] / 2) & ~1; p[4] = rnd(p[2] + 16, p[0]) & ~1; p[5] = rnd(p[3] + 8, p[1]) & ~1; }
        unsigned w = p[4] - p[2], ht = p[5] - p[3];
        p[8] = n % 3 ? (rnd(w / 6 + 2, w) & ~1) : w; p[9] = n % 3 ? (rnd(ht / 6 + 2, ht) & ~1) : ht;
        p[6] = (p[8] + 31) & ~31; p[7] = p[9] + 16;
        memset(d1->virt, 0x5a, SIZE); memset(d2->virt, 0x5a, SIZE);
        int r1, r2;
        if (n % 4 < 2) { r1 = run(v, src, d1, fi, fo, p, &tv); r2 = run(o, src, d2, fi, fo, p, &to); }
        else { r2 = run(o, src, d2, fi, fo, p, &to); r1 = run(v, src, d1, fi, fo, p, &tv); }
        memcpy(c1, d1->virt, SIZE); memcpy(c2, d2->virt, SIZE);
        if (r1 || r2) { if (r1 == r2) refused++; else { differ++; printf("#%d returned %d %d\n", n, r1, r2); } continue; }
        if (c1[0] == 0x5a && !memcmp(c1, c1 + 1, 4096)) unchanged++;
        if (memcmp(c1, c2, SIZE)) {
            uint32_t i = 0, k = 0, last = 0; while (c1[i] == c2[i]) i++;
            for (uint32_t j = i; j < SIZE; j++) if (c1[j] != c2[j]) { k++; last = j; }
            differ++;
            printf("#%d DIFF %x/%u %ux%u crop %u,%u-%u,%u -> %x/%u %ux%u %ux%u: %u bytes, %x..%x, first %02x %02x\n", n, fi.f, fi.l,
                   p[0], p[1], p[2], p[3], p[4], p[5], fo.f, fo.l, p[6], p[7], p[8], p[9], k, i, last, c1[i], c2[i]);
        } else same++;
    }
    printf("%d the same, %d different, %d refused by both, %d not written; time %.0f ms vendor, %.0f ms ours\n",
           same, differ, refused, unchanged, tv, to);
    return differ != 0;
}

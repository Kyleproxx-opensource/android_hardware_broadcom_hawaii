/*
 * Runs the same work on the 3D block through the vendor's libuip.so and through ours, and compares
 * the results. The arithmetic of the shaders differs, so a small difference is accepted.
 * uip_v3d_difftest /system/lib/libuip.so [count] [seed] [kind]
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../gralloc/WrapMemHandle.h"

struct Lib { HwImgBuf *(*buf)(unsigned, unsigned, unsigned, unsigned, unsigned); HwImgOp *(*op)(); HwComposer *v3d; };
static const uint32_t SIZE = 12 << 20;
static const int LAYERS = 4;
static unsigned rnd(unsigned lo, unsigned hi) { return lo + lrand48() % (hi - lo + 1); }
static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

struct Pic { unsigned f, l, w, h, c[4]; };
struct Op { int r[4]; unsigned t; };
enum { LAYOUT, SWAP, TORGB, STRIPES, TILED_YUV, SCALE_RGB, SCALE_422, COMPOSE, KINDS };
static const char *NAME[] = { "layout", "swap", "yuv to rgb", "stripes", "tiled yuv", "scale rgb", "scale 422", "compose" };
struct Case { int kind, n; Pic s[LAYERS], d; Op op[LAYERS]; };

static HwImgBuf *image(Lib &l, HwMemHandle *m, const Pic &p)
{
    HwImgBuf *b = l.buf(0, 0, 0, 0, 0);
    b->setMemHandle(m); b->setFormat(p.f, p.l, 3); b->setGeometry(p.w, p.h);
    b->setCropRect(p.c[0], p.c[1], p.c[2], p.c[3]);
    return b;
}

static int run(Lib &lib, ion_buffer *s, ion_buffer *d, const Case &c, double *ms)
{
    HwMemHandle *ma = new WrapMemHandle(s->phys, s->virt, s->size), *mb = new WrapMemHandle(d->phys, d->virt, d->size);
    HwImgBuf *b = image(lib, mb, c.d);
    int ret = 0;
    double t = now();
    if (c.kind == COMPOSE) ret = lib.v3d->begin(b, 1);
    for (int i = 0; i < c.n && !ret; i++) {
        HwImgBuf *a = image(lib, ma, c.s[i]);
        HwImgOp *op = lib.op();
        op->setRect(c.op[i].r[0], c.op[i].r[1], c.op[i].r[2], c.op[i].r[3]); op->setTransform(c.op[i].t);
        ret = c.kind == COMPOSE ? lib.v3d->draw(a, op) : lib.v3d->imgProcess(a, b, op, 1);
        delete a; delete op;
    }
    if (c.kind == COMPOSE) ret |= lib.v3d->end(1);
    lib.v3d->barrier();
    *ms += now() - t;
    delete b;
    for (int i = 0; i < 50 && (ma->refCount() != 1 || mb->refCount() != 1); i++) usleep(2000);
    if (ma->refCount() != 1 || mb->refCount() != 1) { printf("memory still held: %d %d\n", ma->refCount(), mb->refCount()); ret |= 0x100; return ret; }
    ma->release(); mb->release();
    return ret;
}

static void set(Pic *p, unsigned f, unsigned l, unsigned w, unsigned h) { Pic q = { f, l, w, h, { 0, 0, w, h } }; *p = q; }
static void full(Op *o, unsigned w, unsigned h) { Op q = { { 0, 0, (int)w, (int)h }, 0 }; *o = q; }
static void crop(Pic *p, unsigned even)
{
    if (rnd(0, 2)) {
        p->c[0] = rnd(0, p->w / 2) & ~even; p->c[1] = rnd(0, p->h / 2) & ~even;
        p->c[2] = p->c[0] + (rnd(8, p->w - p->c[0]) & ~even); p->c[3] = p->c[1] + (rnd(8, p->h - p->c[1]) & ~even);
    }
}

static void make(Case *c, int kind)
{
    const unsigned w = rnd(2, 20) * 64, h = rnd(2, 12) * 64;
    memset(c, 0, sizeof(*c));
    c->kind = kind; c->n = 1;
    full(&c->op[0], w, h);
    switch (kind) {
    case LAYOUT: set(&c->s[0], rnd(1, 8), 1, w, h); set(&c->d, c->s[0].f, 2, w, h); break;
    case SWAP: set(&c->s[0], rnd(1, 6), rnd(1, 2), w, h); set(&c->d, ((c->s[0].f - 1) ^ 1) + 1, rnd(1, 2), w, h); break;
    case TORGB: { static const unsigned f[] = { 0x10, 0x11, 0x12, 0x13, 0x18, 0x19, 0x1a, 0x1b };
        set(&c->s[0], f[rnd(0, 7)], 1, w, h); set(&c->d, 1, rnd(1, 2), w, h); break; }
    case STRIPES: set(&c->s[0], rnd(0x10, 0x11), rnd(3, 6), w, h); set(&c->d, rnd(0, 1) ? 1 : c->s[0].f, 2, w, h); break;
    case TILED_YUV: set(&c->s[0], rnd(0x10, 0x11), 2, w, h); crop(&c->s[0], 1); set(&c->d, 1, 2, rnd(2, 16) * 32, rnd(2, 16) * 32); full(&c->op[0], c->d.w, c->d.h); break;
    case SCALE_RGB: set(&c->s[0], 1, 1, w, h); crop(&c->s[0], 0); set(&c->d, 1, 1, rnd(2, 20) * 32, rnd(16, 700)); full(&c->op[0], c->d.w, c->d.h); c->op[0].t = rnd(0, 7); break;
    case SCALE_422: { unsigned f = rnd(0x18, 0x1b); set(&c->s[0], f, 1, w, h); crop(&c->s[0], 1); set(&c->d, f, 1, rnd(2, 20) * 64, rnd(8, 90) * 8); full(&c->op[0], c->d.w, c->d.h); c->op[0].t = rnd(0, 7); break; }
    case COMPOSE:
        set(&c->d, rnd(1, 2), 1, 480, 800); c->n = rnd(1, LAYERS);
        for (int i = 0; i < c->n; i++) {
            static const unsigned f[][2] = { { 1, 1 }, { 1, 2 }, { 2, 1 }, { 2, 2 }, { 3, 2 }, { 4, 2 }, { 5, 2 }, { 6, 2 }, { 7, 2 }, { 8, 2 }, { 0x10, 1 }, { 0x11, 1 }, { 0x12, 1 }, { 0x13, 1 }, { 0x10, 2 }, { 0x11, 2 }, { 0x1a, 1 }, { 0x1b, 1 } };
            const unsigned *g = f[rnd(0, 17)];
            Pic *s = &c->s[i]; Op *o = &c->op[i];
            set(s, g[0], g[1], rnd(2, 20) * 64, rnd(2, 12) * 64); crop(s, 1);
            o->t = rnd(0, 7); o->r[0] = (int)rnd(0, 500) - 60; o->r[1] = (int)rnd(0, 800) - 80;
            bool one = rnd(0, 1), turn = o->t & 4; int cw = s->c[2] - s->c[0], ch = s->c[3] - s->c[1];
            o->r[2] = o->r[0] + (one ? (turn ? ch : cw) : (int)rnd(1, 600)); o->r[3] = o->r[1] + (one ? (turn ? cw : ch) : (int)rnd(1, 900));
        }
        break;
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    void *h = argc > 1 ? dlopen(argv[1], RTLD_NOW | RTLD_LOCAL) : NULL;
    if (!h) { printf("%s\n", dlerror()); return 2; }
    const int count = argc > 2 ? atoi(argv[2]) : 160, only = argc > 4 ? atoi(argv[4]) : -1;
    srand48(argc > 3 ? atoi(argv[3]) : 1);
    ((int (*)())dlsym(h, "mem_init"))();
    const bool twice = getenv("TWICE") != NULL;      /* compares ours with ours, or the vendor's */
    Lib v, o = { HwImgBuf::create, HwImgOp::create, getV3DComposer() };
    v.buf = (HwImgBuf *(*)(unsigned, unsigned, unsigned, unsigned, unsigned))dlsym(h, "_ZN8HwImgBuf6createEjjjjj");
    v.op = (HwImgOp *(*)())dlsym(h, "_ZN7HwImgOp6createEv");
    v.v3d = ((HwComposer *(*)())dlsym(h, "_Z14getV3DComposerv"))();
    const uint32_t flags = ION_FLAG_HEAP_SELECT | ION_FLAG_256M | ION_FLAG_WRITECOMBINE | ION_FLAG_USER_MAP;
    ion_buffer *src = ion_alloc_buffer(SIZE, 0, 0, flags), *d1 = ion_alloc_buffer(SIZE, 0, 0, flags), *d2 = ion_alloc_buffer(SIZE, 0, 0, flags);
    if (twice) { if (atoi(getenv("TWICE"))) v = o; else o = v; }
    if (!v.v3d || !o.v3d || !src || !d1 || !d2) { printf("setup failed\n"); return 2; }
    ion_buffer *all[] = { src, d1, d2 };
    for (ion_buffer *b : all) { ion_clean_cache(b->handle, 0, SIZE); ion_invalidate_cache(b->handle, 0, SIZE); }
    uint8_t *c1 = (uint8_t *)malloc(SIZE), *c2 = (uint8_t *)malloc(SIZE), *pat = (uint8_t *)malloc(SIZE);
    /* smooth areas and noise */
    for (uint32_t i = 0; i < SIZE; i++) pat[i] = (i >> 15) & 1 ? lrand48() >> 7 : (i * 7 >> 5) + (i >> 9);
    memcpy(src->virt, pat, SIZE);
    int same[KINDS] = {}, close[KINDS] = {}, differ[KINDS] = {}, refused[KINDS] = {}, again[KINDS] = {}, largest[KINDS] = {}; double tv[KINDS] = {}, to[KINDS] = {};
    for (int n = 0; n < count; n++) {
        Case c;
        const int k = only >= 0 ? only : n % KINDS;
        make(&c, k);
        /* a few texels come out wrong now and then, with the vendor's library as well (TWICE=0):
         * only what is always different counts */
        int tries = 0;
again:
        memset(d1->virt, 0x5a, SIZE); memset(d2->virt, 0x5a, SIZE);
        int r1, r2;
        if (lrand48() & 1) { r1 = run(v, src, d1, c, &tv[k]); r2 = run(o, src, d2, c, &to[k]); }
        else { r2 = run(o, src, d2, c, &to[k]); r1 = run(v, src, d1, c, &tv[k]); }
        memcpy(c1, d1->virt, SIZE); memcpy(c2, d2->virt, SIZE);
        if (r1 || r2) { if (r1 && r2) { refused[k]++; continue; } printf("#%d returned %d %d\n", n, r1, r2); }
        uint32_t first = SIZE, last = 0, wrong = 0; int max = 0;
        for (uint32_t i = 0; i < SIZE; i++) {
            int e = abs(c1[i] - c2[i]);
            if (e > max) max = e;
            if (e > 2) { if (first == SIZE) first = i; last = i; wrong++; }
        }
        if (max > 2 && !r1 && !r2 && ++tries < 5) { again[k]++; goto again; }
        if (max > largest[k]) largest[k] = max;
        if (!max && !r1 && !r2) same[k]++;
        else if (max <= 2 && !r1 && !r2) close[k]++;
        else {
            differ[k]++;
            if (differ[k] <= 6) {
                printf("#%d %s to %x/%u %ux%u: %u bytes, %x..%x", n, NAME[k], c.d.f, c.d.l, c.d.w, c.d.h, wrong, first, last);
                if (wrong) printf(", %02x%02x%02x%02x %02x%02x%02x%02x", c1[first & ~3], c1[(first & ~3) + 1], c1[(first & ~3) + 2], c1[first | 3], c2[first & ~3], c2[(first & ~3) + 1], c2[(first & ~3) + 2], c2[first | 3]);
                printf("\n");
                if (getenv("WHERE")) {
                    int shown = 0;
                    for (uint32_t i = 0; i < SIZE && shown < 40; i += 4)
                        for (int b = 0; b < 4; b++) if (abs(c1[i + b] - c2[i + b]) > 2) { printf(" %u,%u:%08x/%08x", i / 4 % c.d.w, i / 4 / c.d.w, *(uint32_t *)(c1 + i), *(uint32_t *)(c2 + i)); shown++; break; }
                    printf("\n");
                }
                for (int i = 0; i < c.n; i++) printf("    %x/%u %ux%u %u,%u-%u,%u at %d,%d-%d,%d turn %u\n", c.s[i].f, c.s[i].l, c.s[i].w, c.s[i].h, c.s[i].c[0], c.s[i].c[1], c.s[i].c[2], c.s[i].c[3], c.op[i].r[0], c.op[i].r[1], c.op[i].r[2], c.op[i].r[3], c.op[i].t);
            }
        }
    }
    int bad = 0;
    for (int k = 0; k < KINDS; k++) {
        printf("%-10s %d the same, %d within 2, %d different, %d refused by both, %d repeated; largest %d; %.0f ms vendor, %.0f ms ours\n", NAME[k], same[k], close[k], differ[k], refused[k], again[k], largest[k], tv[k], to[k]);
        bad += differ[k];
    }
    return bad != 0;
}

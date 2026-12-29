/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Stand-in for libuip.so that logs every call with stable names for pointers.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "../uip.h"

typedef uint32_t u32;
#define EX extern "C" __attribute__((visibility("default")))

static struct { u32 p; char n[24]; } names[256];
static int nnames, seq, base_names, base_seq;
static const char *nm(const void *p) {
    if (!p) return "null";
    for (int i = nnames - 1; i >= 0; i--) if (names[i].p == (u32)p) return names[i].n;
    return "?ptr";
}
EX void mock_name(const void *p, const char *n) {
    int i = nnames < 256 ? nnames++ : 255;
    names[i].p = (u32)p; snprintf(names[i].n, sizeof(names[i].n), "%s", n);
}
static void mkname(const void *p, const char *pre) {
    char b[24]; snprintf(b, sizeof(b), "%s%d", pre, seq++); mock_name(p, b);
}
EX const char *mock_nm(const void *p) { return nm(p); }

static u32 next_off, updates;
static void nameFixed();
static int fail_alloc, fail_import;
EX void mock_mark() { base_names = nnames; base_seq = seq; }
EX void mock_reset() { nnames = base_names; seq = base_seq; next_off = 0; updates = 0; fail_alloc = fail_import = 0; nameFixed(); }
EX void mock_fail(int a, int i) { fail_alloc = a; fail_import = i; }

static ion_buffer *mkbuf(u32 size) {
    void *v = mmap((void *)(0x70000000 + next_off), size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (v == MAP_FAILED) { printf("mmap failed\n"); exit(2); }
    ion_buffer *b = (ion_buffer *)calloc(1, sizeof(*b));
    b->handle = (void *)(0x1000 + next_off / 4096);
    b->size = size; b->map_fd = -1; b->virt = (uint8_t *)v; b->phys = 0x90000000 + next_off;
    next_off += size;
    mkname(b, "ion");
    return b;
}
EX ion_buffer *ion_alloc_buffer(u32 size, u32 align, u32 mask, u32 flags) {
    printf("ion_alloc %x %x %x %x\n", size, align, mask, flags);
    if (fail_alloc) return NULL;
    ion_buffer *b = mkbuf(size);
    memset(b->virt, 0xAA, size);
    b->flags = flags;
    return b;
}
EX ion_buffer *ion_import_buffer(int fd, u32 size) {
    printf("ion_import %d %x\n", fd, size);
    return fail_import ? NULL : mkbuf(size);
}
EX void ion_free_buffer(ion_buffer *b) {
    if (!b) return;
    printf("ion_free %s\n", nm(b)); munmap(b->virt, b->size); free(b);
}
EX int ion_share_buffer(ion_buffer *b) {
    if (!b) return -1;
    int fd = open("/dev/null", O_RDWR); printf("ion_share %s = %d\n", nm(b), fd); return fd;
}
EX void ion_unshare_buffer(int fd) { printf("ion_unshare %d\n", fd); if (fd >= 0) close(fd); }
EX int ion_buffer_update(void *h) { printf("ion_update %p\n", h); updates++; return 0; }
EX int ion_get_buffer_update(void *h, u32 *c) { printf("ion_get_update %p\n", h); *c = updates; return 0; }

struct mm_context { int fd; };
EX mm_context *mm_open(u32 dev, mm_callback cb, void *cookie) {
    mm_context *m = (mm_context *)malloc(sizeof(*m)); m->fd = open("/dev/zero", O_RDWR);
    mkname(m, "mm"); printf("mm_open %u cb=%d %p = %d\n", dev, cb != NULL, cookie, m->fd);
    return m;
}
EX mm_context *mm_create(int fd, mm_callback cb, void *cookie) {
    mm_context *m = (mm_context *)malloc(sizeof(*m)); m->fd = dup(fd);
    mkname(m, "mm"); printf("mm_create %d cb=%d %p = %d\n", fd, cb != NULL, cookie, m->fd);
    return m;
}
EX void mm_close(mm_context *m) { printf("mm_close %s\n", nm(m)); close(m->fd); free(m); }
EX int mm_get_fd(mm_context *m) { printf("mm_get_fd %s\n", nm(m)); return m->fd; }
EX void mm_sync(mm_context *m) { printf("mm_sync %s\n", nm(m)); }
EX ssize_t mm_write(mm_context *m, mm_context *a, mm_context *b, u32 id, u32 type, u32 size, void *d) {
    printf("mm_write %s", nm(m)); printf(" after=%s", nm(a)); printf(" before=%s", nm(b));
    printf(" %x %x %x %p\n", id, type, size, d); return 0;
}
EX void rtos_add_mapping(u32 phys, void *virt, u32 size, const void *cookie, int fd) {
    /* on register the vendor code leaves fd as whatever is on the stack */
    printf("rtos_add %x %p %x cookie=%d\n", phys, virt, size, cookie != NULL); (void)fd;
}
EX void rtos_remove_mapping(u32 phys, void *virt, u32) { printf("rtos_remove %x %p\n", phys, virt); }

/* C++ side: raw vtables, so a call to the wrong slot shows up in the log. */
struct Obj { void **vt; void *mem; u32 w, h, cw, ch; };
static void useMem(HwMemHandle *h) {
    u32 p = 0, s = 0; void *v = 0;
    int r = h->acquire(); int c1 = h->refCount(); r += h->release(); int l = h->lock(&p, &v, &s); int u = h->unlock();
    h->slot7(); h->slot8();
    printf("  mem phys=%x virt=%p size=%x r=%d ref=%d l=%d u=%d s9=%d s10=%d\n", p, v, s, r, c1, l, u,
            h->slot9(), h->slot10());
}
template<int N> static int bad(Obj *o) { printf("UNEXPECTED slot %d on %s\n", N, nm(o)); return 0; }
static int del(Obj *o) { printf("delete %s\n", nm(o)); if (o->mem) ((HwMemHandle *)o->mem)->release(); o->mem = 0; return 0; }
static int bufMem(Obj *o, HwMemHandle *h) {
    printf("%s.setMem %s\n", nm(o), h ? "" : "null");
    if (h) { useMem(h); h->acquire(); }
    if (o->mem) ((HwMemHandle *)o->mem)->release();
    o->mem = h; return 0;
}
static int bufGeo(Obj *o, u32 w, u32 h) { printf("%s.geometry %u %u\n", nm(o), w, h); o->w = w; o->h = h; return 0; }
static int bufFmt(Obj *o, u32 a, u32 b, u32 c) { printf("%s.format %x %u %u\n", nm(o), a, b, c); return 0; }
static int bufCrop(Obj *o, u32 w, u32 h) { printf("%s.crop %u %u\n", nm(o), w, h); o->cw = w; o->ch = h; return 0; }
static int bufCopy(Obj *o, Obj *f) { printf("%s", nm(o)); printf(".copy %s\n", nm(f)); return 0; }
static int bufGetGeo(Obj *o, u32 *w, u32 *h) { *w = o->w; *h = o->h; return 0; }
static int bufCropR(Obj *o, u32 l, u32 t, u32 r, u32 b) { printf("%s.cropRect %u %u %u %u\n", nm(o), l, t, r, b); return 0; }
static int bufGetCrop(Obj *o, u32 *l, u32 *t, u32 *r, u32 *b) { *l = *t = 0; *r = o->cw; *b = o->ch; return 0; }
static int opXf(Obj *o, u32 t) { printf("%s.transform %x\n", nm(o), t); return 0; }
static int opRect(Obj *o, u32 x, u32 y, u32 w, u32 h) { printf("%s.rect %u %u %u %u\n", nm(o), x, y, w, h); return 0; }
static mm_context ispMm, v3dMm;
static int proc(Obj *o, Obj *s, Obj *d, Obj *op, u32 a) {
    printf("%s.process", nm(o)); printf(" src=%s", nm(s)); printf(" dst=%s", nm(d)); printf(" op=%s %u\n", nm(op), a);
    return 0;
}
static int begin(Obj *o, Obj *d, u32 a) { printf("%s.begin", nm(o)); printf(" %s %u\n", nm(d), a); return 0; }
static int draw(Obj *o, Obj *s, Obj *op) { printf("%s.draw", nm(o)); printf(" %s", nm(s)); printf(" %s\n", nm(op)); return 0; }
static int endc(Obj *o, u32 a) { printf("%s.end %u\n", nm(o), a); return 0; }
static void *interlock(Obj *o);
#define B(n) (void *)bad<n>
static void *bufVt[] = { B(0), (void *)del, (void *)bufCopy, (void *)bufMem, B(4), (void *)bufGeo, (void *)bufGetGeo, (void *)bufFmt,
    B(8), (void *)bufCropR, (void *)bufCrop, (void *)bufGetCrop, B(12), B(13), B(14), B(15) };
static void *opVt[] = { B(0), (void *)del, (void *)opRect, B(3), (void *)opXf, B(5), B(6), B(7), B(8), B(9) };
static void *ispVt[] = { B(0), B(1), B(2), (void *)begin, (void *)draw, (void *)endc, (void *)proc, (void *)interlock, B(8), B(9) };
static Obj isp = { ispVt, 0 }, v3d = { ispVt, 0 };
static void *interlock(Obj *o) { return o == &isp ? &ispMm : &v3dMm; }
static Obj *mk(void **vt, const char *n) { Obj *o = (Obj *)calloc(1, sizeof(*o)); o->vt = vt; mkname(o, n); return o; }
EX Obj *mock_img() { return mk(bufVt, "ext"); }

HwImgBuf *HwImgBuf::create(unsigned a, unsigned b, unsigned c, unsigned d, unsigned e) {
    printf("HwImgBuf::create %u %u %u %u %u\n", a, b, c, d, e); return (HwImgBuf *)mk(bufVt, "img");
}
HwImgOp *HwImgOp::create() { return (HwImgOp *)mk(opVt, "op"); }
HwComposer *getISPComposer() { return (HwComposer *)&isp; }
HwComposer *getV3DComposer() { return (HwComposer *)&v3d; }
static void nameFixed() {
    mock_name(&isp, "isp"); mock_name(&ispMm, "ispmm"); mock_name(&v3d, "v3d"); mock_name(&v3dMm, "v3dmm");
}

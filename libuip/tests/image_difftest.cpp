/*
 * HwImgBuf, HwImgOp and the ARM composer: vendor against ours, on the phone.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../gralloc/WrapMemHandle.h"

typedef HwImgBuf *(*newbuf_t)(unsigned, unsigned, unsigned, unsigned, unsigned);
typedef HwImgOp *(*newop_t)();
typedef HwComposer *(*getc_t)();
static int checks, bad;
#define CHECK(c) do { checks++; if (!(c) && bad++ < 40) printf("line %d: %s (%s)\n", __LINE__, #c, what); } while (0)
static char what[128];
static uint32_t r() { static uint32_t s = 12345; s = s * 1664525u + 1013904223u; return s >> 8; }

int main(int, char **argv)
{
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("%s\n", dlerror()); return 2; }
    newbuf_t vbuf = (newbuf_t)dlsym(h, "_ZN8HwImgBuf6createEjjjjj");
    newop_t vop = (newop_t)dlsym(h, "_ZN7HwImgOp6createEv");
    getc_t varm = (getc_t)dlsym(h, "_Z14getARMComposerv");
    int (*vinit)() = (int (*)())dlsym(h, "mem_init");
    if (!vbuf || !vop || !varm || !vinit || vbuf == HwImgBuf::create) { printf("symbols\n"); return 2; }
    vinit();

    static const unsigned dims[][2] = { { 0, 0 }, { 1, 1 }, { 33, 17 }, { 176, 144 }, { 480, 800 }, { 641, 481 } };
    int sized = 0;
    for (auto &d : dims) for (unsigned f = 0; f < 35; f++) for (unsigned l = 0; l < 8; l++) for (unsigned x = 0; x < 5; x += 3) {
        snprintf(what, sizeof(what), "create %ux%u f%u l%u %u", d[0], d[1], f, l, x);
        HwImgBuf *b[2] = { vbuf(d[0], d[1], f, l, x), HwImgBuf::create(d[0], d[1], f, l, x) };
        CHECK(!b[0] == !b[1]);
        if (!b[0] || !b[1]) continue;
        uint32_t v[2][24]; memset(v, 0, sizeof(v));
        for (int i = 0; i < 2; i++) {
            uint32_t *o = v[i]; HwMemHandle *m = NULL; void *virt; uint32_t phys;
            b[i]->getMemHandle(&m);
            if (m) { o[0] = m->refCount(); m->lock(&phys, &virt, &o[1]); m->unlock(); o[2] = phys & 4095; sized++; }
            b[i]->getGeometry(o + 3, o + 4); b[i]->getFormat(o + 5, o + 6, o + 7); b[i]->getCropRect(o + 8, o + 9, o + 10, o + 11);
            o[12] = b[i]->setFormat(f, l, x); b[i]->setGeometry(9, 8); b[i]->getCropRect(o + 13, o + 14, o + 15, o + 16);
            b[i]->setCrop(5, 6); b[i]->setGeometry(100, 90); b[i]->getCropRect(o + 17, o + 18, o + 19, o + 20);
            b[i]->getFormat(o + 21, o + 22, o + 23);
        }
        CHECK(!memcmp(v[0], v[1], sizeof(v[0])));
        /* each other's objects: the interface is the vendor's */
        HwImgBuf *ca = vbuf(0, 0, 0, 0, 0), *cb = HwImgBuf::create(0, 0, 0, 0, 0);
        ca->copyFrom(b[1]); cb->copyFrom(b[0]);
        HwMemHandle *m1, *m2; ca->getMemHandle(&m1); b[1]->getMemHandle(&m2); CHECK(m1 == m2);
        cb->getMemHandle(&m1); b[0]->getMemHandle(&m2); CHECK(m1 == m2 && (!m1 || m1->refCount() == 2));
        delete ca; delete cb; delete b[0]; delete b[1];
    }
    HwImgOp *o[2] = { vop(), HwImgOp::create() };
    for (int i = 0; i < 2; i++) {
        uint32_t a = 9, b, c, d, t = 9;
        o[i]->getRect(&a, &b, &c, &d); o[i]->getTransform(&t); CHECK(!a && !b && !c && !d && !t);
        o[i]->setRect(1, 2, 3, 4); o[i]->setTransform(7);
        HwImgOp *n = i ? vop() : HwImgOp::create(); n->copyFrom(o[i]);
        n->getRect(&a, &b, &c, &d); n->getTransform(&t); CHECK(a == 1 && b == 2 && c == 3 && d == 4 && t == 7);
        delete n;
    }

    /* software conversions; the area behind the image has to stay untouched too */
    const uint32_t room = 4 << 20;
    uint8_t *in = (uint8_t *)malloc(room), *out[2] = { (uint8_t *)malloc(room), (uint8_t *)malloc(room) };
    for (uint32_t i = 0; i < room; i++) in[i] = r();
    static const unsigned kinds[][4] = { { 0x12, 1, 0x10, 5 }, { 0x10, 5, 0x12, 1 }, { 0x12, 1, 0x12, 1 }, { 0x10, 5, 0x10, 3 },
                                         { 0x10, 1, 0x12, 1 }, { 1, 1, 1, 1 }, { 0x12, 1, 0x10, 3 } };
    int changed = 0;
    HwComposer *comp[2] = { varm(), getARMComposer() };
    CHECK(comp[0]->barrier() == comp[1]->barrier() && comp[0]->getInterlock() == comp[1]->getInterlock());
    CHECK(comp[0]->begin(NULL, 0) == comp[1]->begin(NULL, 0) && comp[0]->draw(NULL, NULL) == comp[1]->draw(NULL, NULL) && comp[0]->end(0) == comp[1]->end(0));
    for (int n = 0; n < 700; n++) {
        const unsigned *k = kinds[n % 7];
        uint32_t w = (r() % 64 + 1) * (n % 3 ? 16 : 2), ht = (r() % 48 + 1) * (n % 3 ? 16 : 2);
        uint32_t cw = n % 2 ? w : (r() % (w / 2) + 1) * 2, ch = n % 2 ? ht : (r() % (ht / 2) + 1) * 2;
        uint32_t dw = n % 5 ? cw : w, dh = n % 5 ? ch : ht;
        snprintf(what, sizeof(what), "convert %x/%u -> %x/%u %ux%u crop %ux%u to %ux%u", k[0], k[1], k[2], k[3], w, ht, cw, ch, dw, dh);
        int ret[2];
        for (int i = 0; i < 2; i++) {
            memset(out[i], 0x77, room);
            HwImgBuf *s = i ? HwImgBuf::create(0, 0, 0, 0, 0) : vbuf(0, 0, 0, 0, 0), *d = i ? HwImgBuf::create(0, 0, 0, 0, 0) : vbuf(0, 0, 0, 0, 0);
            HwMemHandle *ms = new WrapMemHandle(0x1000, in, room), *md = new WrapMemHandle(0x2000, out[i], room);
            s->setMemHandle(ms); d->setMemHandle(md); ms->release(); md->release();
            s->setFormat(k[0], k[1], 3); s->setGeometry(w, ht); s->setCropRect(0, 0, cw, ch);
            d->setFormat(k[2], k[3], 3); d->setGeometry(w, ht);
            o[i]->setTransform(0); o[i]->setRect(0, 0, dw, dh);
            ret[i] = comp[i]->imgProcess(s, d, o[i], 0);
            delete s; delete d;
        }
        CHECK(ret[0] == ret[1]);
        CHECK(!memcmp(out[0], out[1], room));
        changed += out[1][0] != 0x77 || out[1][1] != 0x77;
    }
    printf("%d buffers with memory, %d conversions wrote something, %d checks, %d differences\n", sized, changed, checks, bad);
    return bad != 0;
}

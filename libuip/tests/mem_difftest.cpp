/*
 * Performs the same random operations with the vendor's libuip.so and with ours on the real
 * /dev/ion and compares what a caller can see.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../mem.h"

#define F(ret, name, args) typedef ret (*name##_t) args; static name##_t v_##name
F(int, mem_init, ());
F(mem_handle *, mem_alloc_ex, (uint32_t, int, uint32_t, const char *));
F(mem_handle *, mem_strdup_ex, (const char *, const char *));
F(mem_handle *, mem_wrap, (uint32_t, uint32_t, int, uint32_t, const char *));
F(int, mem_resize_ex, (mem_handle *, uint32_t));
F(void, mem_acquire, (mem_handle *));
F(void, mem_release, (mem_handle *));
F(int, mem_retain, (mem_handle *));
F(void, mem_unretain, (mem_handle *));
F(void, mem_acquire_retain, (mem_handle *));
F(void, mem_unretain_release_multiple, (mem_ref *, uint32_t));
F(void *, mem_lock, (mem_handle *));
F(void, mem_unlock, (mem_handle *));
F(void, mem_lock_multiple, (uint32_t *, mem_ref *, uint32_t));
F(void, mem_unlock_multiple, (mem_ref *, uint32_t));
F(uint32_t, mem_get_size, (mem_handle *));
F(int, mem_get_align, (mem_handle *));
F(uint32_t, mem_get_flags, (mem_handle *));
F(int, mem_get_ref_count, (mem_handle *));
F(void, mem_set_term, (mem_handle *, mem_term_t));
F(void, mem_shrink, ());
F(uint32_t, mem_get_free_space, ());
F(uint32_t, mem_get_legacy_size, ());
F(void *, mem_alloc_legacy_ex, (uint32_t));
F(void *, mem_alloc_legacy_enc, (uint32_t, uint32_t));
F(void, mem_free_legacy, (void *));
F(uint32_t, rtos_hw_addr, (const void *));
F(void *, rtos_hw_unaddr, (uint32_t));
F(void, rtos_add_mapping, (uint32_t, void *, uint32_t, const void *, int));
F(void, rtos_remove_mapping, (uint32_t, void *, uint32_t));

static int checks, bad, step;
#define CHECK(c) do { checks++; if (!(c) && bad++ < 40) printf("step %d line %d: %s\n", step, __LINE__, #c); } while (0)

static int terms; static uint32_t termSize; static unsigned char termByte;
static void onTerm(void *p, uint32_t size) { terms++; termSize = size; termByte = size ? *(unsigned char *)p : 0; }

struct Pair { mem_handle *v, *o; uint32_t size, flags; unsigned char fill; int extra; };
static Pair live[400];
static int n;

static unsigned r() { static unsigned long long s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (unsigned)(s >> 11); }

static void compare(Pair &p)
{
    CHECK(mem_get_size(p.o) == v_mem_get_size(p.v));
    CHECK(mem_get_align(p.o) == v_mem_get_align(p.v));
    CHECK(mem_get_flags(p.o) == v_mem_get_flags(p.v));
    CHECK(mem_get_ref_count(p.o) == v_mem_get_ref_count(p.v));
    CHECK(p.o->lock == p.v->lock && p.o->retain == p.v->retain && p.o->fd == p.v->fd);
    if (!p.size) return;
    unsigned char *a = (unsigned char *)v_mem_lock(p.v), *b = (unsigned char *)mem_lock(p.o);
    /* nobody else has written into it */
    uint32_t stepBy = p.size > 4096 ? p.size / 61 : 1;
    bool same = true;
    for (uint32_t i = 0; i < p.size; i += stepBy) same &= a[i] == p.fill && b[i] == p.fill;
    same &= b[p.size - 1] == p.fill;
    CHECK(same);
    CHECK((rtos_hw_addr(b) == 0) == (v_rtos_hw_addr(a) == 0));
    CHECK(rtos_hw_addr(b) == p.o->phys && v_rtos_hw_addr(a) == p.v->phys);
    if (p.o->phys) {
        CHECK(rtos_hw_unaddr(p.o->phys + p.size - 1) == b + p.size - 1);
        uint32_t al = p.o->align > 1 ? 1u << (31 - __builtin_clz(p.o->align)) : 1;
        CHECK(((uint32_t)b & (al - 1)) == 0 && (p.o->phys & (al - 1)) == 0 && (p.o->phys & 31) == 0);
    }
    mem_ref rv[2] = { { p.v, 5 }, { NULL, 77 } }, ro[2] = { { p.o, 5 }, { NULL, 77 } };
    uint32_t pv[2] = { 1, 1 }, po[2] = { 1, 1 };
    v_mem_lock_multiple(pv, rv, 2); mem_lock_multiple(po, ro, 2);
    CHECK(po[0] - p.o->phys == pv[0] - p.v->phys && po[1] == 77 && pv[1] == 77);
    v_mem_unlock_multiple(rv, 2); mem_unlock_multiple(ro, 2);
    v_mem_unlock(p.v); mem_unlock(p.o);
}

static void drop(int i)
{
    Pair &p = live[i];
    compare(p);
    while (p.extra-- > 0) {
        mem_ref a = { p.v, 0 }, b = { p.o, 0 };
        v_mem_unretain_release_multiple(&a, 1); mem_unretain_release_multiple(&b, 1);
    }
    v_mem_set_term(p.v, onTerm); mem_set_term(p.o, onTerm);
    int t = terms; termSize = ~0u;
    v_mem_release(p.v); CHECK(terms == t + 1); uint32_t s = termSize; int by = termByte;
    mem_release(p.o); CHECK(terms == t + 2 && termSize == s && termByte == by);
    live[i] = live[--n];
}

static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char **argv)
{
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("%s\n", dlerror()); return 2; }
#define L(name) if (!(v_##name = (name##_t)dlsym(h, #name)) || (void *)v_##name == (void *)name) { printf("no " #name "\n"); return 2; }
    L(mem_init) L(mem_alloc_ex) L(mem_strdup_ex) L(mem_wrap) L(mem_resize_ex) L(mem_acquire) L(mem_release)
    L(mem_retain) L(mem_unretain) L(mem_acquire_retain) L(mem_unretain_release_multiple) L(mem_lock)
    L(mem_unlock) L(mem_lock_multiple) L(mem_unlock_multiple) L(mem_get_size) L(mem_get_align)
    L(mem_get_flags) L(mem_get_ref_count) L(mem_set_term) L(mem_shrink) L(mem_get_free_space)
    L(mem_get_legacy_size) L(mem_alloc_legacy_ex) L(mem_alloc_legacy_enc) L(mem_free_legacy) L(rtos_hw_addr)
    L(rtos_hw_unaddr) L(rtos_add_mapping) L(rtos_remove_mapping)
    CHECK(mem_init() == v_mem_init());
    CHECK(mem_init() == v_mem_init());

    /* the fixed handles */
    mem_handle *vz = *(mem_handle **)dlsym(h, "MEM_ZERO_SIZE_HANDLE"), *oz = MEM_ZERO_SIZE_HANDLE;
    mem_handle *ve = *(mem_handle **)dlsym(h, "MEM_EMPTY_STRING_HANDLE"), *oe = MEM_EMPTY_STRING_HANDLE;
    for (int i = 0; i < 2; i++) {
        mem_handle *a = i ? NULL : vz, *b = i ? NULL : oz;
        CHECK(v_mem_get_size(a) == mem_get_size(b) && v_mem_lock(a) == mem_lock(b));
        CHECK(v_mem_get_ref_count(a) == mem_get_ref_count(b) && v_mem_retain(a) == mem_retain(b));
        mem_acquire(b); mem_release(b); mem_release(b); mem_unretain(b); mem_unlock(b);
    }
    CHECK(v_mem_get_size(ve) == mem_get_size(oe) && !strcmp((char *)v_mem_lock(ve), (char *)mem_lock(oe)));
    CHECK(v_mem_get_align(ve) == mem_get_align(oe) && v_mem_get_flags(ve) == mem_get_flags(oe));
    CHECK(v_mem_get_ref_count(ve) == mem_get_ref_count(oe));
    CHECK(v_mem_get_free_space() == mem_get_free_space() && v_mem_get_legacy_size() == mem_get_legacy_size());

    static const uint32_t flagsets[] = { 0, 4, 8, 0x20, 0x28, 0x408, 0x40c, 0x424, 0x42c };
    static const int aligns[] = { 0, 1, 4, 32, 48, 64, 256, 4096 };
    int rounds = argc > 2 ? atoi(argv[2]) : 60000;
    for (step = 0; step < rounds; step++) {
        unsigned op = r() % 16;
        if (op < 6 && n < 400) {
            Pair p; memset(&p, 0, sizeof(p));
            unsigned k = r() % 100;
            p.size = k < 3 ? 0 : k < 70 ? r() % 600 : k < 95 ? r() % 20000 : r() % 300000;
            p.flags = flagsets[r() % 9];
            int al = aligns[r() % 8];
            p.v = v_mem_alloc_ex(p.size, al, p.flags, "test"); p.o = mem_alloc_ex(p.size, al, p.flags, "test");
            CHECK(!p.v == !p.o);
            if (!p.v || !p.o) { if (p.v) v_mem_release(p.v); if (p.o) mem_release(p.o); continue; }
            if (p.size && !(p.flags & 0x20)) {
                unsigned char *b = (unsigned char *)p.o->virt; uint32_t sum = 0;
                for (uint32_t i = 0; i < p.size; i++) sum += b[i];
                CHECK(sum == 0);
            }
            p.fill = r() % 255 + 1;
            memset(p.v->virt, p.fill, p.size); memset(p.o->virt, p.fill, p.size);
            live[n++] = p;
        } else if (op < 11 && n) {
            drop(r() % n);
        } else if (op == 11 && n) {
            Pair &p = live[r() % n];
            uint32_t s = r() % 3000 + 1, keep = s < p.size ? s : p.size;
            CHECK(v_mem_resize_ex(p.v, s) == mem_resize_ex(p.o, s));
            bool same = true;
            for (uint32_t i = 0; i < keep; i++) same &= ((unsigned char *)p.o->virt)[i] == p.fill;
            CHECK(same);
            p.size = s;
            memset(p.v->virt, p.fill, s); memset(p.o->virt, p.fill, s);
        } else if (op == 12 && n) {
            Pair &p = live[r() % n];
            v_mem_acquire_retain(p.v); mem_acquire_retain(p.o); p.extra++;
            compare(p);
        } else if (op == 13) {
            char s[40]; int l = r() % 39; memset(s, 'a' + r() % 26, l); s[l] = 0;
            mem_handle *a = v_mem_strdup_ex(s, "s"), *b = mem_strdup_ex(s, "s");
            CHECK(!strcmp((char *)a->virt, s) && !strcmp((char *)b->virt, s));
            CHECK(a->size == b->size && a->align == b->align && a->flags == b->flags && a->lock == b->lock);
            v_mem_release(a); mem_release(b);
        } else if (op == 14 && r() % 40 == 0) {
            uint32_t f = r() & 1 ? 8 : 4;
            unsigned char *a = (unsigned char *)v_mem_alloc_legacy_ex(f), *b = (unsigned char *)mem_alloc_legacy_ex(f);
            CHECK(a && b);
            if (a && b) {
                CHECK(((uint32_t)b & 4095) == 0 && rtos_hw_addr(b) && v_rtos_hw_addr(a));
                b[0] = 1; b[0x1ffff] = 2;
                v_mem_free_legacy(a); mem_free_legacy(b);
            }
        } else if (op == 15 && r() % 100 == 0) {
            v_mem_shrink(); mem_shrink();
        }
    }
    while (n) drop(n - 1);
    step = -1;

    /* registered mappings; without pool blocks next to them, which only their owner knows */
    v_mem_shrink(); mem_shrink();
    ion_buffer *buf = ion_alloc_buffer(65536, 0, 0, (1u << 31) | (1u << 16) | (1u << 24));
    v_rtos_add_mapping(buf->phys, buf->virt, buf->size, NULL, buf->map_fd);
    rtos_add_mapping(buf->phys, buf->virt, buf->size, NULL, buf->map_fd);
    static const uint32_t wraps[][2] = { { 0, 65536 }, { 100, 65436 }, { 4096, 10 }, { 100, 65437 }, { 65535, 1 }, { 70000, 1 } };
    for (auto &w : wraps) {
        uint32_t at = (uint32_t)buf->virt + w[0];
        mem_handle *a = v_mem_wrap(at, w[1], 32, 8, "w"), *b = mem_wrap(at, w[1], 32, 8, "w");
        CHECK(!a == !b);
        CHECK(rtos_hw_addr((void *)at) == v_rtos_hw_addr((void *)at));
        CHECK((rtos_hw_addr((void *)at) != 0) == (w[0] < 65536));
        CHECK(rtos_hw_unaddr(buf->phys + w[0]) == v_rtos_hw_unaddr(buf->phys + w[0]));
        if (a && b) {
            CHECK(a->phys == b->phys && a->virt == b->virt && a->size == b->size && a->flags == b->flags);
            CHECK(a->align == b->align && a->fd >= 0 && b->fd >= 0);
            v_mem_release(a); mem_release(b);
        }
    }
    v_rtos_remove_mapping(buf->phys, buf->virt, buf->size); rtos_remove_mapping(buf->phys, buf->virt, buf->size);
    CHECK(rtos_hw_addr(buf->virt) == 0 && v_rtos_hw_addr(buf->virt) == 0);
    ion_free_buffer(buf);

    /* speed: a mix of small and medium allocations with a few hundred alive */
    double took[2];
    for (int which = 0; which < 2; which++) {
        static mem_handle *m[300]; memset(m, 0, sizeof(m));
        double t = now();
        for (int i = 0; i < 40000; i++) {
            int k = (i * 7919) % 300;
            uint32_t s = (i * 104729u) % (i % 5 ? 500 : 9000) + 1;
            if (m[k]) which ? mem_release(m[k]) : v_mem_release(m[k]);
            m[k] = which ? mem_alloc_ex(s, 32, 0x28, "p") : v_mem_alloc_ex(s, 32, 0x28, "p");
        }
        took[which] = now() - t;
        for (auto x : m) if (x) which ? mem_release(x) : v_mem_release(x);
    }
    v_mem_shrink(); mem_shrink();
    printf("%d operations, %d checks, %d differences; 40000 allocations: vendor %.0f ms, ours %.0f ms\n",
           rounds, checks, bad, took[0] * 1e3, took[1] * 1e3);
    return bad != 0;
}

/*
 * Runs our ion_* functions and those of the vendor libuip.so on the real /dev/ion and compares.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../../gralloc/uip.h"

#define F(ret, name, args) typedef ret (*name##_t) args; static name##_t v_##name
F(ion_buffer *, ion_alloc_buffer, (uint32_t, uint32_t, uint32_t, uint32_t));
F(void, ion_free_buffer, (ion_buffer *));
F(int, ion_share_buffer, (ion_buffer *));
F(ion_buffer *, ion_import_buffer, (int, uint32_t));
F(int, ion_buffer_update, (void *));
F(int, ion_get_buffer_update, (void *, uint32_t *));
F(int, ion_invalidate_cache, (void *, uint32_t, uint32_t));

static int checks, bad;
#define CHECK(c) do { checks++; if (!(c)) { bad++; printf("line %d: %s (size %u align %u mask %x flags %x)\n", \
        __LINE__, #c, size, align, mask, flags); } } while (0)

static int openFds()
{
    int n = 0;
    for (int i = 0; i < 1024; i++) n += lseek(i, 0, SEEK_CUR) != -1 || dup2(i, i) == i;
    return n;
}

int main(int, char **argv)
{
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("%s\n", dlerror()); return 2; }
#define L(name) if (!(v_##name = (name##_t)dlsym(h, #name))) { printf("no " #name "\n"); return 2; }
    L(ion_alloc_buffer) L(ion_free_buffer) L(ion_share_buffer) L(ion_import_buffer)
    L(ion_buffer_update) L(ion_get_buffer_update) L(ion_invalidate_cache)
    if ((void *)v_ion_alloc_buffer == (void *)ion_alloc_buffer) { printf("same function\n"); return 2; }

    static const uint32_t sizes[] = { 0, 1, 4095, 4096, 4097, 460800, 1382400, 0x7ffff001, 0xfffff001 };
    static const uint32_t aligns[] = { 0, 12, 13, 4096, 0x80000000 };
    static const uint32_t masks[] = { 0, 0x25, 0x22d, 0xffff };
    static const uint32_t flagsets[] = { 0, 1u << 16, 1u << 17, 1u << 18, 1u << 31,
        (1u << 31) | (1u << 16), (1u << 31) | (1u << 20) | (1u << 16),
        (1u << 31) | (1u << 28) | (1u << 16), (1u << 31) | (1u << 29) | (1u << 16),
        (1u << 31) | (1u << 29) | (1u << 20) | (1u << 24) | (1u << 17) };
    int good = 0, fds = -1;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t size : sizes) for (uint32_t align : aligns) for (uint32_t mask : masks)
            for (uint32_t flags : flagsets) {
                ion_buffer *a = v_ion_alloc_buffer(size, align, mask, flags);
                ion_buffer *b = ion_alloc_buffer(size, align, mask, flags);
                CHECK(!a == !b);
                if (a && b) {
                    good++;
                    CHECK(a->size == b->size);
                    CHECK(a->flags == b->flags);
                    CHECK(a->reserved == b->reserved);
                    CHECK(!a->virt == !b->virt);
                    CHECK((a->map_fd < 0) == (b->map_fd < 0));
                    CHECK(a->phys && b->phys && a->phys != b->phys);
                    b->virt[0] = 0x5a; b->virt[b->size - 1] = 0xa5;
                    a->virt[0] = 0x3c; a->virt[a->size - 1] = 0xc3;
                    /* ours seen by theirs and the other way round */
                    int sb = ion_share_buffer(b), sa = v_ion_share_buffer(a);
                    CHECK(sa >= 0 && sb >= 0);
                    ion_buffer *ib = v_ion_import_buffer(sb, size), *ia = ion_import_buffer(sa, size);
                    CHECK(ia && ib);
                    if (ia && ib) {
                        CHECK(ia->phys == a->phys && ib->phys == b->phys);
                        CHECK(ia->size == a->size && ia->flags == ib->flags);
                        CHECK(!memcmp(ia->virt, a->virt, 1) && !memcmp(ib->virt, b->virt, 1));
                        CHECK(ia->virt[ia->size - 1] == 0xc3 && ib->virt[ib->size - 1] == 0xa5);
                        uint32_t c0 = 77, c1 = 77, c2 = 77;
                        CHECK(ion_get_buffer_update(ia->handle, &c0) == 0);
                        CHECK(ion_buffer_update(ia->handle) == v_ion_buffer_update(a->handle));
                        CHECK(ion_get_buffer_update(ia->handle, &c1) == 0);
                        CHECK(v_ion_get_buffer_update(a->handle, &c2) == 0);
                        CHECK(c1 == c0 + 2 && c2 == c1);
                        CHECK(ion_invalidate_cache(b->handle, 0, b->size) ==
                              v_ion_invalidate_cache(a->handle, 0, a->size));
                    }
                    if (ia) ion_free_buffer(ia);
                    if (ib) v_ion_free_buffer(ib);
                    ion_unshare_buffer(sa); ion_unshare_buffer(sb);
                }
                if (a) v_ion_free_buffer(a);
                if (b) ion_free_buffer(b);
            }
        uint32_t size = 0, align = 0, mask = 0, flags = 0;
        int n = openFds();
        if (pass) CHECK(n == fds);
        fds = n;
        CHECK(!ion_import_buffer(-1, 4096) && !v_ion_import_buffer(-1, 4096));
        CHECK(!ion_import_buffer(0, 4096) && !v_ion_import_buffer(0, 4096));
        CHECK(ion_share_buffer(NULL) == v_ion_share_buffer(NULL));
        CHECK(ion_get_buffer_update(NULL, NULL) == v_ion_get_buffer_update(NULL, NULL));
        ion_free_buffer(NULL);
    }
    printf("%d buffers from each, %d checks, %d differences, %d open files\n", good, checks, bad, fds);
    return bad != 0;
}

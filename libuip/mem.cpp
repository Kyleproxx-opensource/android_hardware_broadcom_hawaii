/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "libuip-mem"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <list>

#include <cutils/atomic.h>
#include <cutils/log.h>
#include <hardware/gralloc.h>

#include "../gralloc/WrapMemHandle.h"
#include "../gralloc/gralloc_priv.h"
#include "mem.h"
#include "pool.h"

#define EXPORT extern "C" __attribute__((visibility("default")))
#define LEGACY_SIZE 0x20000

/* memory that only the CPU uses */
class HeapMem : public WrapMemHandle {
public:
    HeapMem(void *p, uint32_t size) : WrapMemHandle(0, p, size), mPtr(p) {}
    ~HeapMem() { free(mPtr); }
private:
    void *mPtr;
};

static HwMemHandle *heapAlloc(uint32_t size)
{
    void *p = malloc(size ? size : 1);
    return p ? new HeapMem(p, size) : NULL;
}

/* ---- the two fixed handles ---- */

static char gEmptyString[1];
static mem_handle gEmptyStringHandle = {
    NULL, 1, 0, 0, NULL, NULL, NULL, 0, gEmptyString, NULL, -1, 1, 0, 0
};
static mem_handle gZeroSizeHandle = {
    NULL, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, -1, 1, 0, 0
};
EXPORT mem_handle *MEM_EMPTY_STRING_HANDLE;
EXPORT mem_handle *MEM_ZERO_SIZE_HANDLE;
mem_handle *MEM_EMPTY_STRING_HANDLE = &gEmptyStringHandle;
mem_handle *MEM_ZERO_SIZE_HANDLE = &gZeroSizeHandle;

static inline bool real(const mem_handle *h)
{
    return h && h != &gZeroSizeHandle;
}

/* ---- memory registered from outside: gralloc buffers ---- */

struct Mapping {
    uint32_t phys;
    uint8_t *virt;
    uint32_t size;
    const void *cookie;
    int fd;
};

static pthread_mutex_t gMapLock = PTHREAD_MUTEX_INITIALIZER;
static std::list<Mapping> gMappings;
static mm_context *gInterlock;
static private_module_t *gGralloc;

EXPORT void rtos_add_mapping(uint32_t phys, void *virt, uint32_t size, const void *cookie, int fd)
{
    Mapping m = { phys, (uint8_t *)virt, size, cookie, fd >= 0 ? dup(fd) : -1 };
    pthread_mutex_lock(&gMapLock);
    gMappings.push_back(m);
    pthread_mutex_unlock(&gMapLock);
}

EXPORT void rtos_remove_mapping(uint32_t phys, void *virt, uint32_t)
{
    pthread_mutex_lock(&gMapLock);
    auto it = gMappings.begin();
    while (it != gMappings.end() && (it->phys != phys || it->virt != virt))
        ++it;
    if (it != gMappings.end()) {
        if (it->fd >= 0)
            close(it->fd);
        gMappings.erase(it);
    } else {
        ALOGE("remove_mapping: 0x%08x %p is not mapped", phys, virt);
    }
    pthread_mutex_unlock(&gMapLock);
}

EXPORT uint32_t rtos_hw_addr(const void *virt)
{
    uint32_t phys = 0;
    if (poolPhys(virt, &phys))
        return phys;
    pthread_mutex_lock(&gMapLock);
    for (const Mapping &m : gMappings) {
        uint32_t off = (const uint8_t *)virt - m.virt;
        if (off < m.size) {
            phys = m.phys + off;
            break;
        }
    }
    pthread_mutex_unlock(&gMapLock);
    return phys;
}

EXPORT void *rtos_hw_unaddr(uint32_t phys)
{
    void *virt = NULL;
    if (poolVirt(phys, &virt))
        return virt;
    pthread_mutex_lock(&gMapLock);
    for (const Mapping &m : gMappings) {
        if (phys - m.phys < m.size) {
            virt = m.virt + (phys - m.phys);
            break;
        }
    }
    pthread_mutex_unlock(&gMapLock);
    return virt;
}

EXPORT void mem_register_gl_interlock(mm_context *mm)
{
    pthread_mutex_lock(&gMapLock);
    gInterlock = mm;
    pthread_mutex_unlock(&gMapLock);
}

EXPORT void mem_unregister_gl_interlock()
{
    mem_register_gl_interlock(NULL);
}

/* ---- set up ---- */

EXPORT int mem_init()
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!gGralloc) {
        const hw_module_t *module;
        if (hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &module) == 0)
            gGralloc = (private_module_t *)module;
        else
            ALOGE("no gralloc module");
    }
    pthread_mutex_unlock(&lock);
    return 1;
}

EXPORT int rtos_common_mem_init()
{
    return mem_init() ? 0 : -1;
}

EXPORT void mem_term()
{
    poolShrink();
}

/* ---- handles ---- */

static HwMemHandle *allocMem(uint32_t size, int align, uint32_t flags)
{
    if (size == 0 || flags == 0)
        return heapAlloc(size);
    uint32_t shift = align > 1 ? 31 - __builtin_clz(align) : 0;
    uint32_t pool = POOL_USER_MAP;
    pool |= flags & MEM_FLAG_DIRECT ? POOL_UNCACHED | POOL_HWWR : POOL_WRITETHROUGH;
    if (flags & MEM_FLAG_256M)
        pool |= POOL_256M | POOL_HWWR;
    if (flags & MEM_FLAG_SECURE)
        pool |= POOL_SECURE;
    return poolAlloc(size, shift, pool);
}

static mem_handle *newHandle(HwMemHandle *mem, int align, uint32_t flags, const char *desc)
{
    mem_handle *h = (mem_handle *)calloc(1, sizeof(*h));
    if (!h) {
        mem->release();
        return NULL;
    }
    h->align = align;
    h->flags = flags;
    h->desc = desc;
    h->mem = mem;
    h->fd = -1;
    h->ref = 1;
    mem->lock(&h->phys, &h->virt, &h->size);
    return h;
}

EXPORT mem_handle *mem_alloc_ex(uint32_t size, int align, uint32_t flags, const char *desc)
{
    HwMemHandle *mem = allocMem(size, align, flags);
    mem_handle *h = mem ? newHandle(mem, align, flags, desc) : NULL;
    if (h && !(flags & (MEM_FLAG_NO_INIT | MEM_FLAG_SECURE)))
        memset(h->virt, 0, size);
    return h;
}

EXPORT mem_handle *mem_strdup_ex(const char *str, const char *desc)
{
    mem_handle *h = mem_alloc_ex(strlen(str) + 1, 1, 0, desc);
    if (h)
        strcpy((char *)h->virt, str);
    return h;
}

/* a handle for part of a registered mapping */
EXPORT mem_handle *mem_wrap(uint32_t virt, uint32_t size, int align, uint32_t flags,
                            const char *desc)
{
    mem_handle *h = NULL;
    pthread_mutex_lock(&gMapLock);
    for (const Mapping &m : gMappings) {
        uint32_t off = virt - (uint32_t)m.virt;
        if (off > m.size || size > m.size - off)
            continue;
        h = newHandle(new WrapMemHandle(m.phys + off, (void *)virt, size), align, flags, desc);
        if (h && m.fd >= 0)
            h->fd = dup(m.fd);      /* keeps the buffer alive */
        break;
    }
    pthread_mutex_unlock(&gMapLock);
    if (!h)
        ALOGE("wrap: 0x%08x + %u is not mapped", virt, size);
    return h;
}

EXPORT int mem_resize_ex(mem_handle *h, uint32_t size)
{
    if (!real(h) || h == &gEmptyStringHandle)
        return 0;
    HwMemHandle *mem = NULL, *old = h->mem;
    if (size) {
        mem = allocMem(size, h->align, h->flags);
        if (!mem)
            return 0;
    }
    void *from = h->virt;
    uint32_t keep = h->size < size ? h->size : size;
    h->mem = mem;
    h->phys = 0;
    h->virt = NULL;
    if (mem) {
        mem->lock(&h->phys, &h->virt, &h->size);
        if (!(h->flags & MEM_FLAG_SECURE))
            memcpy(h->virt, from, keep);
    }
    h->size = size;
    if (old) {
        old->unlock();
        old->release();
    }
    return 1;
}

EXPORT void mem_acquire(mem_handle *h)
{
    if (real(h))
        android_atomic_inc(&h->ref);
}

EXPORT void mem_release(mem_handle *h)
{
    if (!real(h) || android_atomic_dec(&h->ref) != 1 || h == &gEmptyStringHandle)
        return;
    if (h->term)
        h->term(h->virt, h->size);
    if (h->mem) {
        h->mem->unlock();
        h->mem->release();
    }
    if (h->fd >= 0)
        close(h->fd);
    free(h);
}

EXPORT int mem_retain(mem_handle *h)
{
    if (!real(h))
        return 0;
    android_atomic_inc(&h->retain);
    return 1;
}

EXPORT void mem_unretain(mem_handle *h)
{
    if (real(h))
        android_atomic_dec(&h->retain);
}

EXPORT void mem_acquire_retain(mem_handle *h)
{
    mem_acquire(h);
    mem_retain(h);
}

EXPORT void mem_unretain_release_multiple(mem_ref *refs, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        mem_unretain(refs[i].handle);
        mem_release(refs[i].handle);
    }
}

EXPORT void *mem_lock(mem_handle *h)
{
    if (!real(h))
        return NULL;
    android_atomic_inc(&h->lock);
    return h->virt;
}

EXPORT void mem_unlock(mem_handle *h)
{
    if (real(h))
        android_atomic_dec(&h->lock);
}

EXPORT void mem_lock_multiple(uint32_t *phys, mem_ref *refs, uint32_t count)
{
    pthread_mutex_lock(&gMapLock);
    for (uint32_t i = 0; i < count; i++) {
        mem_handle *h = refs[i].handle;
        phys[i] = refs[i].offset;
        if (!h)
            continue;
        android_atomic_inc(&h->lock);
        phys[i] += h->phys;

        uint32_t unused;
        if (!gInterlock || !gGralloc || poolPhys(h->virt, &unused))
            continue;
        /* a gralloc buffer: let the GPU wait until its writer is done */
        for (const Mapping &m : gMappings)
            if (m.cookie && h->phys - m.phys < m.size)
                gGralloc->getRgbBuffer((private_handle_t *)m.cookie, gInterlock, NULL, NULL, NULL);
    }
    pthread_mutex_unlock(&gMapLock);
}

EXPORT void mem_unlock_multiple(mem_ref *refs, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        if (refs[i].handle)
            android_atomic_dec(&refs[i].handle->lock);
}

EXPORT uint32_t mem_get_size(mem_handle *h) { return real(h) ? h->size : 0; }
EXPORT int mem_get_align(mem_handle *h) { return real(h) ? h->align : 0; }
EXPORT uint32_t mem_get_flags(mem_handle *h) { return real(h) ? h->flags : 0; }
EXPORT int mem_get_ref_count(mem_handle *h) { return real(h) ? h->ref : 0; }
EXPORT mem_term_t mem_get_term(mem_handle *h) { return real(h) ? h->term : NULL; }

EXPORT void mem_set_term(mem_handle *h, mem_term_t term)
{
    if (real(h))
        h->term = term;
}

EXPORT void mem_shrink() { poolShrink(); }
EXPORT uint32_t mem_get_free_space() { return 1000; }

/* do nothing in the vendor library either */
EXPORT void mem_get_default_partition() {}
EXPORT void mem_set_user_flag(mem_handle *, int) {}
EXPORT void mem_abandon(mem_handle *) {}

/* ---- buffers without a handle ---- */

EXPORT void *mem_alloc_legacy_enc(uint32_t flags, uint32_t size)
{
    HwMemHandle *mem = size ? allocMem(size, 4096, flags ? flags : MEM_FLAG_NO_INIT) : NULL;
    if (!mem)
        return NULL;
    uint32_t phys, len;
    void *virt;
    mem->lock(&phys, &virt, &len);
    return virt;
}

EXPORT void *mem_alloc_legacy_ex(uint32_t flags)
{
    return mem_alloc_legacy_enc(flags, LEGACY_SIZE);
}

EXPORT void mem_free_legacy(void *virt)
{
    HwMemHandle *mem = poolFind(virt);
    if (!mem)
        return;
    mem->release();
    mem->release();
}

EXPORT uint32_t mem_get_legacy_size() { return LEGACY_SIZE; }

/* ---- bralloc, ordinary memory these days ---- */

EXPORT int bralloc_alloc(uint32_t size, int, int, void **mem)
{
    *mem = calloc(1, size);
    return *mem ? 0 : -1;
}

EXPORT int bralloc_free(void *mem)
{
    free(mem);
    return 0;
}

EXPORT int bralloc_lock(void *mem, int mode, int offset, int, void **virt)
{
    if (!mem)
        return -1;
    if (mode == 2) {    /* a device address, which it does not have */
        ALOGE("bralloc_lock: no device address");
        *virt = (void *)0xd0000000;
        return 0;
    }
    *virt = (char *)mem + offset;
    return 0;
}

EXPORT int bralloc_unlock(void *) { return 0; }

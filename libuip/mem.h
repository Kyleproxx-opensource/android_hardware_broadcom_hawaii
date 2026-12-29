/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Reference counted memory handles, used by the GL and codec libraries. Recovered from the
 * binary for interoperability.
 */
#ifndef LIBUIP_MEM_H
#define LIBUIP_MEM_H

#include "../gralloc/uip.h"

/* handle flags; 0 is ordinary memory that the hardware cannot see */
#define MEM_FLAG_DIRECT    (1u << 3)    /* not cached by the CPU */
#define MEM_FLAG_NO_INIT   (1u << 5)    /* contents may be anything */
#define MEM_FLAG_256M      (1u << 10)
#define MEM_FLAG_SECURE    (1u << 11)

typedef void (*mem_term_t)(void *virt, uint32_t size);

/* the layout is the vendor's */
struct mem_handle {
    void *reserved;
    uint32_t size;
    int align;
    uint32_t flags;
    const char *desc;
    mem_term_t term;            /* called before the memory goes away */
    HwMemHandle *mem;
    uint32_t phys;
    void *virt;
    const void *cookie;         /* gralloc handle of a mapping */
    int fd;
    volatile int32_t ref;
    volatile int32_t retain;
    volatile int32_t lock;
};
static_assert(sizeof(mem_handle) == 0x38, "mem_handle");

struct mem_ref {
    mem_handle *handle;
    uint32_t offset;
};

extern "C" {
extern mem_handle *MEM_ZERO_SIZE_HANDLE;
extern mem_handle *MEM_EMPTY_STRING_HANDLE;

int mem_init();
void mem_term();
int rtos_common_mem_init();

mem_handle *mem_alloc_ex(uint32_t size, int align, uint32_t flags, const char *desc);
mem_handle *mem_strdup_ex(const char *str, const char *desc);
mem_handle *mem_wrap(uint32_t virt, uint32_t size, int align, uint32_t flags, const char *desc);
int mem_resize_ex(mem_handle *h, uint32_t size);

void mem_acquire(mem_handle *h);
void mem_release(mem_handle *h);
int mem_retain(mem_handle *h);
void mem_unretain(mem_handle *h);
void mem_acquire_retain(mem_handle *h);
void mem_unretain_release_multiple(mem_ref *refs, uint32_t count);

void *mem_lock(mem_handle *h);
void mem_unlock(mem_handle *h);
/* device addresses of refs */
void mem_lock_multiple(uint32_t *phys, mem_ref *refs, uint32_t count);
void mem_unlock_multiple(mem_ref *refs, uint32_t count);

uint32_t mem_get_size(mem_handle *h);
int mem_get_align(mem_handle *h);
uint32_t mem_get_flags(mem_handle *h);
int mem_get_ref_count(mem_handle *h);
mem_term_t mem_get_term(mem_handle *h);
void mem_set_term(mem_handle *h, mem_term_t term);
void mem_set_user_flag(mem_handle *h, int flag);
void mem_abandon(mem_handle *h);
void mem_shrink();
uint32_t mem_get_free_space();
void mem_get_default_partition();

/* bare 128 KB buffers */
void *mem_alloc_legacy_ex(uint32_t flags);
void *mem_alloc_legacy_enc(uint32_t flags, uint32_t size);
void mem_free_legacy(void *virt);
uint32_t mem_get_legacy_size();

/* mm context that waits for pending work on imported buffers */
void mem_register_gl_interlock(mm_context *mm);
void mem_unregister_gl_interlock();

uint32_t rtos_hw_addr(const void *virt);
void *rtos_hw_unaddr(uint32_t phys);

int bralloc_alloc(uint32_t size, int, int, void **mem);
int bralloc_free(void *mem);
int bralloc_lock(void *mem, int mode, int offset, int size, void **virt);
int bralloc_unlock(void *mem);
}

#endif

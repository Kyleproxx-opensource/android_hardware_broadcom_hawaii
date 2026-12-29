/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIBUIP_POOL_H
#define LIBUIP_POOL_H

#include "../gralloc/uip.h"

/* pool flags; the low two bits are the cache mode */
#define POOL_WRITETHROUGH 0x000
#define POOL_WRITEBACK    0x001
#define POOL_UNCACHED     0x002     /* write combined */
#define POOL_ACP          0x003
#define POOL_HWWR         0x004     /* hardware may write past the end */
#define POOL_USER_MAP     0x010
#define POOL_256M         0x040     /* within reach of the GPU's 256 MB window */
#define POOL_FAST         0x080
#define POOL_SECURE       0x100

/* Suballocates device memory. align is a power of two, as its exponent (at most 12). */
HwMemHandle *poolAlloc(uint32_t size, uint32_t align, uint32_t flags);
/* gives blocks nobody uses back to the kernel */
void poolShrink();
void poolDump();
/* address translation inside the pool, false if the address is not in it */
bool poolPhys(const void *virt, uint32_t *phys);
bool poolVirt(uint32_t phys, void **virt);
/* the allocation that starts at virt, with a reference for the caller */
HwMemHandle *poolFind(const void *virt);

#endif

/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Buffers from the Broadcom flavoured /dev/ion (include/linux/broadcom/bcm_ion.h in the kernel).
 */
#define LOG_TAG "libuip-ion"

#include <errno.h>
#include <fcntl.h>
#include <linux/ion.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cutils/log.h>

#include "bcm_ion.h"
#include "../gralloc/uip.h"

/* The kernel's handles are pointers here, integers in bionic's header: same size on arm. */
static_assert(sizeof(ion_allocation_data) == 20, "ion_allocation_data");
static_assert(sizeof(ion_buffer) == 28, "ion_buffer");

#define PAGE_ROUND(x) (((x) + 0xfffu) & ~0xfffu)
#define MAX_ALIGN 12

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static int gFd = -1;
static ion_custom_config_data gConfig;

static int custom(int fd, unsigned cmd, void *arg)
{
    ion_custom_data data;
    data.cmd = cmd;
    data.arg = (unsigned long)arg;
    int ret = ioctl(fd, ION_IOC_CUSTOM, &data);
    if (ret)
        ALOGE("custom ioctl %u: %s", cmd, strerror(errno));
    return ret;
}

/* opened once and kept for the life of the process */
static int device()
{
    pthread_mutex_lock(&gLock);
    if (gFd < 0) {
        gFd = open("/dev/ion", O_RDONLY | O_CLOEXEC);
        if (gFd < 0) {
            ALOGE("/dev/ion: %s", strerror(errno));
        } else if (custom(gFd, ION_IOC_CUSTOM_GET_CONFIG, &gConfig)) {
            gConfig.version = 0x10000;
            gConfig.mask_secure = 0xf000;
            gConfig.mask_256M = 0x22d;
            gConfig.mask_fast = 0x608;
            gConfig.mask_hwwr = 0x608;
        }
    }
    int fd = gFd;
    pthread_mutex_unlock(&gLock);
    return fd;
}

static uint32_t heapMask(uint32_t flags)
{
    if (flags & ION_FLAG_SECURE)
        return gConfig.mask_secure;
    uint32_t mask = ~(gConfig.mask_secure | gConfig.mask_fast | gConfig.mask_hwwr) & 0xffff;
    if (flags & ION_FLAG_FAST_ALLOC)
        mask |= gConfig.mask_fast;
    if (flags & ION_FLAG_HWWR)
        mask |= gConfig.mask_hwwr;
    if (flags & ION_FLAG_256M)
        mask &= gConfig.mask_256M;
    return mask;
}

/* secure memory is out of reach for the CPU */
static bool cpuVisible(const ion_buffer *buf)
{
    return !((buf->flags & ION_FLAG_HEAP_SELECT) && (buf->flags & ION_FLAG_SECURE));
}

static ion_buffer *newBuffer(uint32_t size, uint32_t flags)
{
    ion_buffer *buf = (ion_buffer *)calloc(1, sizeof(*buf));
    if (buf) {
        buf->size = PAGE_ROUND(size);
        buf->flags = flags;
        buf->map_fd = -1;
    }
    return buf;
}

static void freeHandle(int fd, void *handle)
{
    ion_handle_data data;
    data.handle = (ion_user_handle_t)(uintptr_t)handle;
    if (ioctl(fd, ION_IOC_FREE, &data))
        ALOGE("free: %s", strerror(errno));
}

/* looks up the device address and maps the buffer; takes over buf */
static ion_buffer *finish(int fd, ion_buffer *buf)
{
    ion_custom_dma_map_data dma = { buf->handle, 0 };
    if (custom(fd, ION_IOC_CUSTOM_DMA_MAP, &dma) == 0 && dma.dma_addr != 0) {
        buf->phys = dma.dma_addr;
        if (!cpuVisible(buf))
            return buf;
        buf->map_fd = ion_share_buffer(buf);
        if (buf->map_fd >= 0) {
            void *p = mmap(NULL, buf->size, PROT_READ | PROT_WRITE, MAP_SHARED, buf->map_fd, 0);
            if (p != MAP_FAILED) {
                buf->virt = (uint8_t *)p;
                return buf;
            }
            ALOGE("mmap %u: %s", buf->size, strerror(errno));
            close(buf->map_fd);
        }
    }
    freeHandle(fd, buf->handle);
    free(buf);
    return NULL;
}

extern "C" ion_buffer *ion_alloc_buffer(uint32_t size, uint32_t align, uint32_t heap_mask,
                                        uint32_t flags)
{
    int fd = device();
    if (fd < 0 || size == 0)
        return NULL;
    if (flags & ION_FLAG_HEAP_SELECT)
        heap_mask = heapMask(flags);
    if ((int32_t)PAGE_ROUND(size) <= 0 || align > MAX_ALIGN || heap_mask == 0) {
        ALOGE("alloc: size %u align %u heaps 0x%x", size, align, heap_mask);
        return NULL;
    }

    ion_buffer *buf = newBuffer(size, flags);
    if (!buf)
        return NULL;
    ion_allocation_data data;
    memset(&data, 0, sizeof(data));
    data.len = buf->size;
    data.align = align;
    data.heap_id_mask = heap_mask;
    data.flags = flags;
    if (ioctl(fd, ION_IOC_ALLOC, &data) || !data.handle) {
        ALOGE("alloc %u, heaps 0x%x, flags 0x%x: %s", buf->size, heap_mask, flags,
              strerror(errno));
        free(buf);
        return NULL;
    }
    buf->handle = (void *)(uintptr_t)data.handle;
    return finish(fd, buf);
}

extern "C" ion_buffer *ion_import_buffer(int share_fd, uint32_t size)
{
    int fd = device();
    if (fd < 0 || share_fd < 0 || size == 0)
        return NULL;
    ion_buffer *buf = newBuffer(size, 0);
    if (!buf)
        return NULL;
    ion_fd_data data;
    data.handle = 0;
    data.fd = share_fd;
    if (ioctl(fd, ION_IOC_IMPORT, &data) || !data.handle) {
        ALOGE("import: %s", strerror(errno));
        free(buf);
        return NULL;
    }
    buf->handle = (void *)(uintptr_t)data.handle;
    return finish(fd, buf);
}

extern "C" void ion_free_buffer(ion_buffer *buf)
{
    int fd = device();
    if (fd < 0 || !buf)
        return;
    if (buf->virt)
        munmap(buf->virt, buf->size);
    if (buf->map_fd >= 0)
        close(buf->map_fd);
    freeHandle(fd, buf->handle);
    free(buf);
}

extern "C" int ion_share_buffer(ion_buffer *buf)
{
    int fd = device();
    if (fd < 0 || !buf)
        return -1;
    ion_fd_data data;
    data.handle = (ion_user_handle_t)(uintptr_t)buf->handle;
    data.fd = -1;
    if (ioctl(fd, ION_IOC_SHARE, &data) || data.fd < 0) {
        ALOGE("share: %s", strerror(errno));
        return -1;
    }
    return data.fd;
}

extern "C" void ion_unshare_buffer(int fd)
{
    if (fd >= 0)
        close(fd);
}

extern "C" int ion_buffer_update(void *handle)
{
    /* the argument is the handle itself, not a pointer to it */
    return custom(device(), ION_IOC_CUSTOM_UPDATE, handle) ? -1 : 0;
}

extern "C" int ion_get_buffer_update(void *handle, uint32_t *count)
{
    if (!count)
        return -1;
    ion_custom_update_count data = { handle, 0 };
    if (custom(device(), ION_IOC_CUSTOM_GET_UPDATE_COUNT, &data))
        return -1;
    *count = data.count;
    return 0;
}

extern "C" int ion_invalidate_cache(void *handle, uint32_t offset, uint32_t size)
{
    ion_custom_region_data data = { handle, offset, size };
    return custom(device(), ION_IOC_CUSTOM_CACHE_INVALIDATE, &data) ? -1 : 0;
}

extern "C" int ion_clean_cache(void *handle, uint32_t offset, uint32_t size)
{
    ion_custom_region_data data = { handle, offset, size };
    return custom(device(), ION_IOC_CUSTOM_CACHE_CLEAN, &data) ? -1 : 0;
}

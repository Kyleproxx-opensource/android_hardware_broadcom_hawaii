/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Interface of Broadcom's libuip.so, as far as the open source HALs need it. Recovered from
 * the binary for interoperability. Vtable order is ABI: do not reorder.
 * slotN() entries are never called from here and only keep the layout.
 */
#ifndef HAWAII_UIP_H
#define HAWAII_UIP_H

#include <stdint.h>
#include <sys/types.h>

/* include/linux/broadcom/bcm_ion.h */
#define ION_FLAG_HEAP_SELECT  (1u << 31)
#define ION_FLAG_256M         (1u << 29)
#define ION_FLAG_USER_MAP     (1u << 24)
#define ION_FLAG_HWWR         (1u << 20)
#define ION_FLAG_WRITETHROUGH (1u << 17)
#define ION_FLAG_WRITECOMBINE (1u << 16)

struct ion_buffer {
    void *handle;       /* struct ion_handle cookie from /dev/ion */
    uint32_t size;      /* page aligned */
    int map_fd;
    uint8_t *virt;
    uint32_t phys;      /* device address (ION_IOC_CUSTOM_DMA_MAP) */
    uint32_t reserved;
    uint32_t flags;
};

typedef struct mm_context mm_context;
typedef void (*mm_callback)(void *cookie, uint32_t a, uint32_t b, void *data);

extern "C" {
ion_buffer *ion_alloc_buffer(uint32_t size, uint32_t align, uint32_t heap_mask, uint32_t flags);
void ion_free_buffer(ion_buffer *buf);
int ion_share_buffer(ion_buffer *buf);
void ion_unshare_buffer(int fd);
ion_buffer *ion_import_buffer(int fd, uint32_t size);
int ion_buffer_update(void *handle);
int ion_get_buffer_update(void *handle, uint32_t *count);
int ion_invalidate_cache(void *handle, uint32_t offset, uint32_t size);
int ion_clean_cache(void *handle, uint32_t offset, uint32_t size);

mm_context *mm_open(uint32_t device, mm_callback cb, void *cookie);
mm_context *mm_create(int fd, mm_callback cb, void *cookie);
void mm_close(mm_context *mm);
int mm_get_fd(mm_context *mm);
void mm_sync(mm_context *mm);
/* queues a job on mm; "after" is waited for first, "before" waits for mm */
ssize_t mm_write(mm_context *mm, mm_context *after, mm_context *before,
                 uint32_t id, uint32_t type, uint32_t size, void *data);

/* process wide phys/virt table used by the GL and codec libraries */
void rtos_add_mapping(uint32_t phys, void *virt, uint32_t size, const void *cookie, int fd);
void rtos_remove_mapping(uint32_t phys, void *virt, uint32_t size);
}

class HwMemHandle {
public:
    virtual ~HwMemHandle() {}                                           /* 0, 1 */
    virtual int acquire() = 0;
    virtual int release() = 0;
    virtual int lock(uint32_t *phys, void **virt, uint32_t *size) = 0;
    virtual int unlock() = 0;
    virtual int refCount() = 0;
    virtual void slot7() = 0;
    virtual void slot8() = 0;
    virtual int slot9() = 0;
    virtual int slot10() = 0;
    virtual void destroy() = 0;
    virtual void doLock(uint32_t *phys, void **virt, uint32_t *size) = 0;
    virtual void doUnlock() = 0;
    virtual void slot14() = 0;
    virtual void slot15() = 0;
};

class HwImgBuf {
public:
    /* Allocates uncached memory unless all arguments are 0. The kernel zeroes it through the cache
     * and leaves that in L2, where uncached reads still find it: not for the CPU to read. */
    static HwImgBuf *create(unsigned width, unsigned height, unsigned format, unsigned layout,
                            unsigned arg);
    virtual ~HwImgBuf();                                                /* 0, 1 */
    virtual int copyFrom(HwImgBuf *other) = 0;
    virtual int setMemHandle(HwMemHandle *mem) = 0;
    /* borrowed, do not release */
    virtual int getMemHandle(HwMemHandle **mem) = 0;
    virtual int setGeometry(uint32_t width, uint32_t height) = 0;
    virtual int getGeometry(uint32_t *width, uint32_t *height) = 0;
    virtual int setFormat(uint32_t format, uint32_t layout, uint32_t arg) = 0;
    virtual int getFormat(uint32_t *format, uint32_t *layout, uint32_t *arg) = 0;
    virtual int setCropRect(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom) = 0;
    virtual int setCrop(uint32_t width, uint32_t height) = 0;
    virtual int getCropRect(uint32_t *left, uint32_t *top, uint32_t *right, uint32_t *bottom) = 0;
    virtual int dump(uint32_t level) { return 0; }
};

class HwImgOp {
public:
    static HwImgOp *create();
    virtual ~HwImgOp();                                                 /* 0, 1 */
    virtual int setRect(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom) = 0;
    virtual int getRect(uint32_t *left, uint32_t *top, uint32_t *right, uint32_t *bottom) { return 1; }
    virtual int setTransform(uint32_t transform) = 0;                   /* HAL_TRANSFORM_* */
    virtual int getTransform(uint32_t *transform) { return 1; }
    virtual int dump(uint32_t level) { return 0; }
    virtual int copyFrom(HwImgOp *other) { return 1; }
};

class HwComposer {
public:
    virtual ~HwComposer();                                              /* 0, 1 */
    virtual int barrier() const = 0;                                    /* waits for all jobs */
    /* composition: begin(target), draw(layer) ..., end() */
    virtual int begin(HwImgBuf *dst, uint32_t arg) = 0;
    virtual int draw(HwImgBuf *src, HwImgOp *op) = 0;
    virtual int end(uint32_t sync) = 0;
    virtual int imgProcess(HwImgBuf *src, HwImgBuf *dst, HwImgOp *op, uint32_t arg) = 0;
    virtual mm_context *getInterlock() = 0;
    virtual int setName(const char *name) { return 0; }
    virtual int dump(uint32_t level) { return 0; }
};

HwComposer *getARMComposer();     /* software, copies between YUV 4:2:0 layouts */
HwComposer *getISPComposer();
HwComposer *getV3DComposer();
HwComposer *getGHWComposer();     /* picks ISP and/or V3D, output is YUV 4:2:0 only */

#endif

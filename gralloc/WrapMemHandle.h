/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_WRAP_MEM_HANDLE_H
#define HAWAII_WRAP_MEM_HANDLE_H

#include <cutils/atomic.h>
#include "uip.h"

/* Plain phys/virt/size triple handed to the composer. */
class WrapMemHandle : public HwMemHandle {
public:
    WrapMemHandle(uint32_t phys, void *virt, uint32_t size)
        : mRef(1), mLocked(0), mPhys(phys), mVirt(virt), mSize(size) {}
    int acquire() { android_atomic_inc(&mRef); return 0; }
    int release() { if (android_atomic_dec(&mRef) == 1) destroy(); return 0; }
    int lock(uint32_t *phys, void **virt, uint32_t *size) {
        mLocked++;
        doLock(phys, virt, size);
        return 0;
    }
    int unlock() { mLocked--; doUnlock(); return 0; }
    int refCount() { return mRef; }
    void slot7() { slot15(); }
    void slot8() { slot14(); }
    int slot9() { return 0; }
    int slot10() { return 0; }
    void destroy() { delete this; }
    void doLock(uint32_t *phys, void **virt, uint32_t *size) {
        *phys = mPhys;
        *virt = mVirt;
        *size = mSize;
    }
    void doUnlock() {}
    void slot14() {}
    void slot15() {}

private:
    volatile int32_t mRef;
    int32_t mLocked;
    uint32_t mPhys;
    void *mVirt;
    uint32_t mSize;
};

#endif

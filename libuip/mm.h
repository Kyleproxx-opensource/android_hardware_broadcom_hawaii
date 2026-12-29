/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIBUIP_MM_H
#define LIBUIP_MM_H

#include "../gralloc/uip.h"

enum { MM_INTERLOCK, MM_V3D, MM_ISP, MM_H264, MM_ISP2 };

/* MM_VERSION_INFO_T in the kernel's include/linux/broadcom/mm_fw_usr_ifc.h */
struct mm_version_info {
    int size;
    void *data;         /* differs by device */
};

extern "C" {
int mm_get_version_info(mm_context *mm, mm_version_info *info);
int mm_device_lock(mm_context *mm, uint32_t arg);
int mm_device_unlock(mm_context *mm, uint32_t arg);
}

#endif

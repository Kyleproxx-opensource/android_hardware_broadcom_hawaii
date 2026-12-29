/*
 * Userspace view of the kernel's include/linux/broadcom/bcm_ion.h
 */
#ifndef LIBUIP_BCM_ION_H
#define LIBUIP_BCM_ION_H

#define ION_FLAG_SECURE       (1u << 30)
#define ION_FLAG_FAST_ALLOC   (1u << 28)
#define ION_FLAG_ACP          (1u << 19)
#define ION_FLAG_WRITEBACK    (1u << 18)

struct ion_custom_dma_map_data {
    void *handle;
    unsigned int dma_addr;
};

struct ion_custom_update_count {
    void *handle;
    unsigned int count;
};

struct ion_custom_region_data {
    void *handle;
    unsigned int offset;
    unsigned int len;
};

struct ion_custom_config_data {
    unsigned int version;
    unsigned int mask_secure;
    unsigned int mask_256M;
    unsigned int mask_fast;
    unsigned int mask_hwwr;
    unsigned int reserved[3];
};

#define ION_IOC_CUSTOM_DMA_MAP          1
#define ION_IOC_CUSTOM_UPDATE           5
#define ION_IOC_CUSTOM_GET_UPDATE_COUNT 6
#define ION_IOC_CUSTOM_CACHE_CLEAN      7
#define ION_IOC_CUSTOM_CACHE_INVALIDATE 8
#define ION_IOC_CUSTOM_GET_CONFIG       9

#endif

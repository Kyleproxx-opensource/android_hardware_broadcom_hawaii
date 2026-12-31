/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Open source hwcomposer (HWC 1.2) for Broadcom hawaii.
 *
 * There are no overlay planes: "overlay" layers are blended by the V3D into
 * the framebuffer, which saves SurfaceFlinger the GLES composition.
 */
#define LOG_TAG "hawaii.hwcomposer"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <cutils/log.h>
#include <cutils/properties.h>
#include <hardware/hwcomposer.h>
#include <sync/sync.h>

#include "WrapMemHandle.h"
#include "gralloc_priv.h"

/* drivers/video/broadcom/kona_fb.c */
#define KONA_IOCTL_GET_FB_IOVA _IOR('F', 0x81, uint32_t)

#define NUM_BUFFERS 2

static_assert(sizeof(hwc_layer_1_t) == 0x60, "HWC 1.x ABI");

struct Framebuffer {
    int fd;
    struct fb_var_screeninfo var;
    uint8_t *base;
    float xdpi, ydpi, fps;
    bool rotated;               /* panel mounted upside down */
    HwImgBuf *buffers[NUM_BUFFERS];
    int next;
};

struct hwc_context_t {
    hwc_composer_device_1_t device;
    const hwc_procs_t *procs;
    Framebuffer fb;
    const private_module_t *gralloc;
    HwComposer *composer;
    int32_t compositionType[HWC_NUM_DISPLAY_TYPES + 1];

    pthread_t vsyncThread;
    pthread_mutex_t lock;
    volatile bool running;
    volatile bool vsyncEnabled;

    /* virtual displays mirror the primary one into this buffer */
    private_handle_t *volatile virtualBuffer;
    volatile bool virtualActive;
};

static hwc_context_t *gContext;

/* ---- framebuffer ---- */

static int fbError(const char *what) {
    int err = errno;
    ALOGE("%s failed: %s", what, strerror(err));
    return err ? -err : -EINVAL;
}

static uint32_t fbFormat(const fb_var_screeninfo &v) {
    if (v.bits_per_pixel == 16)
        return 5;               /* RGB565 */
    if (v.bits_per_pixel == 32 && v.green.offset == 8) {
        if (v.red.offset == 0 && v.blue.offset == 16)
            return 1;           /* RGBA8888 */
        if (v.red.offset == 16 && v.blue.offset == 0)
            return 2;           /* BGRA8888 */
    }
    ALOGE("unknown framebuffer format, %u bpp", v.bits_per_pixel);
    return 1;
}

static void fbClose(Framebuffer *fb) {
    if (fb->fd >= 0)
        close(fb->fd);
    fb->fd = -1;
}

static int fbInit(Framebuffer *fb) {
    struct fb_fix_screeninfo fix;
    fb_var_screeninfo &v = fb->var;

    fb->fd = open("/dev/graphics/fb0", O_RDWR);
    if (fb->fd < 0)
        fb->fd = open("/dev/fb0", O_RDWR);
    if (fb->fd < 0)
        return fbError("open framebuffer");
    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &fix) < 0)
        return fbError("FBIOGET_FSCREENINFO");
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &v) < 0)
        return fbError("FBIOGET_VSCREENINFO");
    if (fix.smem_len == 0) {
        ALOGE("framebuffer has no memory");
        return -EINVAL;
    }

    memset(v.reserved, 0, sizeof(v.reserved));
    v.xoffset = 0;
    v.yoffset = 0;
    v.activate = FB_ACTIVATE_NOW;
    v.yres_virtual = v.yres * NUM_BUFFERS;
    if (ioctl(fb->fd, FBIOPUT_VSCREENINFO, &v) < 0)
        return fbError("FBIOPUT_VSCREENINFO");
    if (v.yres_virtual < v.yres * NUM_BUFFERS) {
        ALOGE("no room for double buffering");
        return -EINVAL;
    }
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &v) < 0)
        return fbError("FBIOGET_VSCREENINFO");

    fb->fps = 60.0f;
    uint64_t period = uint64_t(v.upper_margin + v.lower_margin + v.yres)
            * (v.left_margin + v.right_margin + v.xres) * v.pixclock;
    if (period)
        fb->fps = float(int(1000000000000ULL / period));

    fb->xdpi = fb->ydpi = 160.0f;
    if (int(v.width) > 0 && int(v.height) > 0) {
        fb->xdpi = v.xres * 1000 * 25.4f / v.width;
        fb->ydpi = v.yres * 1000 * 25.4f / v.height;
    }
    fb->rotated = v.rotate == 180;
    const uint32_t format = fbFormat(v);
    ALOGI("%ux%u, %u bpp, format %u, %.0f fps", v.xres, v.yres, v.bits_per_pixel, format, fb->fps);

    void *base = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (base == MAP_FAILED)
        return fbError("mmap framebuffer");
    fb->base = (uint8_t *)base;

    uint32_t phys = 0;
    if (ioctl(fb->fd, KONA_IOCTL_GET_FB_IOVA, &phys) < 0 || phys == 0) {
        ALOGI("no framebuffer iova, using the physical address");
        phys = fix.smem_start;
    }
    memset(base, 0, fix.smem_len);
    /* lets the composer translate framebuffer addresses */
    rtos_add_mapping(phys, base, fix.smem_len, NULL, -1);

    const uint32_t size = ((v.xres * v.yres * v.bits_per_pixel / 8) + 4095) & ~4095u;
    for (int i = 0; i < NUM_BUFFERS; i++) {
        HwMemHandle *mem = new WrapMemHandle(phys + i * size, fb->base + i * size, size);
        HwImgBuf *buf = HwImgBuf::create(0, 0, 0, 0, 0);
        buf->setMemHandle(mem);
        buf->setGeometry(v.xres, v.yres);
        buf->setFormat(format, 1, 3);
        mem->release();
        fb->buffers[i] = buf;
    }
    return 0;
}

static void fbPost(Framebuffer *fb, int index) {
    fb->var.activate = FB_ACTIVATE_VBL;
    fb->var.yoffset = fb->var.yres * index;
    if (ioctl(fb->fd, FBIOPUT_VSCREENINFO, &fb->var) < 0)
        ALOGE("FBIOPUT_VSCREENINFO failed: %s", strerror(errno));
}

/* ---- composition ---- */

static int hwc_prepare(hwc_composer_device_1_t *dev, size_t numDisplays,
        hwc_display_contents_1_t **displays) {
    hwc_context_t *ctx = (hwc_context_t *)dev;
    for (size_t i = 0; displays && i < numDisplays; i++) {
        hwc_display_contents_1_t *list = displays[i];
        if (!list || !(list->flags & HWC_GEOMETRY_CHANGED))
            continue;

        /* all or nothing: a single layer we can't do means GLES does them all */
        int32_t type = HWC_OVERLAY;
        for (size_t j = 0; j < list->numHwLayers; j++) {
            const hwc_layer_1_t &l = list->hwLayers[j];
            if (l.compositionType != HWC_FRAMEBUFFER_TARGET && (l.flags & HWC_SKIP_LAYER))
                type = HWC_FRAMEBUFFER;
        }
        if (i < sizeof(ctx->compositionType) / sizeof(ctx->compositionType[0]))
            ctx->compositionType[i] = type;

        for (size_t j = 0; j < list->numHwLayers; j++) {
            hwc_layer_1_t &l = list->hwLayers[j];
            if (l.compositionType != HWC_FRAMEBUFFER_TARGET)
                l.compositionType = type;
            /* protected buffers must never reach GLES */
            if (l.handle && (((const private_handle_t *)l.handle)->usage & GRALLOC_USAGE_PROTECTED))
                l.compositionType = HWC_OVERLAY;
        }
    }
    return 0;
}

static uint32_t layerTransform(const hwc_context_t *ctx, const hwc_layer_1_t &l) {
    uint32_t t = l.transform & (HAL_TRANSFORM_FLIP_H | HAL_TRANSFORM_FLIP_V | HAL_TRANSFORM_ROT_90);
    if (ctx->fb.rotated)
        t ^= HAL_TRANSFORM_ROT_180;
    return t;
}

static uint32_t clampLow(int v) {
    return v < 0 ? 0 : v;
}

static void drawLayer(hwc_context_t *ctx, hwc_layer_1_t &l, HwImgBuf *buf, HwImgOp *op) {
    uint32_t singleImage;
    ctx->gralloc->setupImgBuf((private_handle_t *)l.handle, ctx->composer->getInterlock(), &buf,
            &singleImage);

    uint32_t x, y, width, height;
    buf->getCropRect(&x, &y, &width, &height);
    const hwc_rect_t &c = l.sourceCropi;
    uint32_t left = clampLow(c.left), top = clampLow(c.top);
    /* unsigned on purpose, bogus negative values select the whole buffer */
    uint32_t right = uint32_t(c.right) < width ? c.right : width;
    uint32_t bottom = uint32_t(c.bottom) < height ? c.bottom : height;
    buf->setCropRect(left, top, right, bottom);

    hwc_rect_t d = l.displayFrame;
    if (ctx->fb.rotated) {
        const int w = ctx->fb.var.xres, h = ctx->fb.var.yres;
        const hwc_rect_t r = { w - d.right, h - d.bottom, w - d.left, h - d.top };
        d = r;
    }
    op->setRect(d.left, d.top, d.right, d.bottom);
    op->setTransform(layerTransform(ctx, l));
    ctx->composer->draw(buf, op);
    buf->setMemHandle(NULL);
}

static void waitAcquireFence(hwc_layer_1_t &l) {
    if (l.acquireFenceFd >= 0) {
        sync_wait(l.acquireFenceFd, 3000);
        close(l.acquireFenceFd);
        l.acquireFenceFd = -1;
    }
}

static void composePrimary(hwc_context_t *ctx, hwc_display_contents_1_t *list, HwImgBuf *buf,
        HwImgOp *op, HwImgBuf *target) {
    Framebuffer *fb = &ctx->fb;
    const int index = fb->next;
    fb->next = (index + 1) % NUM_BUFFERS;

    target->copyFrom(fb->buffers[index]);
    ctx->composer->begin(target, 1);
    /* the last layer is the GLES target, unused if we composed everything */
    int count = list->numHwLayers;
    if (ctx->compositionType[HWC_DISPLAY_PRIMARY] == HWC_OVERLAY)
        count--;
    for (int i = 0; i < count; i++) {
        hwc_layer_1_t &l = list->hwLayers[i];
        if (l.compositionType != HWC_FRAMEBUFFER && l.handle)
            drawLayer(ctx, l, buf, op);
    }
    ctx->composer->end(1);
    fbPost(fb, index);
}

/* Copies the composed primary display to the virtual one.
 * Returns false if there was nothing to do. */
static bool composeVirtual(hwc_context_t *ctx, hwc_display_contents_1_t *list,
        private_handle_t *handle, HwImgBuf *buf, HwImgOp *op, HwImgBuf *source,
        uint32_t transform) {
    uint32_t unused, bufWidth, bufHeight, width, height;
    ctx->gralloc->setupImgBuf(handle, NULL, &buf, &unused);
    buf->getGeometry(&bufWidth, &bufHeight);
    buf->getCropRect(&unused, &unused, &width, &height);

    /* bounding box of all layers; starts out empty */
    hwc_rect_t box = { int(width), int(width), 0, 0 };
    for (int i = 0; i < int(list->numHwLayers) - 1; i++) {
        hwc_layer_1_t &l = list->hwLayers[i];
        if (l.compositionType == HWC_FRAMEBUFFER || !l.handle)
            continue;
        hwc_rect_t &d = l.displayFrame;
        if (d.left < 0) d.left = 0;
        if (d.top < 0) d.top = 0;
        if (uint32_t(d.right) > width) d.right = width;
        if (uint32_t(d.bottom) > height) d.bottom = height;
        if (d.left < box.left) box.left = d.left;
        if (d.top < box.top) box.top = d.top;
        if (d.right > box.right) box.right = d.right;
        if (d.bottom > box.bottom) box.bottom = d.bottom;
    }
    if (box.left == int(bufWidth) && box.top == box.left && box.right == 0 && box.bottom == 0)
        return false;

    ctx->composer->begin(buf, 1);
    buf->setMemHandle(NULL);
    buf->copyFrom(source);
    op->setRect(box.left, box.top, box.right, box.bottom);
    if (transform != HAL_TRANSFORM_ROT_90 && transform != HAL_TRANSFORM_ROT_270)
        transform = HAL_TRANSFORM_ROT_180;
    op->setTransform(transform);
    ctx->composer->draw(buf, op);
    buf->setMemHandle(NULL);
    ctx->composer->end(0);
    ctx->gralloc->bufferWritten(handle, ctx->composer->getInterlock());
    eglSwapBuffers((EGLDisplay)list->dpy, (EGLSurface)list->sur);
    return true;
}

static int hwc_set(hwc_composer_device_1_t *dev, size_t numDisplays,
        hwc_display_contents_1_t **displays) {
    /* orientation of the last primary frame, needed to mirror it */
    static uint32_t sTransform;

    if (!dev || !displays)
        return 0;
    hwc_context_t *ctx = (hwc_context_t *)dev;

    for (size_t i = 0; i < numDisplays; i++)
        for (size_t j = 0; displays[i] && j < displays[i]->numHwLayers; j++)
            waitAcquireFence(displays[i]->hwLayers[j]);

    HwImgBuf *buf = HwImgBuf::create(0, 0, 0, 0, 0);
    HwImgOp *op = HwImgOp::create();
    HwImgBuf *target = HwImgBuf::create(0, 0, 0, 0, 0);

    if (numDisplays > 0 && displays[0]) {
        composePrimary(ctx, displays[0], buf, op, target);
        int count = displays[0]->numHwLayers
                - (ctx->compositionType[HWC_DISPLAY_PRIMARY] == HWC_OVERLAY);
        for (int i = 0; i < count; i++) {
            const hwc_layer_1_t &l = displays[0]->hwLayers[i];
            if (l.compositionType != HWC_FRAMEBUFFER && l.handle)
                sTransform = displays[0]->hwLayers[0].transform;
        }
    }
    for (size_t i = HWC_DISPLAY_VIRTUAL; i < numDisplays; i++) {
        private_handle_t *handle = ctx->virtualBuffer;
        ctx->virtualActive = displays[i] && handle;
        if (ctx->virtualActive
                && !composeVirtual(ctx, displays[i], handle, buf, op, target, sTransform))
            break;
    }

    delete buf;
    delete op;
    delete target;
    return 0;
}

/* ---- vsync ---- */

static void *vsyncLoop(void *arg) {
    hwc_context_t *ctx = (hwc_context_t *)arg;
    unsigned count = 0;
    do {
        /* the kernel completes the read at the next vsync */
        if (read(ctx->fb.fd, NULL, 0) < 0)
            usleep(16667);
        count++;

        char value[PROPERTY_VALUE_MAX];
        property_get("pwr.powersave_fps", value, "0");
        const bool fullRate = !ctx->virtualActive && atoi(value) == 0;

        const hwc_procs_t *procs = ctx->procs;
        if (ctx->vsyncEnabled && procs && procs->vsync && (fullRate || (count & 1))) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            procs->vsync(procs, HWC_DISPLAY_PRIMARY, now.tv_sec * 1000000000LL + now.tv_nsec);
        }
    } while (ctx->running);
    return NULL;
}

static int hwc_eventControl(hwc_composer_device_1_t *dev, int, int event, int enabled) {
    hwc_context_t *ctx = (hwc_context_t *)dev;
    if (event != HWC_EVENT_VSYNC)
        return -EINVAL;
    pthread_mutex_lock(&ctx->lock);
    ctx->vsyncEnabled = enabled != 0;
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

/* ---- queries ---- */

static int hwc_blank(hwc_composer_device_1_t *dev, int disp, int blank) {
    const Framebuffer &fb = ((hwc_context_t *)dev)->fb;
    if (disp != HWC_DISPLAY_PRIMARY)
        return -ENODEV;
    /* The driver switches the panel on here, and off when Android goes to sleep. */
    if (ioctl(fb.fd, FBIOBLANK, blank ? FB_BLANK_POWERDOWN : FB_BLANK_UNBLANK) < 0) {
        ALOGE("cannot %s the display: %s", blank ? "blank" : "unblank", strerror(errno));
        return -errno;
    }
    return 0;
}

static int hwc_query(hwc_composer_device_1_t *dev, int what, int *value) {
    const Framebuffer &fb = ((hwc_context_t *)dev)->fb;
    switch (what) {
    case HWC_DISPLAY_VSYNC_PERIOD: *value = int(1000000000.0f / fb.fps); return 0;
    case HWC_DISPLAY_WIDTH:        *value = fb.var.xres; return 0;
    case HWC_DISPLAY_HEIGHT:       *value = fb.var.yres; return 0;
    case HWC_DISPLAY_DPI_X:        *value = int(fb.xdpi); return 0;
    case HWC_DISPLAY_DPI_Y:        *value = int(fb.ydpi); return 0;
    }
    return -1;
}

static void hwc_registerProcs(hwc_composer_device_1_t *dev, hwc_procs_t const *procs) {
    ((hwc_context_t *)dev)->procs = procs;
}

static int hwc_getDisplayConfigs(hwc_composer_device_1_t *, int disp, uint32_t *configs,
        size_t *numConfigs) {
    if (disp != HWC_DISPLAY_PRIMARY)
        return -ENODEV;
    if (configs && numConfigs && *numConfigs) {
        configs[0] = 1;
        *numConfigs = 1;
    }
    return 0;
}

static int hwc_getDisplayAttributes(hwc_composer_device_1_t *dev, int disp, uint32_t,
        const uint32_t *attributes, int32_t *values) {
    if (disp != HWC_DISPLAY_PRIMARY)
        return -ENODEV;
    for (; *attributes != HWC_DISPLAY_NO_ATTRIBUTE; attributes++, values++)
        hwc_query(dev, *attributes, values);
    return 0;
}

/* ---- module ---- */

static int hwc_close(hw_device_t *dev) {
    hwc_context_t *ctx = (hwc_context_t *)dev;
    if (ctx) {
        ctx->running = false;
        pthread_join(ctx->vsyncThread, NULL);
        if (gContext == ctx)
            gContext = NULL;
        fbClose(&ctx->fb);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
    }
    return 0;
}

static int hwc_open(const hw_module_t *module, const char *name, hw_device_t **device) {
    if (strcmp(name, HWC_HARDWARE_COMPOSER))
        return -EINVAL;

    const hw_module_t *gralloc;
    if (hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &gralloc)) {
        ALOGE("no gralloc module");
        return -EINVAL;
    }
    hwc_context_t *ctx = (hwc_context_t *)calloc(1, sizeof(*ctx));
    if (!ctx)
        return -ENOMEM;
    ctx->gralloc = (const private_module_t *)gralloc;
    ctx->fb.fd = -1;
    if (fbInit(&ctx->fb) || !(ctx->composer = getV3DComposer())) {
        fbClose(&ctx->fb);
        free(ctx);
        return -EINVAL;
    }

    hwc_composer_device_1_t &d = ctx->device;
    d.common.tag = HARDWARE_DEVICE_TAG;
    d.common.version = HWC_DEVICE_API_VERSION_1_2;
    d.common.module = const_cast<hw_module_t *>(module);
    d.common.close = hwc_close;
    d.prepare = hwc_prepare;
    d.set = hwc_set;
    d.eventControl = hwc_eventControl;
    d.blank = hwc_blank;
    d.query = hwc_query;
    d.registerProcs = hwc_registerProcs;
    d.getDisplayConfigs = hwc_getDisplayConfigs;
    d.getDisplayAttributes = hwc_getDisplayAttributes;

    pthread_mutex_init(&ctx->lock, NULL);
    ctx->running = true;
    if (pthread_create(&ctx->vsyncThread, NULL, vsyncLoop, ctx)) {
        fbClose(&ctx->fb);
        free(ctx);
        return -EINVAL;
    }
    gContext = ctx;
    *device = &d.common;
    return 0;
}

/* Called by the GLES blob with the buffer it renders a virtual display into. */
static void setVirtualBuffer(private_handle_t *handle) {
    if (handle && gContext)
        gContext->virtualBuffer = handle;
}

static struct hw_module_methods_t hwc_methods = {
    .open = hwc_open,
};

struct hwc_private_module_t {
    hwc_module_t base;
    void (*setVirtualBuffer)(private_handle_t *handle);
};
static_assert(offsetof(hwc_private_module_t, setVirtualBuffer) == 0x80, "module ABI");

extern "C" { extern hwc_private_module_t HAL_MODULE_INFO_SYM; }

hwc_private_module_t HAL_MODULE_INFO_SYM = {
    .base = {
        .common = {
            .tag = HARDWARE_MODULE_TAG,
            .version_major = 1,
            .version_minor = 2,
            .id = HWC_HARDWARE_MODULE_ID,
            .name = "Hawaii hwcomposer module",
            .author = "The LineageOS Project",
            .methods = &hwc_methods,
        },
    },
    .setVirtualBuffer = setVirtualBuffer,
};

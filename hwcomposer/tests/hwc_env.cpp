/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * LD_PRELOADed fake framebuffer, gralloc module and vsync source.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <EGL/egl.h>
#include "../../gralloc/gralloc_priv.h"

#define EX extern "C" __attribute__((visibility("default")))
#define FBFD 77

static int cfg;
static struct fb_var_screeninfo var;
static struct fb_fix_screeninfo fix;
static sem_t tick, idle;
static char powersave[8] = "0";

EX void env_config(int c) {
    cfg = c; sem_init(&tick, 0, 0); sem_init(&idle, 0, 0);
    memset(&var, 0, sizeof(var)); memset(&fix, 0, sizeof(fix));
    var.xres = var.xres_virtual = 480; var.yres = var.yres_virtual = 800; var.bits_per_pixel = 32;
    var.red.offset = 0; var.green.offset = 8; var.blue.offset = 16;
    var.width = 52; var.height = 87; var.pixclock = 34000;
    var.left_margin = 20; var.right_margin = 21; var.upper_margin = 10; var.lower_margin = 11;
    fix.smem_start = 0x81000000; fix.smem_len = 480 * 800 * 4 * 2;
    switch (c) {
    case 1: var.red.offset = 16; var.blue.offset = 0; break;
    case 2: var.bits_per_pixel = 16; break;
    case 3: var.rotate = 180; break;
    case 4: var.pixclock = 0; var.width = var.height = 0; break;
    case 6: fix.smem_len = 0; break;
    case 8: var.red.offset = 24; break;
    }
}
EX void env_powersave(int v) { snprintf(powersave, sizeof(powersave), "%d", v); }
EX void env_wait_idle() { while (sem_wait(&idle)) {} }
static volatile bool closing;
EX void env_closing() { closing = true; sem_post(&tick); }
EX void env_tick() { sem_post(&tick); }

EX int open(const char *p, int flags, ...) {
    if (strstr(p, "/fb0") || strstr(p, "/fb")) {
        printf("open %s %x\n", p, flags & O_ACCMODE);
        if (cfg == 7) { errno = ENOENT; return -1; }
        return FBFD;
    }
    va_list ap; va_start(ap, flags); int mode = va_arg(ap, int); va_end(ap);
    return syscall(__NR_openat, AT_FDCWD, p, flags, mode);
}
EX int ioctl(int fd, int req, ...) {
    va_list ap; va_start(ap, req); void *a = va_arg(ap, void *); va_end(ap);
    if (fd != FBFD) return syscall(__NR_ioctl, fd, req, a);
    switch ((unsigned)req) {
    case FBIOGET_FSCREENINFO: memcpy(a, &fix, sizeof(fix)); return 0;
    case FBIOGET_VSCREENINFO: memcpy(a, &var, sizeof(var)); return 0;
    case FBIOPUT_VSCREENINFO: {
        memcpy(&var, a, sizeof(var));
        printf("PUT yoff=%u xoff=%u yv=%u act=%x %ux%u\n", var.yoffset, var.xoffset, var.yres_virtual,
                var.activate, var.xres, var.yres);
        return 0; }
    case 0x80044681:
        if (cfg == 5) { errno = ENOTTY; return -1; }
        *(uint32_t *)a = 0x82000000; return 0;
    }
    printf("ioctl? %x\n", req); return -1;
}
EX void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (fd == FBFD) {
        printf("mmap fb %zx %x %x\n", len, prot, flags);
        void *p = mmap64((void *)0x60000000, len, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        memset(p, 0xAA, len); return p;
    }
    return mmap64(addr, len, prot, flags, fd, off);
}
EX int close(int fd) { return fd == FBFD ? 0 : syscall(__NR_close, fd); }
EX ssize_t read(int fd, void *b, size_t n) {
    if (fd != FBFD) return syscall(__NR_read, fd, b, n);
    if (closing) return 0;
    sem_post(&idle);
    while (sem_wait(&tick)) {}
    return 0;
}
EX int property_get(const char *k, char *v, const char *d) {
    if (!strcmp(k, "pwr.powersave_fps")) strcpy(v, powersave); else strcpy(v, d ? d : "");
    return strlen(v);
}
EX int property_set(const char *, const char *) { return 0; }
EX EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) { printf("swap %p %p\n", d, s); return 1; }

extern "C" const char *mock_nm(const void *p) __attribute__((weak));
static const char *(*nm)(const void *);
EX void env_nm(const char *(*f)(const void *)) { nm = f; }
static void setup(private_handle_t *h, mm_context *w, HwImgBuf **img, uint32_t *single) {
    printf("setupImgBuf %x", h->reserved0[0]); printf(" %s", nm(w)); printf(" %s\n", nm(*img));
    HwMemHandle *none = NULL;
    (*img)->setMemHandle(none);
    (*img)->setGeometry(h->rgb_stride, h->rgb_vstride);
    (*img)->setCrop(h->width, h->height);
    *single = h->usage & USAGE_SINGLE_IMAGE;
}
static void written(private_handle_t *h, mm_context *w) { printf("bufferWritten %x", h->reserved0[0]); printf(" %s\n", nm(w)); }
static private_module_t gr;
EX int hw_get_module(const char *id, const hw_module_t **m) {
    printf("hw_get_module %s\n", id);
    if (cfg == 9) return -ENOENT;
    gr.setupImgBuf = setup; gr.bufferWritten = written; *m = &gr.base.common; return 0;
}

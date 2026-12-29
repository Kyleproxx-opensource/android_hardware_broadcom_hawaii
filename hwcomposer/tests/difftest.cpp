/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Feeds the same pseudo random frames to a hwcomposer and prints everything
 * it does. Usage: hwc_hawaii_difftest <module.so> <framebuffer config>
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <hardware/hwcomposer.h>
#include "../../gralloc/gralloc_priv.h"

static uint32_t seed = 12345;
static uint32_t rnd(uint32_t n) { seed = seed * 1103515245 + 12345; return (seed >> 16) % n; }
static int fired;
static void onVsync(const hwc_procs_t *, int d, int64_t t) { fired++; printf("vsync %d %d\n", d, t > 0); }
static void onInv(const hwc_procs_t *) {}
static void onHot(const hwc_procs_t *, int, int) {}
#define SYM(l, r, n, args) r (*n) args; *(void **)&n = dlsym(l, #n); if (!n) { printf("no " #n "\n"); return 1; }

int main(int argc, char **argv) {
    if (argc < 3) return 1;
    int cfg = atoi(argv[2]);
    void *g = dlopen(argv[1], RTLD_NOW), *u = dlopen("libuip.so", RTLD_NOW);
    if (!g || !u) { printf("dlopen: %s\n", dlerror()); return 1; }
    SYM(RTLD_DEFAULT, void, env_config, (int)) SYM(RTLD_DEFAULT, void, env_powersave, (int))
    SYM(RTLD_DEFAULT, void, env_wait_idle, ()) SYM(RTLD_DEFAULT, void, env_tick, ()) SYM(RTLD_DEFAULT, void, env_closing, ())
    SYM(RTLD_DEFAULT, void, env_nm, (const char *(*)(const void *)))
    SYM(u, void, mock_reset, ()) SYM(u, void, mock_mark, ())
    SYM(u, const char *, mock_nm, (const void *))
    env_config(cfg); env_nm(mock_nm); mock_reset();

    hw_module_t *m = (hw_module_t *)dlsym(g, "HMI");
    printf("module %x %d %d %s\n", m->tag, m->version_major, m->version_minor, m->id);
    hw_device_t *hd = 0;
    printf("open x %d\n", m->methods->open(m, "x", &hd));
    int r = m->methods->open(m, "composer", &hd);
    printf("open %d\n", r);
    if (r) { printf("cases 1\n"); return 0; }
    env_wait_idle();
    mock_mark();
    void (*setVirtual)(private_handle_t *) = *(void (**)(private_handle_t *))(m + 1);
    hwc_composer_device_1_t *d = (hwc_composer_device_1_t *)hd;
    printf("dev %x %x\n", hd->tag, hd->version);
    const uint32_t *fbw = (const uint32_t *)0x60000000; uint32_t orv = 0;
    for (int i = 0; i < 480 * 800 * 2; i++) orv |= fbw[i];
    printf("fb cleared %d\n", orv == 0);

    uint32_t conf[2] = { 9, 9 }; size_t nc = 2;
    r = d->getDisplayConfigs(d, 0, conf, &nc); printf("configs %d %u %zu\n", r, conf[0], nc);
    r = d->getDisplayConfigs(d, 1, conf, &nc); printf("configs1 %d\n", r);
    const uint32_t at[] = { 1, 2, 3, 4, 5, 0 }; int32_t v[6] = { 7, 7, 7, 7, 7, 7 };
    r = d->getDisplayAttributes(d, 0, conf[0], at, v);
    printf("attrs %d %d %d %d %d %d %d\n", r, v[0], v[1], v[2], v[3], v[4], v[5]);
    printf("attrs1 %d\n", d->getDisplayAttributes(d, 1, 0, at, v));
    printf("blank %d %d\n", d->blank(d, 0, 1), d->blank(d, 1, 1));
    int q = 0; printf("query %d\n", d->query(d, 99, &q));
    printf("event %d %d\n", d->eventControl(d, 0, 0, 0), d->eventControl(d, 0, 3, 1));

    static hwc_procs_t procs; procs.invalidate = onInv; procs.vsync = onVsync; procs.hotplug = onHot;
    d->registerProcs(d, &procs);

    static private_handle_t h[8];
    static hwc_display_contents_1_t *lists[4];
    for (int i = 0; i < 4; i++) lists[i] = (hwc_display_contents_1_t *)calloc(1, sizeof(hwc_display_contents_1_t) + 8 * sizeof(hwc_layer_1_t));
    const int frames = 4000;
    for (int f = 0; f < frames; f++) {
        mock_reset();
        printf("## frame %d\n", f);
        for (int i = 0; i < 8; i++) {
            h[i].reserved0[0] = 0xb0 + i;
            h[i].width = 1 + rnd(900); h[i].height = 1 + rnd(900);
            h[i].rgb_stride = (h[i].width + 31) & ~31; h[i].rgb_vstride = (h[i].height + 31) & ~31;
            h[i].usage = rnd(3) ? USAGE_SINGLE_IMAGE : 0; if (!rnd(12)) h[i].usage |= GRALLOC_USAGE_PROTECTED;
        }
        if (f > 200 && !rnd(20)) setVirtual(&h[7]);
        if (!rnd(50)) setVirtual(0);
        int nd = rnd(6) ? 1 + rnd(4) : 1;
        hwc_display_contents_1_t *ds[4];
        for (int i = 0; i < nd; i++) {
            hwc_display_contents_1_t *l = ds[i] = lists[i];
            l->dpy = (void *)0x11; l->sur = (void *)0x22; l->retireFenceFd = -1;
            l->flags = rnd(4) ? HWC_GEOMETRY_CHANGED : 0;
            l->numHwLayers = 1 + rnd(6);
            for (size_t j = 0; j < l->numHwLayers; j++) {
                hwc_layer_1_t &y = l->hwLayers[j]; memset(&y, 0, sizeof(y));
                y.compositionType = j + 1 == l->numHwLayers ? HWC_FRAMEBUFFER_TARGET : HWC_FRAMEBUFFER;
                y.flags = rnd(10) ? 0 : HWC_SKIP_LAYER;
                y.handle = rnd(12) ? &h[rnd(7)] : 0; y.transform = rnd(8);
                y.acquireFenceFd = y.releaseFenceFd = -1;
                y.sourceCropi.left = (int)rnd(300) - 40; y.sourceCropi.top = (int)rnd(300) - 40;
                y.sourceCropi.right = (int)rnd(1000) - 20; y.sourceCropi.bottom = (int)rnd(1000) - 20;
                y.displayFrame.left = (int)rnd(500) - 60; y.displayFrame.top = (int)rnd(800) - 60;
                y.displayFrame.right = (int)rnd(600) - 10; y.displayFrame.bottom = (int)rnd(900) - 10;
            }
            if (i && !rnd(5)) ds[i] = 0;
        }
        if (!rnd(40)) ds[0] = 0;
        printf("prepare %d\n", d->prepare(d, nd, ds));
        for (int i = 0; i < nd; i++) if (ds[i]) for (size_t j = 0; j < ds[i]->numHwLayers; j++)
            printf(" %d", ds[i]->hwLayers[j].compositionType);
        printf("\n");
        printf("set %d\n", d->set(d, nd, ds));
        for (int i = 0; i < nd; i++) if (ds[i]) for (size_t j = 0; j < ds[i]->numHwLayers; j++) {
            const hwc_rect_t &r = ds[i]->hwLayers[j].displayFrame; printf(" %d,%d,%d,%d", r.left, r.top, r.right, r.bottom);
        }
        printf(" next\n");
        if (f % 4 == 0) {
            if (!rnd(6)) env_powersave(rnd(3));
            if (!rnd(4)) printf("event %d\n", d->eventControl(d, 0, HWC_EVENT_VSYNC, rnd(3)));
            env_tick(); env_wait_idle();
        }
    }
    printf("set null %d\n", d->set(d, 0, 0));
    d->eventControl(d, 0, HWC_EVENT_VSYNC, 0);
    env_closing();
    printf("close %d\n", hd->close(hd));
    printf("vsyncs %d\ncases %d\n", fired, frames);
    return 0;
}

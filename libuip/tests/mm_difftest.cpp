/*
 * Opens, chains and closes contexts on the real devices with the vendor's libuip.so and with
 * ours. Submits no hardware jobs.
 */
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../mm.h"

#define F(ret, name, args) typedef ret (*name##_t) args; static name##_t v_##name
F(mm_context *, mm_open, (uint32_t, mm_callback, void *));
F(mm_context *, mm_create, (int, mm_callback, void *));
F(void, mm_close, (mm_context *));
F(int, mm_get_fd, (mm_context *));
F(void, mm_sync, (mm_context *));
F(ssize_t, mm_write, (mm_context *, mm_context *, mm_context *, uint32_t, uint32_t, uint32_t, void *));
F(int, mm_get_version_info, (mm_context *, mm_version_info *));

static int checks, bad;
#define CHECK(c) do { checks++; if (!(c)) { bad++; printf("line %d: %s\n", __LINE__, #c); } } while (0)
static volatile int calls;
static void cb(void *, uint32_t, uint32_t, void *) { calls++; }
static int count(const char *dir) { DIR *d = opendir(dir); int n = 0; while (readdir(d)) n++; closedir(d); return n; }
/* a joined thread stays in /proc for a moment */
static bool settled(int n) { for (int i = 0; i < 50; i++) { if (count("/proc/self/task") == n) return true; usleep(1000); } return false; }
static void *hammer(void *)
{
    for (int i = 0; i < 300; i++) {
        mm_context *a = mm_open(i % 3 ? 0 : 1, cb, NULL), *b = mm_open(0, cb, NULL);
        if (a && b) mm_write(a, b, b, 0, 0, 0, NULL);
        mm_close(a); mm_close(b);
    }
    return NULL;
}

int main(int, char **argv)
{
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("%s\n", dlerror()); return 2; }
#define L(name) if (!(v_##name = (name##_t)dlsym(h, #name)) || (void *)v_##name == (void *)name) { printf("no " #name "\n"); return 2; }
    L(mm_open) L(mm_create) L(mm_close) L(mm_get_fd) L(mm_sync) L(mm_write) L(mm_get_version_info)
    int threads = count("/proc/self/task"), fds = count("/proc/self/fd");
    for (uint32_t d = 0; d < 6; d++) {
        mm_context *a = v_mm_open(d, cb, NULL), *b = mm_open(d, cb, NULL);
        printf("device %u: vendor %s, ours %s", d, a ? "open" : "-", b ? "open" : "-");
        CHECK(!a == !b);
        uint32_t va[8], vb[8]; memset(va, 0x55, 32); memset(vb, 0x55, 32); va[0] = vb[0] = 0; va[1] = vb[1] = 0;
        int ra = v_mm_get_version_info(a, (mm_version_info *)va), rb = mm_get_version_info(b, (mm_version_info *)vb);
        CHECK(ra == rb && !memcmp(va, vb, 32));
        printf(", version %d: %x %x\n", rb, vb[0], vb[1]);
        CHECK(!v_mm_open(d, NULL, NULL) && !mm_open(d, NULL, NULL));
        if (a && b) {
            mm_context *a2 = v_mm_create(v_mm_get_fd(a), cb, NULL), *b2 = mm_create(mm_get_fd(b), cb, NULL);
            CHECK(a2 && b2);
            mm_context *ai = v_mm_open(0, cb, NULL), *bi = mm_open(0, cb, NULL);
            CHECK(v_mm_write(a, ai, ai, 0, 0, 0, NULL) == mm_write(b, bi, bi, 0, 0, 0, NULL));
            v_mm_sync(a); mm_sync(b); v_mm_sync(ai); mm_sync(bi);
            v_mm_close(ai); mm_close(bi); v_mm_close(a2); mm_close(b2);
        }
        v_mm_close(a); mm_close(b);
        CHECK(settled(threads));
        CHECK(count("/proc/self/fd") == fds);
    }
    CHECK(!v_mm_create(-1, cb, NULL) && !mm_create(-1, cb, NULL));
    CHECK(v_mm_write(NULL, NULL, NULL, 0, 0, 0, NULL) == mm_write(NULL, NULL, NULL, 0, 0, 0, NULL));
    CHECK(v_mm_get_fd(NULL) == mm_get_fd(NULL));
    pthread_t t[4];
    for (auto &x : t) pthread_create(&x, NULL, hammer, NULL);
    for (auto &x : t) pthread_join(x, NULL);
    usleep(20000);
    CHECK(settled(threads) && count("/proc/self/fd") == fds);
    double took[2];
    for (int w = 0; w < 2; w++) {
        timespec s, e; clock_gettime(CLOCK_MONOTONIC, &s);
        for (int i = 0; i < 50; i++) { mm_context *m = w ? mm_open(0, cb, NULL) : v_mm_open(0, cb, NULL); w ? mm_close(m) : v_mm_close(m); }
        clock_gettime(CLOCK_MONOTONIC, &e); took[w] = (e.tv_sec - s.tv_sec) * 1e3 + (e.tv_nsec - s.tv_nsec) / 1e6;
    }
    printf("%d checks, %d differences; 50 open/close: vendor %.1f ms, ours %.1f ms\n", checks, bad, took[0], took[1]);
    return bad != 0;
}

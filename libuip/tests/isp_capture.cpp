/*
 * Records the ISP jobs of the vendor's libuip.so, or of ours, for many conversions, without
 * running them: this program's own write() keeps everything for /dev/mm_isp from the kernel.
 *
 * isp_capture <vendor lib> <config file> <output file> [ours]
 * config lines: srcfmt srclayout w h  l t r b  dstfmt dstlayout dw dh  l t r b
 * output per line: return value, job count, then per job size + data, tile count + tiles
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../../gralloc/WrapMemHandle.h"
#include "../mem.h"

static FILE *out;
static int jobs;
static uint8_t record[1 << 20];
static uint32_t used;
static void *(*unaddr)(uint32_t);

static void put(const void *p, uint32_t n) { if (used + n <= sizeof(record)) { memcpy(record + used, p, n); used += n; } }

/* under another name here: unistd.h may define write() inline */
extern "C" __attribute__((visibility("default"))) ssize_t catch_write(int fd, const void *data, size_t size) __asm__("write");
ssize_t catch_write(int fd, const void *data, size_t size)
{
    char link[32], path[64] = "";
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof(path) - 1);
    if (n > 0) path[n] = 0;
    if (strncmp(path, "/dev/mm_", 8)) return syscall(__NR_write, fd, data, size);
    const uint32_t *w = (const uint32_t *)data;     /* type, id, 70 pairs, count */
    uint32_t len = size;
    jobs++;
    put(&len, 4); put(data, size);
    uint32_t phys = 0, tiles = 0;
    if (size == 8 + 0x234)
        for (uint32_t i = 0; i < w[2 + 140] && i < 70; i++) {
            if (w[2 + i * 2] == 0x1c) phys = w[3 + i * 2];
            if (w[2 + i * 2] == 0x10) tiles = w[3 + i * 2];
        }
    void *list = phys ? unaddr(phys) : NULL;
    if (!list) tiles = 0;
    put(&tiles, 4);
    if (tiles) put(list, tiles * 0x60);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    bool ours = argc > 4;
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    FILE *in = fopen(argv[2], "r");
    out = fopen(argv[3], "w");
    if (!h || !in || !out) { printf("open: %s\n", dlerror()); return 2; }
    HwImgBuf *(*newbuf)(unsigned, unsigned, unsigned, unsigned, unsigned) = (HwImgBuf *(*)(unsigned, unsigned, unsigned, unsigned, unsigned))dlsym(h, "_ZN8HwImgBuf6createEjjjjj");
    HwImgOp *(*newop)() = (HwImgOp *(*)())dlsym(h, "_ZN7HwImgOp6createEv");
    HwComposer *(*get)() = (HwComposer *(*)())dlsym(h, "_Z14getISPComposerv");
    unaddr = (void *(*)(uint32_t))dlsym(h, "rtos_hw_unaddr");
#ifdef WITH_OURS
    if (ours) { newbuf = HwImgBuf::create; newop = HwImgOp::create; get = getISPComposer; unaddr = rtos_hw_unaddr; }
#else
    if (ours) return 2;
#endif
    ((int (*)())dlsym(h, "mem_init"))();
    HwComposer *isp = get();
    if (!isp) { printf("no ISP\n"); return 2; }
    unsigned c[16]; int lines = 0, ok = 0;
    static uint32_t dummy;
    for (;;) {
        for (int i = 0; i < 16; i++) if (fscanf(in, "%u", &c[i]) != 1) goto done;
        {
            HwImgBuf *s = newbuf(0, 0, 0, 0, 0), *d = newbuf(0, 0, 0, 0, 0);
            HwImgOp *op = newop();
            HwMemHandle *ms = new WrapMemHandle(0x90000000, &dummy, 0x4000000), *md = new WrapMemHandle(0xa0000000, &dummy, 0x4000000);
            s->setMemHandle(ms); d->setMemHandle(md); ms->release(); md->release();
            s->setFormat(c[0], c[1], 3); s->setGeometry(c[2], c[3]); s->setCropRect(c[4], c[5], c[6], c[7]);
            d->setFormat(c[8], c[9], 3); d->setGeometry(c[10], c[11]);
            op->setRect(c[12], c[13], c[14], c[15]); op->setTransform(0);
            used = 0; jobs = 0;
            int32_t ret = isp->imgProcess(s, d, op, 0);
            fwrite(&ret, 4, 1, out); fwrite(&jobs, 4, 1, out); fwrite(record, used, 1, out);
            delete s; delete d; delete op;
            lines++; ok += ret == 0;
        }
    }
done:
    fclose(out);
    printf("%d conversions, %d accepted\n", lines, ok);
    _exit(0);       /* the contexts would wait for jobs that never ran */
}

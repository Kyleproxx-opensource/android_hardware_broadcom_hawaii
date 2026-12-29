/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Job queues of the multimedia blocks (/dev/mm_*). The kernel runs the jobs of one context in
 * order; lseek() makes one context wait for the work queued on another, fsync() waits for all
 * jobs, and read() returns finished ones. A thread, there only while contexts are open, passes
 * finished jobs to the owner's callback.
 */
#define LOG_TAG "libuip-mm"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <list>
#include <vector>

#include <cutils/log.h>

#include "mm.h"

#define EXPORT extern "C" __attribute__((visibility("default")))
#define READ_SIZE 0x10000

#define MM_IOCTL_GET_VERSION _IOC(_IOC_READ | _IOC_WRITE, 'M', 0x80, 8)
#define MM_IOCTL_DEV_LOCK    _IOC(_IOC_READ | _IOC_WRITE, 'M', 0x87, 4)
#define MM_IOCTL_DEV_UNLOCK  _IOC(_IOC_READ | _IOC_WRITE, 'M', 0x88, 4)

struct job_header {
    uint32_t type;
    uint32_t id;
};

struct mm_context {
    int fd;
    mm_callback cb;
    void *cookie;
    bool busy;                  /* the thread is in deliver() */
    pthread_mutex_t lock;       /* one reader at a time */
    uint8_t *buf;
};

/* serialises starting and stopping the thread; taken before gLock */
static pthread_mutex_t gThreadLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gIdle = PTHREAD_COND_INITIALIZER;
static std::list<mm_context *> gContexts;
static pthread_t gThread;
static bool gRunning;
static int gWake = -1;

static void deliver(mm_context *mm)
{
    pthread_mutex_lock(&mm->lock);
    while (read(mm->fd, mm->buf, READ_SIZE) > 0) {
        const job_header *h = (const job_header *)mm->buf;
        mm->cb(mm->cookie, h->type, h->id, mm->buf + sizeof(*h));
    }
    pthread_mutex_unlock(&mm->lock);
}

static void *watch(void *)
{
    prctl(PR_SET_NAME, "uip-mm", 0, 0, 0);
    std::vector<pollfd> fds;
    std::vector<mm_context *> mms;
    pthread_mutex_lock(&gLock);
    while (gRunning) {
        fds.clear();
        mms.clear();
        pollfd p = { gWake, POLLIN, 0 };
        fds.push_back(p);
        for (mm_context *mm : gContexts) {
            p.fd = mm->fd;
            fds.push_back(p);
            mms.push_back(mm);
        }
        pthread_mutex_unlock(&gLock);
        int n = poll(&fds[0], fds.size(), -1);
        pthread_mutex_lock(&gLock);
        if (n <= 0)
            continue;
        if (fds[0].revents) {
            uint64_t count;
            read(gWake, &count, sizeof(count));
        }
        for (size_t i = 0; i < mms.size(); i++) {
            if (!(fds[i + 1].revents & POLLIN))
                continue;
            /* may have been closed in the meantime */
            bool open = false;
            for (mm_context *mm : gContexts)
                open |= mm == mms[i];
            if (!open)
                continue;
            mms[i]->busy = true;
            pthread_mutex_unlock(&gLock);
            deliver(mms[i]);
            pthread_mutex_lock(&gLock);
            mms[i]->busy = false;
            pthread_cond_broadcast(&gIdle);
        }
    }
    pthread_mutex_unlock(&gLock);
    return NULL;
}

static void wake()
{
    uint64_t one = 1;
    write(gWake, &one, sizeof(one));
}

/* takes over fd */
static mm_context *create(int fd, mm_callback cb, void *cookie)
{
    mm_context *mm = new mm_context;
    mm->fd = fd;
    mm->cb = cb;
    mm->cookie = cookie;
    mm->busy = false;
    mm->buf = new uint8_t[READ_SIZE];
    pthread_mutex_init(&mm->lock, NULL);

    pthread_mutex_lock(&gThreadLock);
    pthread_mutex_lock(&gLock);
    gContexts.push_back(mm);
    if (!gRunning) {
        gWake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        gRunning = true;
        int err = pthread_create(&gThread, NULL, watch, NULL);
        if (err) {
            ALOGE("cannot start the thread: %s", strerror(err));
            gRunning = false;
            close(gWake);
            gContexts.remove(mm);
        }
    } else {
        wake();
    }
    bool ok = gRunning;
    pthread_mutex_unlock(&gLock);
    pthread_mutex_unlock(&gThreadLock);
    if (!ok) {
        close(fd);
        delete[] mm->buf;
        delete mm;
        return NULL;
    }
    return mm;
}

EXPORT mm_context *mm_open(uint32_t device, mm_callback cb, void *cookie)
{
    static const char *const names[] = {
        "/dev/mm_interlock", "/dev/mm_v3d", "/dev/mm_isp", "/dev/mm_h264", "/dev/mm_isp2"
    };
    if (!cb || device > MM_ISP2) {
        ALOGE("open: bad arguments, device %u", device);
        return NULL;
    }
    int fd = open(names[device], (device == MM_INTERLOCK ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("%s: %s", names[device], strerror(errno));
        return NULL;
    }
    return create(fd, cb, cookie);
}

EXPORT mm_context *mm_create(int fd, mm_callback cb, void *cookie)
{
    if (fd < 0 || !cb)
        return NULL;
    int own = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (own < 0) {
        ALOGE("create: %s", strerror(errno));
        return NULL;
    }
    return create(own, cb, cookie);
}

EXPORT void mm_sync(mm_context *mm)
{
    if (!mm)
        return;
    fsync(mm->fd);
    deliver(mm);
}

EXPORT void mm_close(mm_context *mm)
{
    if (!mm)
        return;
    mm_sync(mm);

    pthread_mutex_lock(&gThreadLock);
    pthread_mutex_lock(&gLock);
    gContexts.remove(mm);
    while (mm->busy)
        pthread_cond_wait(&gIdle, &gLock);
    bool stop = gRunning && gContexts.empty();
    if (stop)
        gRunning = false;
    wake();
    pthread_mutex_unlock(&gLock);
    if (stop) {
        pthread_join(gThread, NULL);
        close(gWake);
        gWake = -1;
    }
    pthread_mutex_unlock(&gThreadLock);

    close(mm->fd);
    pthread_mutex_destroy(&mm->lock);
    delete[] mm->buf;
    delete mm;
}

EXPORT int mm_get_fd(mm_context *mm)
{
    return mm ? mm->fd : -1;
}

EXPORT ssize_t mm_write(mm_context *mm, mm_context *after, mm_context *before,
                        uint32_t id, uint32_t type, uint32_t size, void *data)
{
    if (!mm)
        return -1;
    if (after)
        lseek(mm->fd, after->fd, SEEK_CUR);
    ssize_t ret = 0;
    if (size) {
        std::vector<uint8_t> job(sizeof(job_header) + size);
        job_header h = { type, id };
        memcpy(&job[0], &h, sizeof(h));
        memcpy(&job[sizeof(h)], data, size);
        ret = write(mm->fd, &job[0], job.size());
    }
    if (before)
        lseek(before->fd, mm->fd, SEEK_CUR);
    return ret;
}

EXPORT int mm_get_version_info(mm_context *mm, mm_version_info *info)
{
    return mm && info ? ioctl(mm->fd, MM_IOCTL_GET_VERSION, info) : -1;
}

EXPORT int mm_device_lock(mm_context *mm, uint32_t arg)
{
    return mm ? ioctl(mm->fd, MM_IOCTL_DEV_LOCK, &arg) : -1;
}

EXPORT int mm_device_unlock(mm_context *mm, uint32_t arg)
{
    return mm ? ioctl(mm->fd, MM_IOCTL_DEV_UNLOCK, &arg) : -1;
}

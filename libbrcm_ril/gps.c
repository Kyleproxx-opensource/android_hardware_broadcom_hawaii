/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The GPS program (glgps) wants the exact clock of the modem to find the
 * satellites faster. It talks through two named pipes.
 */
#define LOG_TAG "RIL"

#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "modem.h"
#include "ril.h"

void CAPI2_LCS_L1_bb_isLocked(uint32_t transaction, uint8_t client_id, uint8_t watch);

/* Of drivers/char/broadcom/gps/agps_driver.c */
#define CLOCK_DEVICE "/dev/bcm_gps"
enum { CLOCK_ON = 0, CLOCK_OFF = 1 };

enum {
    MESSAGE_CELLS_WANTED = 6,
    MESSAGE_CELLS = 7,
    MESSAGE_CLOCK_WANTED = 10,
    MESSAGE_CLOCK_STATE = 11,
    MESSAGE_CLOCK_NOT_WANTED = 12,
};
enum { CLOCK_GOOD = 1, CLOCK_BAD = 2 };

/* All numbers have 4 bytes, and the content is filled up to 4 */
enum { MARK_NUMBER = 0x5245ff02 };
struct header {
    int32_t size; /* of everything */
    int32_t mark1, zero;
    int32_t mark2, type;
    int32_t size_size, content_size;
    int32_t content_size_again;
};
enum { MESSAGE_MAX = 16384 };

static int clock_device = -1;

static void set_clock(bool on)
{
    if (on && clock_device < 0) {
        clock_device = open(CLOCK_DEVICE, O_RDONLY | O_CLOEXEC);
        if (clock_device < 0 || ioctl(clock_device, CLOCK_ON, 0) < 0)
            ALOGE("no clock for GPS: %s", strerror(errno));
    } else if (!on && clock_device >= 0) {
        ioctl(clock_device, CLOCK_OFF, 0);
        close(clock_device);
        clock_device = -1;
    }
}

/* Whether the clock of the modem follows that of a network now */
static bool has_exact_clock(bool wanted)
{
    struct modem_question q;
    const LCS_L1_bb_isLocked_Rsp *result;
    modem_begin(&q, 0, 0x41cf);
    CAPI2_LCS_L1_bb_isLocked(q.client.transaction, q.client.id, !wanted);
    bool exact = modem_wait(&q) && (result = q.data) && result->val;
    modem_end(&q);
    return exact;
}

static bool send_to_gps(int pipe, int type, int32_t number)
{
    struct {
        struct header header;
        int32_t number;
    } message = {
        { sizeof(message), MARK_NUMBER, 0, MARK_NUMBER, type, sizeof(int32_t), sizeof(number),
          sizeof(number) }, number,
    };
    /* so small that it is written at once */
    return write(pipe, &message, sizeof(message)) == sizeof(message);
}

static bool on_gps_message(int pipe, int type)
{
    bool exact;
    switch (type) {
    case MESSAGE_CLOCK_WANTED:
        exact = has_exact_clock(true);
        set_clock(exact);
        ALOGI("clock for GPS: %s", exact ? "on" : "not exact now");
        return send_to_gps(pipe, MESSAGE_CLOCK_STATE, exact ? CLOCK_GOOD : CLOCK_BAD);
    case MESSAGE_CLOCK_NOT_WANTED:
        exact = has_exact_clock(false);
        set_clock(false);
        return send_to_gps(pipe, MESSAGE_CLOCK_STATE, exact ? CLOCK_GOOD : CLOCK_BAD);
    case MESSAGE_CELLS_WANTED: /* there are none; Android itself tells it the cell */
        return send_to_gps(pipe, MESSAGE_CELLS, sizeof(int32_t));
    }
    return true;
}

static bool read_all(int pipe, void *data, size_t size)
{
    uint8_t *p = data;
    while (size) {
        ssize_t count = TEMP_FAILURE_RETRY(read(pipe, p, size));
        if (count <= 0)
            return false;
        p += count;
        size -= count;
    }
    return true;
}

/* Returns the type of the message, or -1. Nobody needs the content. */
static int read_from_gps(int pipe)
{
    int32_t numbers[MESSAGE_MAX / sizeof(int32_t)];
    enum { FIRST = 5 }; /* until the type */
    int32_t size;

    if (!read_all(pipe, &size, sizeof(size)))
        return -1;
    if (size < (int32_t)(FIRST * sizeof(size)) || size > MESSAGE_MAX) {
        ALOGE("wrong message of GPS, size %d", size);
        return -1;
    }
    if (!read_all(pipe, &numbers[1], size - sizeof(size)))
        return -1;
    return numbers[1] == MARK_NUMBER && numbers[3] == MARK_NUMBER ? numbers[4] : -1;
}

static int open_pipe(const char *directory, const char *name, int flags)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    if (!mkfifo(path, 0660))
        chmod(path, 0660);
    /* waits for the other side */
    return TEMP_FAILURE_RETRY(open(path, flags | O_CLOEXEC));
}

static void *run_gps(void *arg)
{
    const char *directory = arg;
    sigset_t signals;

    /* write() tells when nobody reads */
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &signals, NULL);
    for (;;) {
        int out = open_pipe(directory, ".rild.to_server", O_WRONLY);
        int in = out < 0 ? -1 : open_pipe(directory, ".rild.to_client", O_RDONLY);
        if (in >= 0) {
            int type;
            ALOGI("GPS is connected");
            while ((type = read_from_gps(in)) >= 0 && on_gps_message(out, type))
                ;
            ALOGI("GPS is not connected");
        }
        set_clock(false);
        if (in >= 0)
            close(in);
        if (out >= 0)
            close(out);
        sleep(2);
    }
    return NULL;
}

void start_gps(const char *directory)
{
    pthread_t thread;
    if (!pthread_create(&thread, NULL, run_gps, (void *)directory))
        pthread_detach(thread);
}

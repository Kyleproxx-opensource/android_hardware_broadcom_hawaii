/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * /dev/bcm_irpc: buffers in memory that is shared with the modem. Each client
 * has a thread that waits for the ones that are meant for it.
 */
#define LOG_TAG "librpc"

#include "rpc.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cutils/log.h>

#define EXPORT __attribute__((visibility("default")))

#define DEVICE "/dev/bcm_irpc"
#define MAX_CLIENTS 256
#define POLL_MS 600000

struct ioctl_free { uint32_t handle; uint32_t result; uint8_t client_id; };
struct ioctl_client { uint8_t client_id; uint32_t interface; };

struct ioctl_command {
    uint32_t type;
    uint32_t interface;
    uint32_t handle;
    uint32_t in1;
    uint32_t in2;
    uint32_t out;
    uint32_t result;
};
enum {
    COMMAND_NEW_CLIENT_ID = 8,
    COMMAND_RELEASE_CLIENT_ID = 9,
    COMMAND_MEMORY_SIZE = 11,
    COMMAND_WAKE_THREAD = 12,
    COMMAND_PERSISTENT_DATA = 13,
};

struct ioctl_register {
    uint8_t client_id;
    uint32_t interface;
    rpc_data_callback data;
    rpc_flow_callback flow;
    rpc_notification_callback notify;
};

struct ioctl_poll {
    struct rpc_buffer buffer;
    uint32_t wait_ms;
    uint8_t empty;
    uint8_t client_id;
    uint32_t offset;
    uint32_t type;
    uint32_t event;
    struct rpc_notification notification;
    rpc_data_callback data;
    void *old_data;
    rpc_flow_callback flow;
    rpc_notification_callback notify;
};
enum { POLL_DATA = 0, POLL_FLOW = 1, POLL_NOTIFICATION = 2 };

struct ioctl_allocate {
    uint32_t interface;
    uint32_t size;
    uint8_t channel;
    uint32_t wait_ms;
    uint32_t handle;
    uint32_t offset;
    uint32_t allocated;
};

struct ioctl_message_ids {
    uint32_t count;
    uint32_t client_id;
    uint32_t options;
    uint16_t ids[255];
};

#define IOCTL_FREE        _IOWR(0xfa, 3, struct ioctl_free)
#define IOCTL_COMMAND     _IOWR(0xfa, 9, struct ioctl_command)
#define IOCTL_DEREGISTER  _IOWR(0xfa, 11, struct ioctl_client)
#define IOCTL_REGISTER    _IOWR(0xfa, 12, struct ioctl_register)
#define IOCTL_POLL        _IOWR(0xfa, 13, struct ioctl_poll)
#define IOCTL_ALLOCATE    _IOWR(0xfa, 14, struct ioctl_allocate)
#define IOCTL_SEND        _IOWR(0xfa, 15, struct rpc_buffer)
#define IOCTL_MESSAGE_IDS _IOWR(0xfa, 16, struct ioctl_message_ids)
#define IOCTL_ACK_RESET   _IOWR(0xfa, 17, struct ioctl_client)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int fd = -1;
static uint8_t *memory;
static struct {
    pthread_t thread;
    bool registered;
    volatile bool running;
} clients[MAX_CLIENTS];

static int control(int request, void *data, const char *what)
{
    int ret = ioctl(fd, request, data);
    if (ret < 0)
        ALOGE("%s: %s", what, strerror(errno));
    return ret < 0 ? -1 : 0;
}

static int command(struct ioctl_command *c, const char *what)
{
    return control(IOCTL_COMMAND, c, what);
}

EXPORT int RPC_IPC_Init(int unused)
{
    pthread_mutex_lock(&lock);
    for (int i = 0; fd < 0 && i < 10; i++) {
        if (i)
            usleep(500000);
        fd = open(DEVICE, O_RDWR | O_CLOEXEC);
        ALOGE_IF(fd < 0, "cannot open " DEVICE ": %s", strerror(errno));
    }
    if (fd >= 0 && !memory) {
        struct ioctl_command c = { .type = COMMAND_MEMORY_SIZE };
        void *p = MAP_FAILED;
        if (!command(&c, "size of the memory") && c.out)
            p = mmap(NULL, c.out, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            ALOGE("cannot map the memory of the modem");
            close(fd);
            fd = -1;
        } else {
            memory = p;
        }
    }
    int ret = fd < 0;
    pthread_mutex_unlock(&lock);
    return ret;
}

static void *client_thread(void *arg)
{
    uint8_t id = (uintptr_t)arg;
    while (clients[id].running) {
        struct ioctl_poll p = { .wait_ms = POLL_MS, .client_id = id };
        if (control(IOCTL_POLL, &p, "poll")) {
            usleep(100000);
            continue;
        }
        if (p.empty)
            continue;
        if (p.type == POLL_DATA) {
            int ret = RPC_ERROR;
            p.buffer.data = memory + p.offset;
            if (p.data)
                ret = p.data(&p.buffer);
            if (ret != RPC_PENDING)
                RPC_PACKET_FreeBufferEx(p.buffer.handle, id);
        } else if (p.type == POLL_NOTIFICATION && p.notify) {
            p.notify(p.notification, id);
        }
    }
    return NULL;
}

EXPORT int RPC_PACKET_RegisterDataIndEx(uint8_t client_id, uint32_t interface,
                                        rpc_data_callback data, rpc_flow_callback flow,
                                        rpc_notification_callback notify)
{
    struct ioctl_register r = {
        .client_id = client_id, .interface = interface, .data = data, .flow = flow,
        .notify = notify,
    };
    int ret = RPC_ERROR;
    if (!client_id)
        return ret;
    pthread_mutex_lock(&lock);
    if (!clients[client_id].registered && !control(IOCTL_REGISTER, &r, "register")) {
        clients[client_id].running = true;
        ret = pthread_create(&clients[client_id].thread, NULL, client_thread,
                             (void *)(uintptr_t)client_id);
        if (ret) {
            ALOGE("cannot start a thread: %s", strerror(ret));
            struct ioctl_client c = { .client_id = client_id };
            control(IOCTL_DEREGISTER, &c, "deregister");
            ret = RPC_ERROR;
        } else {
            clients[client_id].registered = true;
        }
    }
    pthread_mutex_unlock(&lock);
    return ret;
}

static void stop_thread_locked(uint8_t client_id)
{
    struct ioctl_command c = { .type = COMMAND_WAKE_THREAD, .in1 = client_id };
    clients[client_id].running = false;
    command(&c, "wake the thread");
    pthread_join(clients[client_id].thread, NULL);
    clients[client_id].registered = false;
}

EXPORT int RPC_PACKET_DeRegisterDataInd(uint8_t client_id)
{
    struct ioctl_client c = { .client_id = client_id };
    int ret = RPC_ERROR;
    pthread_mutex_lock(&lock);
    if (clients[client_id].registered) {
        stop_thread_locked(client_id);
        ret = control(IOCTL_DEREGISTER, &c, "deregister") ? RPC_ERROR : RPC_DONE;
    }
    pthread_mutex_unlock(&lock);
    return ret;
}

EXPORT void RPC_IPC_DeInit(void)
{
    pthread_mutex_lock(&lock);
    if (fd >= 0) {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].registered)
                stop_thread_locked(i);
        }
        /* The memory stays: somebody may still have a pointer into it */
        close(fd);
        fd = -1;
    }
    pthread_mutex_unlock(&lock);
}

EXPORT uint32_t RPC_PACKET_AllocateBufferEx2(uint32_t interface, uint32_t size, uint8_t channel,
                                             uint32_t wait_ms, uint8_t **data,
                                             uint32_t *allocated)
{
    struct ioctl_allocate a = {
        .interface = interface, .size = size, .channel = channel, .wait_ms = wait_ms,
    };
    bool ok = !control(IOCTL_ALLOCATE, &a, "allocate") && a.handle;
    if (data)
        *data = ok ? memory + a.offset : NULL;
    if (allocated)
        *allocated = ok ? a.allocated : 0;
    return ok ? a.handle : 0;
}

EXPORT int RPC_PACKET_FreeBufferEx(uint32_t handle, uint8_t client_id)
{
    struct ioctl_free f = { .handle = handle, .client_id = client_id };
    return control(IOCTL_FREE, &f, "free") ? RPC_ERROR : (int)f.result;
}

EXPORT int RPC_PACKET_SendDataEx(struct rpc_buffer *buffer)
{
    struct rpc_buffer b = *buffer;
    return control(IOCTL_SEND, &b, "send") ? RPC_ERROR : RPC_DONE;
}

int RPC_PACKET_RegisterMsgIds(void *ids)
{
    return control(IOCTL_MESSAGE_IDS, ids, "register messages") ? RPC_ERROR : RPC_DONE;
}

EXPORT int RPC_PACKET_AckReadyForCPReset(uint8_t client_id, uint32_t interface)
{
    struct ioctl_client c = { .client_id = client_id, .interface = interface };
    return control(IOCTL_ACK_RESET, &c, "ready for reset") ? RPC_ERROR : RPC_DONE;
}

EXPORT bool RPC_GetIpcPersistentDataAddr(uint32_t offset, struct rpc_persistent_data *data)
{
    struct ioctl_command c = { .type = COMMAND_PERSISTENT_DATA };
    if (command(&c, "persistent data"))
        return false;
    data->start = memory + c.out;
    data->address = data->start + offset;
    data->size = c.result;
    return true;
}

uint8_t SYS_GenClientID(void)
{
    struct ioctl_command c = { .type = COMMAND_NEW_CLIENT_ID };
    return command(&c, "new client") ? 0 : c.out;
}

void SYS_ReleaseClientID(uint8_t client_id)
{
    struct ioctl_command c = { .type = COMMAND_RELEASE_CLIENT_ID, .in1 = client_id };
    command(&c, "release client");
}

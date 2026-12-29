/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Runs librpc with a fake device: made-up messages of all types that libcapi2
 * knows are received, packed again and answered. Prints what the library asks
 * from the device. Run it once with each of two libraries, and compare:
 *   LD_LIBRARY_PATH=<directory> rpc_difftest [rounds] [first round] | grep ^T
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../rpc.h"

#define EXPORT __attribute__((visibility("default")))
#define FAKE_FD 1000
#define SLOTS 16
#define SLOT 0x10000

static uint8_t memory[SLOTS * SLOT] __attribute__((aligned(4096)));
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static uint32_t registered[5];
static struct rpc_buffer pending;
static bool has_pending, has_notification, woken;
static int next_slot = 1;
static struct rpc_client client;

static uint32_t hash(const void *data, size_t size)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; i++)
        h = (h ^ ((const uint8_t *)data)[i]) * 16777619;
    return h;
}

/*
 * With contradicting sizes in a message, libcapi2 uses more than it
 * allocated. Let it always find the same there, and do not use up the memory.
 */
EXPORT void *malloc(size_t size)
{
    void *p = size > 0x100000 ? NULL : memalign(8, size + 1024);
    if (p)
        memset(p, 0, size + 1024);
    return p;
}

EXPORT void *calloc(size_t count, size_t size)
{
    return size && count > UINT32_MAX / size ? NULL : malloc(count * size);
}

EXPORT int open(const char *path, int flags, ...)
{
    static int (*real)(const char *, int, ...);
    int mode = 0;
    if (!strcmp(path, "/dev/bcm_irpc"))
        return FAKE_FD;
    if (!real)
        real = dlsym(RTLD_NEXT, "open");
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    return real(path, flags, mode);
}

EXPORT void *mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset)
{
    static void *(*real)(void *, size_t, int, int, int, off_t);
    if (fd == FAKE_FD)
        return memory;
    if (!real)
        real = dlsym(RTLD_NEXT, "mmap");
    return real(address, size, prot, flags, fd, offset);
}

EXPORT int ioctl(int fd, int request, ...)
{
    static int (*real)(int, int, ...);
    va_list args;
    va_start(args, request);
    uint32_t *p = va_arg(args, uint32_t *);
    va_end(args);
    if (fd != FAKE_FD) {
        if (!real)
            real = dlsym(RTLD_NEXT, "ioctl");
        return real(fd, request, p);
    }
    pthread_mutex_lock(&lock);
    switch (request & 0xff) {
    case 3:
        printf("T free %u client %u\n", p[0], ((uint8_t *)p)[8]);
        p[1] = 0;
        break;
    case 9:
        p[5] = p[0] == 8 ? 42 : p[0] == 11 ? sizeof(memory) : p[0] == 13 ? 0x1234 : 0;
        p[6] = p[0] == 13 ? 0x567 : 0;
        if (p[0] != 12)
            printf("T command %u in %u\n", p[0], p[3]);
        else
            woken = true;
        break;
    case 11:
        printf("T deregister %u\n", ((uint8_t *)p)[0]);
        break;
    case 12:
        memcpy(registered, p, sizeof(registered));
        printf("T register %u interface %u\n", ((uint8_t *)p)[0], p[1]);
        break;
    case 13:
        while (!has_pending && !has_notification && !woken)
            pthread_cond_wait(&changed, &lock);
        ((uint8_t *)p)[0x20] = 0;
        p[15] = registered[2];
        p[18] = registered[4];
        if (has_pending) {
            memcpy(p, &pending, sizeof(pending));
            p[9] = pending.data - memory;
            p[5] = 0;
            p[10] = 0;
            has_pending = false;
        } else if (has_notification) {
            p[10] = 2;
            p[12] = client.interface;
            p[13] = 3;
            p[14] = 4;
            has_notification = false;
        } else {
            ((uint8_t *)p)[0x20] = 1;
        }
        break;
    case 14:
        printf("T allocate interface %u size %u channel %u wait %u\n", p[0], p[1],
               ((uint8_t *)p)[8], p[3]);
        p[4] = 100 + next_slot;
        p[5] = next_slot * SLOT;
        p[6] = p[1];
        memset(memory + p[5], 0, SLOT);
        next_slot = next_slot % (SLOTS - 1) + 1;
        break;
    case 15: {
        struct rpc_buffer *b = (struct rpc_buffer *)p;
        printf("T send client %u interface %u channel %u handle %u for %u message 0x%x at 0x%x "
               "size %u hash %08x:", b->client_id, b->interface, b->channel, b->handle,
               b->context1, b->context2, (unsigned)(b->data - memory), b->size,
               hash(b->data, b->size));
        for (int i = 0; i < b->size; i++)
            printf("%s%02x", i % 4 ? "" : " ", b->data[i]);
        printf("\n");
        break;
    }
    case 16:
        printf("T ids count %u client %u options %u hash %08x\n", p[0], p[1], p[2],
               hash(p + 3, p[0] * 2));
        break;
    case 17:
        printf("T ready for reset %u interface %u\n", ((uint8_t *)p)[0], p[1]);
        break;
    default:
        printf("T unknown request 0x%x\n", request);
    }
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    return 0;
}

static bool done;
static int seed;

static void answer(const char *what, struct rpc_message *m, struct rpc_received *received,
                   uint32_t user_data)
{
    printf("T %s 0x%x transaction %u client %u size %u type %d from %u %u data %d user %u\n", what,
           m->id, m->transaction, m->client_id, m->data_size, m->type, m->handle, m->sender_id,
           m->data != NULL, user_data);
    printf("T result %d", RPC_SerializeRsp(m));
    printf(" %d", RPC_SerializeReq(m));
    printf(" %d\n", RPC_SendAckForRequest(received, 77));
    RPC_SYSFreeResultDataBuffer(received);
}

static void on_request(struct rpc_message *m, struct rpc_received *received, uint32_t user_data)
{
    answer("request", m, received, user_data);
}

static void on_response(struct rpc_message *m, struct rpc_received *received, uint32_t user_data)
{
    answer("response", m, received, user_data);
}

static void on_ack(uint32_t transaction, uint8_t client_id, int result, uint32_t user_data)
{
    printf("T ack %u client %u result %d user %u\n", transaction, client_id, result, user_data);
}

static void on_notification(struct rpc_notification n, uint8_t client_id)
{
    printf("T notification %u %u %u client %u\n", n.interface, n.event, n.param, client_id);
    done = true;
}

/* libcapi2 calls this one: keep its table of messages, use our callbacks */
EXPORT uint8_t RPC_SYS_RegisterClient(const struct rpc_client *c)
{
    uint8_t (*real)(const struct rpc_client *) =
            dlsym(dlopen("librpc.so", RTLD_NOW), "RPC_SYS_RegisterClient");
    client = *c;
    client.request = on_request;
    client.response = on_response;
    client.ack = on_ack;
    client.notify = on_notification;
    client.user_data = 99;
    return real(&client);
}

static void put(uint8_t **p, uint32_t v)
{
    v = __builtin_bswap32(v);
    memcpy(*p, &v, 4);
    *p += 4;
}

static uint32_t likely_word(void)
{
    int kind = rand() % 10;
    return kind < 5 ? rand() % 2 : kind < 8 ? rand() % 8 : kind < 9 ? rand() % 300 : rand();
}

static void receive(int id, int type, uint32_t transaction, uint8_t client_id, uint8_t handle,
                    int words, uint8_t context1)
{
    uint8_t *p = memory;
    next_slot = 1;
    put(&p, type);
    put(&p, handle);
    put(&p, transaction);
    put(&p, client_id);
    put(&p, id);
    put(&p, rand() % 20 != 0);
    for (int i = 0; i < words; i++)
        put(&p, likely_word());
    printf("T == 0x%x type %d transaction %u client %u handle %u words %d\n", id, type,
           transaction, client_id, handle, words);
    printf("T body");
    for (int i = 24; i < p - memory; i += 4)
        printf(" %02x%02x%02x%02x", memory[i], memory[i + 1], memory[i + 2], memory[i + 3]);
    printf("\n");
    fflush(stdout);
    pthread_mutex_lock(&lock);
    pending = (struct rpc_buffer) {
        .client_id = 42, .channel = client_id, .handle = 7, .context1 = context1, .context2 = id,
        .data = memory, .size = p - memory,
    };
    has_pending = true;
    pthread_cond_broadcast(&changed);
    while (has_pending)
        pthread_cond_wait(&changed, &lock);
    pthread_mutex_unlock(&lock);
    /* a notification comes after the message was handled */
    done = false;
    pthread_mutex_lock(&lock);
    has_notification = true;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    while (!*(volatile bool *)&done)
        usleep(100);
}

/* progress: the message that is next, in case that this one crashes libcapi2 */
static int run(int rounds, volatile int *progress)
{
    void *capi2 = dlopen("libcapi2.so", RTLD_NOW);
    uint8_t (*add)(void *, void *, void *, void *) =
            capi2 ? dlsym(capi2, "CAPI2_SYS_RegisterClient") : NULL;
    static uint32_t nothing[64];
    if (!add) {
        printf("%s\n", dlerror());
        return 1;
    }
    int handle = RPC_SYS_GetClientHandle(add(nothing, nothing, nothing, nothing));
    printf("T handle %d id %d back %d types %d interface %u header %d %u\n", handle,
           RPC_SYS_GetClientID(handle), RPC_SYS_GetClientHandle(42), client.type_count,
           client.interface, client.header_proc != NULL, client.header_size);
    if (!handle)
        return 1;
    for (int round = *progress / client.type_count; round < rounds; round++) {
        for (int i = *progress % client.type_count; i < client.type_count; i++) {
            ++*progress;
            int id = client.types[i].id;
            srand((seed + round) * 100000 + i);
            printf("T size %u\n", RPC_GetMsgPayloadSize(id));
            int kind = rand() % 4;
            receive(id, rand() % 4 ? RPC_RESPONSE : RPC_REQUEST, kind ? rand() : 0,
                    kind ? (kind == 1 ? 42 : 5) : 0, rand() % 3, rand() % 5 ? 700 : rand() % 12,
                    42);
        }
    }
    RPC_EnableUnsolicitedMsgs(handle, 1);
    for (int i = *progress - rounds * client.type_count; i < 40; i++) {
        ++*progress;
        srand(i);
        receive(0x3ffe, RPC_ACK, i, i % 3 ? 42 : 0, i % 4, i % 5 ? 3 : 1, i % 7 ? 42 : 0);
        receive(0x3ff8, RPC_RESPONSE, i % 2, 0, 0, 3, 42);
        receive(0x3000 + i, RPC_RESPONSE, i, 42, 0, 3, 42);
        receive(client.types[i].id, RPC_RESPONSE, 0, 0, 0, 700, 0);
    }
    struct rpc_persistent_data d = { NULL, NULL, 0 };
    printf("T persistent %d", RPC_GetIpcPersistentDataAddr(16, &d));
    printf(" 0x%x 0x%x 0x%x\n", (unsigned)(d.address - memory), (unsigned)(d.start - memory),
           d.size);
    RPC_AckCPReset(42);
    printf("T enable %d %d\n", RPC_EnableUnsolicitedMsgs(handle, 0) & 1,
           RPC_EnableUnsolicitedMsgs(20, 1) & 1);
    printf("T end %d\n", RPC_SYS_DeregisterClient(handle));
    printf("T ids after %d %d\n", RPC_SYS_GetClientID(handle), RPC_SYS_GetClientID(24));
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 3;
    seed = argc > 2 ? atoi(argv[2]) : 0;
    int *progress = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int status;
    do {
        fflush(stdout);
        if (!fork())
            _exit(run(rounds, progress));
        wait(&status);
        if (WIFSIGNALED(status))
            printf("\nT crash %d, next %d\n", WTERMSIG(status), *progress);
    } while (WIFSIGNALED(status) && *progress);
    return 0;
}

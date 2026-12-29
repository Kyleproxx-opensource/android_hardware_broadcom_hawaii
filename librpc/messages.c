/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Packs and unpacks messages, and gives those from the modem to the client
 * that they are for.
 */
#define LOG_TAG "librpc"

#include "rpc.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cutils/log.h>

#define EXPORT __attribute__((visibility("default")))

#define MAX_HANDLES 25 /* handle 0 is this library */
#define ID_ACK 0x3ffe
#define ID_SIMPLE 0x3ff8
#define DEFAULT_SIZE 0x800
#define HEADER_SIZE 0x200
#define DEFAULT_CLIENT_ID 0xcd
#define ALLOCATE_MS 100000

static int xdr_ack(struct xdr *xdr, struct rpc_ack *ack)
{
    return brcm_xdr_u_int32_t(xdr, &ack->user_data) && brcm_xdr_enum(xdr, &ack->result);
}

static int xdr_simple(struct xdr *xdr, uint32_t p[3])
{
    return brcm_xdr_u_int32_t(xdr, &p[0]) && brcm_xdr_u_int32_t(xdr, &p[1]) &&
           brcm_xdr_u_int32_t(xdr, &p[2]);
}

static const struct rpc_message_type own_types[] = {
    { ID_ACK, "MSG_CAPI2_ACK_RSP", (xdr_proc)xdr_ack, sizeof(struct rpc_ack), 0 },
    { ID_SIMPLE, "MSG_SIMPLE", (xdr_proc)xdr_simple, 3 * sizeof(uint32_t), 0 },
};

/* Protects the tables below, never held during a callback */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
/* One message at a time, also with several clients */
static pthread_mutex_t dispatch_lock = PTHREAD_MUTEX_INITIALIZER;
/* struct rpc_received.users */
static pthread_mutex_t users_lock = PTHREAD_MUTEX_INITIALIZER;

static struct rpc_client clients[MAX_HANDLES];
static uint8_t client_ids[MAX_HANDLES];
static bool unsolicited[MAX_HANDLES];
static uint8_t handles[256]; /* by client id */

/* By message id. The last client that registered a message has it. */
static struct {
    uint8_t handle;
    uint16_t index_plus_1;
} lookup[0x10000];

struct type_info {
    const struct rpc_message_type *type;
    uint8_t handle;
    xdr_proc header_proc;
    uint32_t header_size;
};

static bool find_type(int id, struct type_info *info)
{
    bool found = false;
    uint16_t key = id;
    pthread_mutex_lock(&lock);
    memset(info, 0, sizeof(*info));
    for (size_t i = 0; i < sizeof(own_types) / sizeof(own_types[0]); i++) {
        if (own_types[i].id == key) {
            info->type = &own_types[i];
            found = true;
        }
    }
    if (lookup[key].index_plus_1) {
        const struct rpc_client *client = &clients[lookup[key].handle];
        /* clients end their table with an entry without a function */
        found = lookup[key].index_plus_1 <= client->type_count &&
                client->types[lookup[key].index_plus_1 - 1].proc;
        if (found) {
            info->type = &client->types[lookup[key].index_plus_1 - 1];
            info->handle = lookup[key].handle;
            info->header_proc = client->header_proc;
            info->header_size = client->header_size;
        }
    }
    pthread_mutex_unlock(&lock);
    return found;
}

/* The log */

static struct rpc_log log_settings;

EXPORT int RPC_SYS_LogInit(const struct rpc_log *log)
{
    log_settings = *log;
    return 0;
}

EXPORT void RpcLog_DebugPrintf(const char *format, ...)
{
    char text[256];
    va_list args;
    if (!log_settings.write || log_settings.level <= 0)
        return;
    va_start(args, format);
    vsnprintf(text, 251, format, args);
    va_end(args);
    log_settings.write(0, text, strlen(text));
}

EXPORT void RPC_Assert(const char *what, const char *file, int line, uint32_t value)
{
    ALOGE("%s, %s:%d, 0x%x", what, file, line, value);
}

/* Packing */

static int xdr_message(struct xdr *xdr, struct rpc_message *m)
{
    struct type_info info;
    char short_log[128] = "";
    long transaction = m->transaction;
    int ret;

    if (!brcm_xdr_enum(xdr, &m->type) || !brcm_xdr_u_char(xdr, &m->handle) ||
        !brcm_xdr_long(xdr, &transaction) || !brcm_xdr_u_char(xdr, &m->client_id) ||
        !brcm_xdr_enum(xdr, &m->id))
        return 0;
    m->transaction = transaction;
    if (!find_type(m->id, &info)) {
        ALOGE("unknown message 0x%x", m->id);
        return 0;
    }
    xdr->short_log = short_log;
    if (info.header_proc)
        ret = xdr_pointer_extra(xdr, &m->data, info.header_size, info.header_proc,
                                (void *)info.type->proc);
    else
        ret = xdr_pointer(xdr, &m->data, info.type->data_size, info.type->proc);
    xdr->short_log = NULL;
    if (!m->data_size)
        m->data_size = info.type->data_size;
    if (!ret)
        ALOGE("cannot %s message 0x%x %s", xdr->op == XDR_DECODE ? "unpack" : "pack", m->id,
              info.type->name ? info.type->name : "");
    return ret && brcm_xdr_u_char(xdr, &m->sender_id);
}

static int send_message(struct rpc_message *m)
{
    struct type_info info;
    uint8_t *data;
    uint32_t allocated;

    if (!find_type(m->id, &info)) {
        ALOGE("cannot send unknown message 0x%x", m->id);
        return RPC_ERROR;
    }
    if (m->type == RPC_REQUEST) {
        m->handle = info.handle;
        m->sender_id = RPC_SYS_GetClientID(info.handle);
    }
    struct rpc_buffer b = {
        .interface = clients[info.handle].interface,
        .client_id = m->client_id ? m->client_id : DEFAULT_CLIENT_ID,
        .context1 = m->sender_id,
        .context2 = m->id,
    };
    b.channel = b.client_id;
    b.handle = RPC_PACKET_AllocateBufferEx2(b.interface,
                                            info.type->max_size ? info.type->max_size + HEADER_SIZE
                                                                : DEFAULT_SIZE,
                                            0, ALLOCATE_MS, &data, &allocated);
    if (!b.handle) {
        ALOGE("no buffer for message 0x%x", m->id);
        return RPC_ERROR;
    }
    struct xdr xdr;
    brcm_xdrmem_create(&xdr, data, allocated, NULL, 0, XDR_ENCODE);
    if (!xdr_message(&xdr, m)) {
        RPC_PACKET_FreeBufferEx(b.handle, 0);
        return RPC_ERROR;
    }
    b.data = data;
    b.size = xdr.ops->get_position(&xdr);
    RPC_PACKET_SendDataEx(&b);
    return RPC_DONE;
}

static struct rpc_message copy_of(const struct rpc_message *m, int type)
{
    return (struct rpc_message) {
        .id = m->id, .transaction = m->transaction, .client_id = m->client_id, .data = m->data,
        .data_size = m->data_size, .type = type,
    };
}

EXPORT int RPC_SerializeReq(const struct rpc_message *message)
{
    struct rpc_message m = copy_of(message, RPC_REQUEST);
    return send_message(&m);
}

EXPORT int RPC_SerializeRsp(const struct rpc_message *message)
{
    struct rpc_message m = copy_of(message, RPC_RESPONSE);
    return send_message(&m);
}

EXPORT int RPC_SendAckForRequest(struct rpc_received *received, uint32_t user_data)
{
    struct rpc_ack ack = { .user_data = user_data };
    if (!received)
        return RPC_ERROR;
    struct rpc_message m = {
        .id = ID_ACK, .transaction = received->message.transaction,
        .client_id = received->message.client_id, .data = &ack, .type = RPC_ACK,
        .handle = received->message.handle, .sender_id = received->message.sender_id,
    };
    return send_message(&m);
}

EXPORT uint32_t RPC_GetMsgPayloadSize(int id)
{
    struct type_info info;
    return find_type(id, &info) ? info.type->data_size : 0;
}

/* Receiving */

EXPORT void RPC_SYSFreeResultDataBuffer(struct rpc_received *received)
{
    bool last;
    if (!received)
        return;
    pthread_mutex_lock(&users_lock);
    last = received->users && !--received->users;
    pthread_mutex_unlock(&users_lock);
    if (!last)
        return;
    received->xdr.op = XDR_FREE;
    xdr_message(&received->xdr, &received->message);
    free(received);
}

/* The client that a message is for, 0: unknown */
static uint8_t handle_for(const struct rpc_message *m)
{
    struct type_info info;
    uint8_t handle = RPC_SYS_GetClientHandle(m->client_id);
    if (handle)
        return handle;
    if (m->id == ID_ACK)
        return m->handle < MAX_HANDLES ? m->handle : 0;
    return find_type(m->id, &info) ? info.handle : 0;
}

/* An indication of the modem, not the answer to a request */
static void dispatch_unsolicited(struct rpc_received *received, uint8_t handle)
{
    struct rpc_client users[MAX_HANDLES];
    int count = 0;
    pthread_mutex_lock(&lock);
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (clients[i].response && (unsolicited[i] || i == handle))
            users[count++] = clients[i];
    }
    pthread_mutex_unlock(&lock);
    received->users = count ? count : 1;
    for (int i = 0; i < count; i++)
        users[i].response(&received->message, received, users[i].user_data);
    if (!count)
        RPC_SYSFreeResultDataBuffer(received);
}

static void dispatch(struct rpc_received *received, uint8_t handle)
{
    struct rpc_message *m = &received->message;
    pthread_mutex_lock(&lock);
    struct rpc_client client = clients[handle];
    pthread_mutex_unlock(&lock);

    received->users = 1;
    if (m->id == ID_ACK) {
        const struct rpc_ack *ack = m->data;
        if (client.ack && ack)
            client.ack(m->transaction, m->client_id, ack->result, ack->user_data);
        RPC_SYSFreeResultDataBuffer(received);
        return;
    }
    if (m->type != RPC_REQUEST && !m->transaction && !m->client_id) {
        dispatch_unsolicited(received, handle);
        return;
    }
    rpc_message_callback callback = m->type == RPC_REQUEST ? client.request : client.response;
    if (callback && (handle || m->type == RPC_REQUEST))
        callback(m, received, client.user_data);
    else
        RPC_SYSFreeResultDataBuffer(received);
}

static int data_received(struct rpc_buffer *b)
{
    struct type_info info;
    bool ours = b->context2 == ID_ACK ? RPC_SYS_GetClientHandle(b->context1) != 0
                                      : find_type(b->context2, &info);
    if (!ours)
        return RPC_ERROR;

    uint8_t client_id = 0;
    struct rpc_received *received = calloc(1, sizeof(*received));
    if (received) {
        brcm_xdrmem_create(&received->xdr, b->data, b->size, NULL, 0, XDR_DECODE);
        if (xdr_message(&received->xdr, &received->message)) {
            uint8_t handle = handle_for(&received->message);
            client_id = RPC_SYS_GetClientID(handle);
            pthread_mutex_lock(&dispatch_lock);
            dispatch(received, handle);
            pthread_mutex_unlock(&dispatch_lock);
        } else {
            /* libcapi2 cannot free the parts of an incomplete message, it would crash */
            free(received);
        }
    }
    RPC_PACKET_FreeBufferEx(b->handle, client_id);
    return RPC_PENDING;
}

static void notified(struct rpc_notification notification, uint8_t client_id)
{
    for (int i = 1; i < MAX_HANDLES; i++) {
        pthread_mutex_lock(&lock);
        struct rpc_client client = clients[i];
        uint8_t id = client_ids[i];
        pthread_mutex_unlock(&lock);
        if (client.notify && client.interface == notification.interface)
            client.notify(notification, id);
    }
}

/* Clients */

EXPORT uint8_t RPC_SYS_GetClientID(uint8_t handle)
{
    return handle < MAX_HANDLES ? client_ids[handle] : 0;
}

EXPORT uint8_t RPC_SYS_GetClientHandle(uint8_t client_id)
{
    return handles[client_id];
}

static int register_types(const struct rpc_client *client, uint8_t client_id)
{
    struct {
        uint32_t count;
        uint32_t client_id;
        uint32_t options;
        uint16_t ids[255];
    } m = { .client_id = client_id, .options = 1 };
    for (int i = 0; i < client->type_count; i++) {
        m.ids[m.count++] = client->types[i].id;
        if (m.count == 255 || i == client->type_count - 1) {
            if (RPC_PACKET_RegisterMsgIds(&m))
                return RPC_ERROR;
            m.count = 0;
        }
    }
    return RPC_DONE;
}

EXPORT uint8_t RPC_SYS_RegisterClient(const struct rpc_client *client)
{
    static pthread_mutex_t register_lock = PTHREAD_MUTEX_INITIALIZER;
    uint8_t handle, id = 0;

    if (RPC_IPC_Init(0))
        return 0;
    pthread_mutex_lock(&register_lock);
    for (handle = 1; handle < MAX_HANDLES && client_ids[handle]; handle++)
        ;
    if (handle < MAX_HANDLES)
        id = SYS_GenClientID();
    if (!id) {
        ALOGE("cannot register another client");
        pthread_mutex_unlock(&register_lock);
        return 0;
    }
    pthread_mutex_lock(&lock);
    clients[handle] = *client;
    for (int i = 0; i < client->type_count; i++) {
        lookup[client->types[i].id].handle = handle;
        lookup[client->types[i].id].index_plus_1 = i + 1;
    }
    unsolicited[handle] = false;
    handles[id] = handle;
    client_ids[handle] = id;
    pthread_mutex_unlock(&lock);

    /* From here on messages can arrive */
    if (RPC_PACKET_RegisterDataIndEx(id, client->interface, data_received, client->flow,
                                     notified) ||
        register_types(client, id)) {
        ALOGE("cannot register client %d", id);
        RPC_SYS_DeregisterClient(handle);
        handle = 0;
    }
    pthread_mutex_unlock(&register_lock);
    return handle;
}

EXPORT int RPC_SYS_DeregisterClient(uint8_t handle)
{
    uint8_t id = RPC_SYS_GetClientID(handle);
    if (handle >= MAX_HANDLES)
        return 0;
    if (id) {
        RPC_PACKET_DeRegisterDataInd(id);
        SYS_ReleaseClientID(id);
    }
    pthread_mutex_lock(&lock);
    memset(&clients[handle], 0, sizeof(clients[handle]));
    handles[id] = 0;
    client_ids[handle] = 0;
    pthread_mutex_unlock(&lock);
    return 1;
}

EXPORT int RPC_EnableUnsolicitedMsgs(uint8_t handle, int enable)
{
    if (!RPC_SYS_GetClientID(handle))
        return 0;
    unsolicited[handle] = enable != 0;
    return 1;
}

EXPORT void RPC_AckCPReset(uint8_t client_id)
{
    RPC_PACKET_AckReadyForCPReset(client_id, clients[RPC_SYS_GetClientHandle(client_id)].interface);
}

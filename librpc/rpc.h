/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Messages between Android and the modem. The names, the structs and the
 * meaning of the arguments are the ones that libcapi2, libat, libbrcm_ril
 * and bkmgrd were built for.
 */
#ifndef HAWAII_RPC_H
#define HAWAII_RPC_H

#include <stdbool.h>
#include <stdint.h>

#include "xdr.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The device */

struct rpc_buffer {
    uint8_t client_id;
    uint32_t interface;
    uint8_t channel;
    uint32_t handle;
    uint8_t context1; /* the client that shall get it */
    uint16_t context2; /* the message's id */
    uint8_t *data;
    uint16_t size;
};

struct rpc_notification {
    uint32_t interface;
    uint32_t event;
    uint32_t param;
};

enum { RPC_DONE = 0, RPC_ERROR = 1, RPC_PENDING = 2 /* the callback frees the buffer */ };

typedef int (*rpc_data_callback)(struct rpc_buffer *buffer);
typedef void (*rpc_flow_callback)(uint32_t event, uint8_t channel);
typedef void (*rpc_notification_callback)(struct rpc_notification notification, uint8_t client_id);

struct rpc_persistent_data {
    uint8_t *address; /* at the offset that was asked for */
    uint8_t *start;
    uint32_t size;
};

int RPC_IPC_Init(int unused);
void RPC_IPC_DeInit(void);
int RPC_PACKET_RegisterDataIndEx(uint8_t client_id, uint32_t interface, rpc_data_callback data,
                                 rpc_flow_callback flow, rpc_notification_callback notify);
int RPC_PACKET_DeRegisterDataInd(uint8_t client_id);
int RPC_PACKET_RegisterMsgIds(void *ids);
uint32_t RPC_PACKET_AllocateBufferEx2(uint32_t interface, uint32_t size, uint8_t channel,
                                      uint32_t wait_ms, uint8_t **data, uint32_t *allocated);
int RPC_PACKET_FreeBufferEx(uint32_t handle, uint8_t client_id);
int RPC_PACKET_SendDataEx(struct rpc_buffer *buffer);
int RPC_PACKET_AckReadyForCPReset(uint8_t client_id, uint32_t interface);
bool RPC_GetIpcPersistentDataAddr(uint32_t offset, struct rpc_persistent_data *data);
uint8_t SYS_GenClientID(void);
void SYS_ReleaseClientID(uint8_t client_id);

/* Messages */

enum { RPC_REQUEST = 0, RPC_RESPONSE = 1, RPC_ACK = 2 };

struct rpc_message {
    int id;
    uint32_t transaction;
    uint8_t client_id;
    void *data;
    uint32_t data_size;
    int type;
    uint8_t handle; /* of the client that sent the request */
    uint8_t sender_id;
};

struct rpc_received {
    struct xdr xdr;
    struct rpc_message message;
    uint8_t users;
};

struct rpc_ack {
    int result;
    uint32_t user_data;
};

struct rpc_message_type {
    uint16_t id;
    const char *name;
    xdr_proc proc;
    uint32_t data_size;
    uint32_t max_size; /* packed, 0: the default */
};

typedef void (*rpc_message_callback)(struct rpc_message *message, struct rpc_received *received,
                                     uint32_t user_data);

struct rpc_client {
    rpc_message_callback request;
    rpc_message_callback response;
    void (*ack)(uint32_t transaction, uint8_t client_id, int result, uint32_t user_data);
    rpc_flow_callback flow;
    uint32_t interface;
    const struct rpc_message_type *types;
    uint16_t type_count;
    uint32_t user_data;
    xdr_proc header_proc;
    uint32_t header_size;
    rpc_notification_callback notify;
};

uint8_t RPC_SYS_RegisterClient(const struct rpc_client *client);
int RPC_SYS_DeregisterClient(uint8_t handle);
uint8_t RPC_SYS_GetClientID(uint8_t handle);
uint8_t RPC_SYS_GetClientHandle(uint8_t client_id);
int RPC_EnableUnsolicitedMsgs(uint8_t handle, int enable);
int RPC_SerializeReq(const struct rpc_message *message);
int RPC_SerializeRsp(const struct rpc_message *message);
int RPC_SendAckForRequest(struct rpc_received *received, uint32_t user_data);
void RPC_SYSFreeResultDataBuffer(struct rpc_received *received);
uint32_t RPC_GetMsgPayloadSize(int id);
void RPC_AckCPReset(uint8_t client_id);

/* Log */

struct rpc_log {
    void (*write)(int type, const char *text, int size);
    int level;
};

int RPC_SYS_LogInit(const struct rpc_log *log);
void RpcLog_DebugPrintf(const char *format, ...) __attribute__((format(printf, 1, 2)));
void RPC_Assert(const char *what, const char *file, int line, uint32_t value);

#ifdef __cplusplus
}
#endif

#endif

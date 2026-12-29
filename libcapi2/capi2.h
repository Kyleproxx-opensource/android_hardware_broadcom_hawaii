/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Requests to the modem. The arguments and struct capi2_client are the ones
 * that libbrcm_ril was built for.
 */
#ifndef HAWAII_CAPI2_H
#define HAWAII_CAPI2_H

#include <stddef.h>
#include <stdint.h>

#include "../librpc/rpc.h"
#include "formats.h"

/* The client that a request comes from, and gets the answer */
struct capi2_client {
    uint8_t id;
    int32_t sim;
    uint32_t number;
    uint32_t dialog; /* 0: a new one */
    uint32_t transaction;
};

struct capi2_message {
    int id;
    uint8_t client_id;
    struct capi2_client client;
    int result;
    int answer; /* the message that is expected */
    uint8_t body[1024] __attribute__((aligned(8)));
};

#define CAPI2_ACK 0x3ffc /* the answer is only that the modem got the request */

extern const struct rpc_message_type capi2_types[];
extern const unsigned capi2_type_count;

int capi2_pack_message(struct xdr *xdr, struct capi2_message *message, xdr_proc pack_body);
/* The content of a received message, NULL if it has none */
void *capi2_content(int id, uint8_t *body);

#endif

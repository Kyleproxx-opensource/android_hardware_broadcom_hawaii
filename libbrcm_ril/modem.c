/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Every question waits for the answer with the same transaction number, in the
 * thread that asks. Other messages are notifications.
 */
#define LOG_TAG "RIL"

#include "modem.h"

#include <errno.h>
#include <log/log.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

enum { DEFAULT_TIMEOUT = 60 };

uint8_t CAPI2_SYS_RegisterClient(uint32_t unused, rpc_message_callback response,
                                 void (*ack)(uint32_t, uint8_t, int, uint32_t),
                                 rpc_flow_callback flow, rpc_notification_callback notify);
void CAPI2_GetPayloadInfo(struct capi2_message *message, int id, void **content, uint32_t *size);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t answered;
static struct modem_question *questions;
static uint8_t client_id;
static uint32_t last_transaction;

static void on_message(struct rpc_message *m, struct rpc_received *received, uint32_t user_data)
{
    struct capi2_message *message = m->data;

    pthread_mutex_lock(&lock);
    for (struct modem_question *q = questions; q; q = q->next) {
        if ((q->answer != m->id && q->answer != MODEM_ANY) || q->done ||
            (q->notification ? !q->any_sim && q->client.sim != message->client.sim :
                               q->client.transaction != m->transaction))
            continue;
        uint32_t size;
        void *data = NULL;
        CAPI2_GetPayloadInfo(message, m->id, &data, &size);
        q->answer = m->id;
        q->received = received;
        q->result = message->result;
        q->data = data;
        q->done = true;
        pthread_cond_broadcast(&answered);
        pthread_mutex_unlock(&lock);
        return;
    }
    pthread_mutex_unlock(&lock);

    void *content = NULL;
    uint32_t size;
    CAPI2_GetPayloadInfo(message, m->id, &content, &size);
    int sim = message->client.sim == 2 ? 1 : 0;
    ALOGV("message 0x%x, transaction %u, sim %d", m->id, m->transaction, sim);
    on_modem_notification(sim, m->id, message->result, content);
    RPC_SYSFreeResultDataBuffer(received);
}

static void on_ack(uint32_t transaction, uint8_t id, int result, uint32_t user_data)
{
    if (result)
        ALOGE("request %u: the modem did not get it, %d", transaction, result);
}

static void on_flow(uint32_t event, uint8_t channel)
{
}

static void on_notify(struct rpc_notification notification, uint8_t id)
{
    ALOGW("modem event");
}

bool modem_init(void)
{
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&answered, &attr);

    client_id = CAPI2_SYS_RegisterClient(0, on_message, on_ack, on_flow, on_notify);
    return client_id && RPC_EnableUnsolicitedMsgs(RPC_SYS_GetClientHandle(client_id), 1);
}

void modem_begin(struct modem_question *q, int sim, int answer)
{
    memset(q, 0, sizeof(*q));
    q->answer = answer;
    q->timeout = DEFAULT_TIMEOUT;
    pthread_mutex_lock(&lock);
    if (++last_transaction > 0xfffff)
        last_transaction = 1;
    q->client.id = client_id;
    q->client.sim = sim + 1;
    q->client.number = q->client.transaction = last_transaction;
    q->next = questions;
    questions = q;
    pthread_mutex_unlock(&lock);
}

/* Actions with calls have their own good results: the odd numbers here */
static bool is_good(int result)
{
    return !result || (result >= 353 && result <= 379 && result % 2 && result != 355);
}

static void remove_question(struct modem_question *q)
{
    for (struct modem_question **p = &questions; *p; p = &(*p)->next) {
        if (*p == q) {
            *p = q->next;
            break;
        }
    }
}

void modem_forget(struct modem_question *q)
{
    pthread_mutex_lock(&lock);
    remove_question(q);
    pthread_mutex_unlock(&lock);
}

bool modem_wait(struct modem_question *q)
{
    struct timespec end;
    int error = 0;

    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += q->timeout;
    pthread_mutex_lock(&lock);
    while (!q->done && error != ETIMEDOUT)
        error = pthread_cond_timedwait(&answered, &lock, &end);
    remove_question(q);
    pthread_mutex_unlock(&lock);
    if (!q->done)
        ALOGE("no answer 0x%x from the modem", q->answer);
    else if (!is_good(q->result))
        ALOGE("answer 0x%x: error %d", q->answer, q->result);
    return q->done && is_good(q->result);
}

void modem_end(struct modem_question *q)
{
    if (q->received)
        RPC_SYSFreeResultDataBuffer(q->received);
    q->received = NULL;
    q->data = NULL;
}

bool modem_get_element(int sim, int element, void *value, size_t size)
{
    struct modem_question q;
    const MsDbApi_GetElement_Rsp *answer;
    bool ok = MODEM_ASK(&q, sim, 0x413b, MsDbApi_GetElement, element) && (answer = q.data) &&
              answer->ms_Element.ms_Element == element;
    if (ok)
        memcpy(value, &answer->ms_Element.u, size);
    modem_end(&q);
    return ok;
}

bool modem_set_element(int sim, int element, const void *value, size_t size)
{
    struct modem_question q;
    MS_Element e;
    memset(&e, 0, sizeof(e));
    e.ms_Element = element;
    memcpy(&e.u, value, size);
    bool ok = MODEM_ASK(&q, sim, 0x4139, MsDbApi_SetElement, &e);
    if (!ok)
        ALOGE("sim %d: the modem refuses setting 0x%x", sim, element);
    modem_end(&q);
    return ok;
}

bool modem_set_flag(int sim, int element, uint8_t value)
{
    return modem_set_element(sim, element, &value, sizeof(value));
}

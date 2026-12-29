/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The library that rild loads. Requests wait for the modem, so they run in
 * threads: those of one SIM in the order in which they come.
 */
#define LOG_TAG "RIL"

#include "ril.h"

#include <log/log.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "modem.h"

static const struct RIL_Env *env;

struct job {
    struct request request;
    request_handler handler;
    struct job *next;
    uint64_t data[]; /* that of the request */
};

static struct queue {
    pthread_mutex_t lock;
    pthread_cond_t added;
    struct job *first, *last;
} queues[SIM_COUNT_MAX];

/* What comes with a request */
enum content { NOTHING, NUMBERS, STRINGS, SIM_IO };

static const struct handler {
    int number;
    request_handler handler;
    enum content content;
} handlers[] = {
    { RIL_REQUEST_GET_SIM_STATUS, get_sim_status, NOTHING },
    { RIL_REQUEST_ENTER_SIM_PIN, enter_pin, STRINGS },
    { RIL_REQUEST_ENTER_SIM_PUK, enter_puk, STRINGS },
    { RIL_REQUEST_ENTER_SIM_PIN2, enter_pin, STRINGS },
    { RIL_REQUEST_ENTER_SIM_PUK2, enter_puk, STRINGS },
    { RIL_REQUEST_CHANGE_SIM_PIN, change_pin, STRINGS },
    { RIL_REQUEST_CHANGE_SIM_PIN2, change_pin, STRINGS },
    { RIL_REQUEST_GET_IMSI, get_imsi, NOTHING },
    { RIL_REQUEST_SIGNAL_STRENGTH, get_signal_strength, NOTHING },
    { RIL_REQUEST_VOICE_REGISTRATION_STATE, get_registration, NOTHING },
    { RIL_REQUEST_DATA_REGISTRATION_STATE, get_registration, NOTHING },
    { RIL_REQUEST_OPERATOR, get_operator, NOTHING },
    { RIL_REQUEST_RADIO_POWER, set_radio_power, NUMBERS },
    { RIL_REQUEST_SIM_IO, sim_io, SIM_IO },
    { RIL_REQUEST_GET_IMEI, get_imei, NOTHING },
    { RIL_REQUEST_GET_IMEISV, get_imeisv, NOTHING },
    { RIL_REQUEST_QUERY_FACILITY_LOCK, get_lock, STRINGS },
    { RIL_REQUEST_SET_FACILITY_LOCK, set_lock, STRINGS },
    { RIL_REQUEST_QUERY_NETWORK_SELECTION_MODE, get_selection_mode, NOTHING },
    { RIL_REQUEST_BASEBAND_VERSION, get_baseband_version, NOTHING },
};

void answer(const struct request *request, RIL_Errno error, const void *data, size_t size)
{
    env->OnRequestComplete(request->token, error, (void *)data, size);
}

void answer_number(const struct request *request, int number)
{
    answer(request, RIL_E_SUCCESS, &number, sizeof(number));
}

void answer_text(const struct request *request, const char *text)
{
    answer(request, RIL_E_SUCCESS, text, strlen(text));
}

void send_event(int number, const void *data, size_t size, int sim)
{
    env->OnUnsolicitedResponse(number, data, size, (RIL_SOCKET_ID)sim);
}

void on_modem_notification(int sim, int id, const void *content)
{
    switch (id) {
    case 0x204:
        on_signal(sim, content);
        break;
    case 0x206:
        on_registration(sim, false, content);
        break;
    case 0x207:
        on_registration(sim, true, content);
        break;
    case 0x208:
        on_time(sim, content);
        break;
    case 0xc80:
        on_sim_detected(sim, content);
        break;
    case 0x2011:
        on_3g_state(sim, content);
        break;
    }
}

static const struct handler *find_handler(int number)
{
    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
        if (handlers[i].number == number)
            return &handlers[i];
    }
    return NULL;
}

static void *run_requests(void *arg)
{
    struct queue *q = arg;
    for (;;) {
        pthread_mutex_lock(&q->lock);
        while (!q->first)
            pthread_cond_wait(&q->added, &q->lock);
        struct job *job = q->first;
        q->first = job->next;
        pthread_mutex_unlock(&q->lock);
        job->handler(&job->request);
        free(job);
    }
    return NULL;
}

/* Puts a string at *end, which moves */
static char *copy_string(char **end, const char *text)
{
    if (!text)
        return NULL;
    char *copy = *end;
    size_t size = strlen(text) + 1;
    memcpy(copy, text, size);
    *end += size;
    return copy;
}

static size_t string_size(const char *text)
{
    return text ? strlen(text) + 1 : 0;
}

/* With a copy of the data, which is only valid until on_request() returns */
static struct job *make_job(const struct request *request, enum content content)
{
    const RIL_SIM_IO_v6 *io = request->data;
    char *const *strings = request->data;
    size_t string_count = content == STRINGS ? request->size / sizeof(char *) : 0;
    size_t size = content == NOTHING ? 0 : request->size, strings_size = 0;

    if ((content == SIM_IO && size < sizeof(*io)) || (content == NUMBERS && size < sizeof(int)))
        return NULL;
    for (size_t i = 0; i < string_count; i++)
        strings_size += string_size(strings[i]);
    if (content == SIM_IO)
        strings_size = string_size(io->path) + string_size(io->data) + string_size(io->pin2) +
                       string_size(io->aidPtr);

    struct job *job = calloc(1, sizeof(*job) + size + strings_size);
    if (!job)
        return NULL;
    char *end = (char *)job->data + size;
    memcpy(job->data, request->data, size);
    for (size_t i = 0; i < string_count; i++)
        ((char **)job->data)[i] = copy_string(&end, strings[i]);
    if (content == SIM_IO) {
        RIL_SIM_IO_v6 *copy = (RIL_SIM_IO_v6 *)job->data;
        copy->path = copy_string(&end, io->path);
        copy->data = copy_string(&end, io->data);
        copy->pin2 = copy_string(&end, io->pin2);
        copy->aidPtr = copy_string(&end, io->aidPtr);
    }
    job->request = *request;
    job->request.data = job->data;
    job->request.size = size;
    return job;
}

static void on_request(int number, void *data, size_t size, RIL_Token token, RIL_SOCKET_ID socket)
{
    struct request request = {
        .number = number, .data = data, .size = size, .token = token, .sim = socket,
    };
    const struct handler *handler = find_handler(number);
    struct job *job;

    if (!handler || socket >= SIM_COUNT_MAX) {
        answer(&request, RIL_E_REQUEST_NOT_SUPPORTED, NULL, 0);
        return;
    }
    job = make_job(&request, handler->content);
    if (!job) {
        answer(&request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    job->handler = handler->handler;

    struct queue *q = &queues[socket];
    pthread_mutex_lock(&q->lock);
    if (q->first)
        q->last->next = job;
    else
        q->first = job;
    q->last = job;
    pthread_cond_signal(&q->added);
    pthread_mutex_unlock(&q->lock);
}

static RIL_RadioState on_state_request(RIL_SOCKET_ID socket)
{
    return socket < SIM_COUNT_MAX ? get_radio_state(socket) : RADIO_STATE_UNAVAILABLE;
}

static int supports(int number)
{
    return find_handler(number) != NULL;
}

static void on_cancel(RIL_Token token)
{
}

static const char *get_version(void)
{
    return "hawaii";
}

#ifndef RIL_INIT /* tests/compare.c has its own RIL_Init, and the vendor's library does the start */
#define RIL_INIT RIL_Init
#define RIL_START 1
#else
#define RIL_START 0
#endif

/* Requests wait until the modem is ready */
static void *start(void *arg)
{
    if (RIL_START)
        start_radio();
    for (int i = 0; i < SIM_COUNT_MAX; i++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, run_requests, &queues[i]))
            abort(); /* init starts rild again */
        pthread_detach(thread);
    }
    return NULL;
}

__attribute__((visibility("default")))
const RIL_RadioFunctions *RIL_INIT(const struct RIL_Env *e, int argc, char **argv)
{
    static const RIL_RadioFunctions functions = {
        7, on_request, on_state_request, supports, on_cancel, get_version,
    };

    pthread_t thread;

    env = e;
    for (int i = 0; i < SIM_COUNT_MAX; i++) {
        pthread_mutex_init(&queues[i].lock, NULL);
        pthread_cond_init(&queues[i].added, NULL);
    }
    if (!modem_init()) {
        ALOGE("no connection to the modem");
        return NULL;
    }
    if (pthread_create(&thread, NULL, start, NULL))
        return NULL;
    pthread_detach(thread);
    return &functions;
}

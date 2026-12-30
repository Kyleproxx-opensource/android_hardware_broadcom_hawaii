/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The library that rild loads. Requests wait for the modem, so they run in
 * threads: those of one queue in the order in which they come.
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
} queues[SIM_COUNT_MAX][QUEUE_COUNT];

/* What comes with a request */
enum content {
    NOTHING, NUMBERS, STRING, STRINGS, SIM_IO, SMS_WRITE, CELL_MESSAGES, DIAL, FORWARDING
};

static const struct handler {
    int number;
    request_handler handler;
    enum content content;
    enum queue_type queue;
} handlers[] = {
    { RIL_REQUEST_GET_SIM_STATUS, get_sim_status, NOTHING, MAIN },
    { RIL_REQUEST_ENTER_SIM_PIN, enter_pin, STRINGS, MAIN },
    { RIL_REQUEST_ENTER_SIM_PUK, enter_puk, STRINGS, MAIN },
    { RIL_REQUEST_ENTER_SIM_PIN2, enter_pin, STRINGS, MAIN },
    { RIL_REQUEST_ENTER_SIM_PUK2, enter_puk, STRINGS, MAIN },
    { RIL_REQUEST_CHANGE_SIM_PIN, change_pin, STRINGS, MAIN },
    { RIL_REQUEST_CHANGE_SIM_PIN2, change_pin, STRINGS, MAIN },
    { RIL_REQUEST_GET_IMSI, get_imsi, NOTHING, MAIN },
    { RIL_REQUEST_GET_CURRENT_CALLS, get_current_calls, NOTHING, CALLS },
    { RIL_REQUEST_DIAL, dial, DIAL, CALLS },
    { RIL_REQUEST_HANGUP, hang_up, NUMBERS, CALLS },
    { RIL_REQUEST_HANGUP_WAITING_OR_BACKGROUND, hang_up_waiting_or_held, NOTHING, CALLS },
    { RIL_REQUEST_HANGUP_FOREGROUND_RESUME_BACKGROUND, hang_up_active_and_resume, NOTHING, CALLS },
    { RIL_REQUEST_SWITCH_WAITING_OR_HOLDING_AND_ACTIVE, switch_calls, NOTHING, CALLS },
    { RIL_REQUEST_CONFERENCE, join_calls, NOTHING, CALLS },
    { RIL_REQUEST_UDUB, reject_call, NOTHING, CALLS },
    { RIL_REQUEST_LAST_CALL_FAIL_CAUSE, get_last_call_cause, NOTHING, CALLS },
    { RIL_REQUEST_SIGNAL_STRENGTH, get_signal_strength, NOTHING, MAIN },
    { RIL_REQUEST_VOICE_REGISTRATION_STATE, get_registration, NOTHING, MAIN },
    { RIL_REQUEST_DATA_REGISTRATION_STATE, get_registration, NOTHING, MAIN },
    { RIL_REQUEST_OPERATOR, get_operator, NOTHING, MAIN },
    { RIL_REQUEST_SEND_SMS, send_sms, STRINGS, SEND_SMS },
    { RIL_REQUEST_SEND_SMS_EXPECT_MORE, send_sms, STRINGS, SEND_SMS },
    { RIL_REQUEST_RADIO_POWER, set_radio_power, NUMBERS, MAIN },
    { RIL_REQUEST_SIM_IO, sim_io, SIM_IO, MAIN },
    { RIL_REQUEST_DTMF, send_tone, STRING, CALLS },
    { RIL_REQUEST_SEND_USSD, send_ussd, STRING, SERVICES },
    { RIL_REQUEST_CANCEL_USSD, cancel_ussd, NOTHING, SERVICES },
    { RIL_REQUEST_GET_CLIR, get_clir, NOTHING, SERVICES },
    { RIL_REQUEST_SET_CLIR, set_clir, NUMBERS, SERVICES },
    { RIL_REQUEST_QUERY_CALL_FORWARD_STATUS, get_forwarding, FORWARDING, SERVICES },
    { RIL_REQUEST_SET_CALL_FORWARD, set_forwarding, FORWARDING, SERVICES },
    { RIL_REQUEST_QUERY_CALL_WAITING, get_call_waiting, NUMBERS, SERVICES },
    { RIL_REQUEST_SET_CALL_WAITING, set_call_waiting, NUMBERS, SERVICES },
    { RIL_REQUEST_SMS_ACKNOWLEDGE, acknowledge_sms, NUMBERS, MAIN },
    { RIL_REQUEST_GET_IMEI, get_imei, NOTHING, MAIN },
    { RIL_REQUEST_GET_IMEISV, get_imeisv, NOTHING, MAIN },
    { RIL_REQUEST_QUERY_FACILITY_LOCK, get_lock, STRINGS, SERVICES },
    { RIL_REQUEST_SET_FACILITY_LOCK, set_lock, STRINGS, SERVICES },
    { RIL_REQUEST_CHANGE_BARRING_PASSWORD, change_barring_password, STRINGS, SERVICES },
    { RIL_REQUEST_QUERY_NETWORK_SELECTION_MODE, get_selection_mode, NOTHING, MAIN },
    { RIL_REQUEST_SETUP_DATA_CALL, connect_data, STRINGS, DATA },
    { RIL_REQUEST_DEACTIVATE_DATA_CALL, disconnect_data, STRINGS, DATA },
    { RIL_REQUEST_DATA_CALL_LIST, get_connections, NOTHING, MAIN },
    { RIL_REQUEST_SET_PREFERRED_NETWORK_TYPE, set_network_type, NUMBERS, DATA },
    { RIL_REQUEST_GET_PREFERRED_NETWORK_TYPE, get_network_type, NOTHING, DATA },
    { RIL_REQUEST_ALLOW_DATA, allow_data, NUMBERS, DATA },
    { RIL_REQUEST_SET_NETWORK_SELECTION_AUTOMATIC, select_automatically, NOTHING, NETWORK },
    { RIL_REQUEST_SET_NETWORK_SELECTION_MANUAL, select_manually, STRING, NETWORK },
    { RIL_REQUEST_QUERY_AVAILABLE_NETWORKS, search_networks, NOTHING, NETWORK },
    { RIL_REQUEST_GET_NEIGHBORING_CELL_IDS, get_cells, NOTHING, NETWORK },
    { RIL_REQUEST_SET_LOCATION_UPDATES, set_location_updates, NUMBERS, MAIN },
    { RIL_REQUEST_SCREEN_STATE, set_screen_state, NUMBERS, MAIN },
    { RIL_REQUEST_SET_TTY_MODE, set_tty_mode, NUMBERS, CALLS },
    { RIL_REQUEST_QUERY_TTY_MODE, get_tty_mode, NOTHING, CALLS },
    { RIL_REQUEST_REPORT_STK_SERVICE_IS_RUNNING, on_toolkit_ready, NOTHING, SERVICES },
    { RIL_REQUEST_STK_SEND_ENVELOPE_COMMAND, send_envelope, STRING, SERVICES },
    { RIL_REQUEST_STK_SEND_ENVELOPE_WITH_STATUS, send_envelope, STRING, SERVICES },
    { RIL_REQUEST_STK_SEND_TERMINAL_RESPONSE, send_terminal_response, STRING, SERVICES },
    { RIL_REQUEST_STK_HANDLE_CALL_SETUP_REQUESTED_FROM_SIM, allow_sim_call, NUMBERS, CALLS },
    { RIL_REQUEST_ANSWER, answer_call, NOTHING, CALLS },
    { RIL_REQUEST_DTMF_START, start_tone, STRING, CALLS },
    { RIL_REQUEST_DTMF_STOP, stop_tone, NOTHING, CALLS },
    { RIL_REQUEST_QUERY_CLIP, get_clip, NOTHING, SERVICES },
    { RIL_REQUEST_SET_SUPP_SVC_NOTIFICATION, set_service_notices, NUMBERS, MAIN },
    { RIL_REQUEST_BASEBAND_VERSION, get_baseband_version, NOTHING, MAIN },
    { RIL_REQUEST_SEPARATE_CONNECTION, split_call, NUMBERS, CALLS },
    { RIL_REQUEST_SET_MUTE, set_mute, NUMBERS, MAIN },
    { RIL_REQUEST_GET_MUTE, get_mute, NOTHING, MAIN },
    { RIL_REQUEST_EXPLICIT_CALL_TRANSFER, transfer_calls, NOTHING, CALLS },
    { RIL_REQUEST_WRITE_SMS_TO_SIM, write_sms_to_sim, SMS_WRITE, MAIN },
    { RIL_REQUEST_DELETE_SMS_ON_SIM, delete_sms_on_sim, NUMBERS, MAIN },
    { RIL_REQUEST_GSM_GET_BROADCAST_SMS_CONFIG, get_cell_message_types, NOTHING, MAIN },
    { RIL_REQUEST_GSM_SET_BROADCAST_SMS_CONFIG, set_cell_message_types, CELL_MESSAGES, MAIN },
    { RIL_REQUEST_GSM_SMS_BROADCAST_ACTIVATION, activate_cell_messages, NUMBERS, MAIN },
    { RIL_REQUEST_GET_SMSC_ADDRESS, get_smsc, NOTHING, MAIN },
    { RIL_REQUEST_SET_SMSC_ADDRESS, set_smsc, STRING, MAIN },
    { RIL_REQUEST_REPORT_SMS_MEMORY_STATUS, report_sms_memory, NUMBERS, MAIN },
    { RIL_REQUEST_ACKNOWLEDGE_INCOMING_GSM_SMS_WITH_PDU, acknowledge_sms_with_pdu, STRINGS,
      MAIN },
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

void on_modem_notification(int sim, int id, int result, const void *content)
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
    case 0x300:
    case 0x302:
        on_incoming_call(sim, content);
        break;
    case 0x301:
        on_call_connected(sim, content);
        break;
    case 0x304:
        on_call_progress(sim, content);
        break;
    case 0x305:
    case 0x306:
        on_call_end(sim, result, content);
        break;
    case 0x310:
        on_call_status(sim, content);
        break;
    case 0x2632:
        on_call_refused(sim);
        on_service_refused(sim);
        break;
    case 0x2694:
        on_sim_command(sim, content);
        break;
    case 0x352:
        on_call_notice(sim, content);
        break;
    case 0x621:
        on_disconnected(sim, content);
        break;
    case 0x638:
        on_connection_wanted(sim, content);
        break;
    case 0x812:
        send_event(RIL_UNSOL_STK_SESSION_END, NULL, 0, sim);
        break;
    case 0x900:
    case 0x901:
    case 0x903:
    case 0x904:
        on_service_notice(sim, content);
        break;
    case 0xa25:
        on_ussd_answer(sim, content);
        break;
    case 0xa26:
        if (!on_ussd_end(sim, content))
            on_service_answer(sim, content);
        break;
    case 0xa27:
        on_ussd_started(sim, content);
        break;
    case 0x400:
        on_sms(sim, content);
        break;
    case 0x401:
    case 0x403:
        on_sms_stored(sim, content);
        break;
    case 0x402:
        on_cell_message(sim, content);
        break;
    case 0x404:
        on_sms_report(sim, content);
        break;
    case 0x430:
        on_sms_ready(sim);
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

static struct job *make_plain_job(const struct request *request, size_t strings_size)
{
    struct job *job = calloc(1, sizeof(*job) + request->size + strings_size);
    if (!job)
        return NULL;
    memcpy(job->data, request->data, request->size);
    job->request = *request;
    job->request.data = job->data;
    return job;
}

/* From a list of pointers to a list */
static struct job *make_cell_messages_job(const struct request *request)
{
    const RIL_GSM_BroadcastSmsConfigInfo *const *infos = request->data;
    size_t count = request->size / sizeof(infos[0]);
    struct request r = *request;

    r.size = 0;
    struct job *job = make_plain_job(&r, count * sizeof(*infos[0]));
    if (!job)
        return NULL;
    for (size_t i = 0; i < count; i++)
        memcpy((RIL_GSM_BroadcastSmsConfigInfo *)job->data + i, infos[i], sizeof(*infos[i]));
    job->request.size = count * sizeof(*infos[0]);
    return job;
}

/* With a copy of the data, which is only valid until on_request() returns */
static struct job *make_job(const struct request *request, enum content content)
{
    const RIL_SIM_IO_v6 *io = request->data;
    const RIL_SMS_WriteArgs *sms = request->data;
    const RIL_Dial *call = request->data;
    const RIL_CallForwardInfo *forward = request->data;
    char *const *strings = request->data;
    size_t string_count = content == STRINGS ? request->size / sizeof(char *) : 0;
    size_t strings_size = 0;
    struct request r = *request;

    if (content == NOTHING)
        r.size = 0;
    if (content == STRING) /* its size here is that of a pointer */
        r.size = string_size(request->data);
    if ((content == SIM_IO && r.size < sizeof(*io)) ||
        (content == SMS_WRITE && r.size < sizeof(*sms)) ||
        (content == DIAL && r.size < sizeof(*call)) ||
        (content == FORWARDING && r.size < sizeof(*forward)) ||
        (content == NUMBERS && r.size < sizeof(int)) || (content == STRING && !r.size))
        return NULL;
    if (content == CELL_MESSAGES)
        return make_cell_messages_job(request);
    for (size_t i = 0; i < string_count; i++)
        strings_size += string_size(strings[i]);
    if (content == SIM_IO)
        strings_size = string_size(io->path) + string_size(io->data) + string_size(io->pin2) +
                       string_size(io->aidPtr);
    if (content == SMS_WRITE)
        strings_size = string_size(sms->pdu) + string_size(sms->smsc);
    if (content == DIAL)
        strings_size = string_size(call->address);
    if (content == FORWARDING)
        strings_size = string_size(forward->number);

    struct job *job = make_plain_job(&r, strings_size);
    if (!job)
        return NULL;
    char *end = (char *)job->data + r.size;
    for (size_t i = 0; i < string_count; i++)
        ((char **)job->data)[i] = copy_string(&end, strings[i]);
    if (content == SIM_IO) {
        RIL_SIM_IO_v6 *copy = (RIL_SIM_IO_v6 *)job->data;
        copy->path = copy_string(&end, io->path);
        copy->data = copy_string(&end, io->data);
        copy->pin2 = copy_string(&end, io->pin2);
        copy->aidPtr = copy_string(&end, io->aidPtr);
    }
    if (content == SMS_WRITE) {
        RIL_SMS_WriteArgs *copy = (RIL_SMS_WriteArgs *)job->data;
        copy->pdu = copy_string(&end, sms->pdu);
        copy->smsc = copy_string(&end, sms->smsc);
    }
    if (content == DIAL) {
        RIL_Dial *copy = (RIL_Dial *)job->data;
        copy->address = copy_string(&end, call->address);
        copy->uusInfo = NULL; /* not supported */
    }
    if (content == FORWARDING)
        ((RIL_CallForwardInfo *)job->data)->number = copy_string(&end, forward->number);
    return job;
}

static void add_job(struct queue *q, struct job *job)
{
    pthread_mutex_lock(&q->lock);
    if (q->first)
        q->last->next = job;
    else
        q->first = job;
    q->last = job;
    pthread_cond_signal(&q->added);
    pthread_mutex_unlock(&q->lock);
}

void run_later(int sim, enum queue_type queue, request_handler handler, const void *data,
               size_t size)
{
    struct request request = { .number = -1, .data = data, .size = size, .sim = sim };
    struct job *job = make_plain_job(&request, 0);
    if (!job)
        return;
    job->handler = handler;
    add_job(&queues[sim][queue], job);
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
    add_job(&queues[socket][handler->queue], job);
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
    if (RIL_START) {
        start_radio();
        start_gps("/data/gps");
    }
    for (int i = 0; i < SIM_COUNT_MAX * QUEUE_COUNT; i++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, run_requests, &queues[0][0] + i))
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
    for (int i = 0; i < SIM_COUNT_MAX * QUEUE_COUNT; i++) {
        struct queue *q = &queues[0][0] + i;
        pthread_mutex_init(&q->lock, NULL);
        pthread_cond_init(&q->added, NULL);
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

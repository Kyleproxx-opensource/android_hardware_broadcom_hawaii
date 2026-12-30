/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The programs on the SIM card, 3GPP TS 31.111 and ETSI TS 102 223. Android
 * does what they want, except for calls and for changed files.
 */
#define LOG_TAG "RIL"

#include <log/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "modem.h"
#include "ril.h"

/* The first bit of a tag only says whether the SIM insists on it */
enum {
    TAG_COMMAND = 0x01,
    TAG_DEVICES = 0x02,
    TAG_RESULT = 0x03,
    TAG_ADDRESS = 0x06,
    TAG_FILES = 0x12,
    TAG_PROACTIVE_COMMAND = 0xd0,
};
enum { COMMAND_REFRESH = 0x01, COMMAND_CALL = 0x10, COMMAND_SERVICE = 0x11, COMMAND_TONES = 0x14 };
enum { DEVICE_SIM = 0x81, DEVICE_PHONE = 0x82 };

/* TS 102 223 8.12 */
enum {
    RESULT_GOOD = 0x00,
    RESULT_PHONE_BUSY = 0x20,
    RESULT_NETWORK_REFUSES = 0x21,
    RESULT_USER_REFUSES = 0x22,
    RESULT_NOT_POSSIBLE = 0x30,
    RESULT_NOT_UNDERSTOOD = 0x32,
};
enum { NO_REASON = 0x00, BUSY_WITH_CALL = 0x02, NOTHING_MORE = -1 };

enum { COMMAND_MAX = 256, WAITING_MAX = 10, FILE_PATH_MAX = 8 };

struct command {
    int size;
    uint8_t data[COMMAND_MAX];
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool ready; /* Android listens */
    int waiting_count;
    struct command waiting[WAITING_MAX]; /* until then */
    struct command call; /* the last one that wants a call */
} states[SIM_COUNT_MAX];

/*
 * Reading a command
 */

struct field {
    const uint8_t *data;
    int size;
};

/* The size of a field, which has 1 or 2 bytes; -1: wrong */
static int read_size(const uint8_t **p, const uint8_t *end)
{
    int size = *p < end ? *(*p)++ : -1;
    if (size == 0x81)
        size = *p < end ? *(*p)++ : -1;
    else if (size > 0x7f)
        size = -1;
    return size <= end - *p ? size : -1;
}

static bool find_field(const struct command *command, int tag, struct field *field)
{
    const uint8_t *p = command->data, *end = p + command->size;
    int size;

    if (p == end || *p++ != TAG_PROACTIVE_COMMAND || (size = read_size(&p, end)) < 0)
        return false;
    end = p + size;
    while (p < end) {
        int found = *p++ & 0x7f;
        size = read_size(&p, end);
        if (size < 0)
            return false;
        if (found == tag) {
            field->data = p;
            field->size = size;
            return true;
        }
        p += size;
    }
    return false;
}

/* The number, type and variant of the command */
static bool read_details(const struct command *command, struct field *details)
{
    return find_field(command, TAG_COMMAND, details) && details->size == 3;
}

/*
 * The answers
 */

static bool send_response(int sim, const uint8_t *data, int size)
{
    return TELL(sim, 0x2696, SatkApi_SendTerminalRspReq, data, size);
}

struct reply {
    uint8_t data[16];
    int size;
};

static void send_reply(const struct request *request)
{
    const struct reply *reply = request->data;
    send_response(request->sim, reply->data, reply->size);
}

static struct reply make_reply(const struct field *details, int result, int reason)
{
    struct reply r = {
        { 0x80 | TAG_COMMAND, 3, details->data[0], details->data[1], details->data[2],
          0x80 | TAG_DEVICES, 2, DEVICE_PHONE, DEVICE_SIM,
          0x80 | TAG_RESULT, reason == NOTHING_MORE ? 1 : 2, result, reason },
        reason == NOTHING_MORE ? 12 : 13,
    };
    return r;
}

static void reply(int sim, const struct command *command, int result, int reason)
{
    struct field details;
    if (!read_details(command, &details))
        return;
    struct reply r = make_reply(&details, result, reason);
    ALOGI("sim %d: answer %x to the command %x of the SIM", sim, result, details.data[1]);
    run_later(sim, SERVICES, send_reply, &r, sizeof(r));
}

/* In hexadecimal */
void send_terminal_response(const struct request *request)
{
    uint8_t data[COMMAND_MAX - 1];
    int size = read_hex(request->data, data, sizeof(data));
    if (size <= 0)
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
    else
        answer(request, send_response(request->sim, data, size) ? RIL_E_SUCCESS :
                                                                  RIL_E_GENERIC_FAILURE, NULL, 0);
}

/* Something that the program should know, like a choice in its menu */
void send_envelope(const struct request *request)
{
    bool with_status = request->number == RIL_REQUEST_STK_SEND_ENVELOPE_WITH_STATUS;
    uint8_t data[COMMAND_MAX - 1];
    char text[2 * COMMAND_MAX + 1];
    const EnvelopeRspData *response;
    struct modem_question q;
    int size = read_hex(request->data, data, sizeof(data));

    if (size <= 0) {
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    if (MODEM_ASK(&q, request->sim, 0x2695, SatkApi_SendEnvelopeCmdReq, data, size) &&
        (response = q.data)) {
        int sw1 = response->sw1;
        write_hex(text, response->data,
                  response->rsp_len > COMMAND_MAX ? COMMAND_MAX : response->rsp_len);
        if (with_status) {
            RIL_SIM_IO_Response r = { .sw1 = sw1, .sw2 = response->sw2, .simResponse = text };
            answer(request, RIL_E_SUCCESS, &r, sizeof(r));
        } else if (sw1 == 0x90 || sw1 == 0x91 || sw1 == 0x9e || sw1 == 0x9f) {
            answer_text(request, text);
        } else {
            ALOGE("sim %d: the SIM refuses it, %x %x", request->sim, sw1, response->sw2);
            answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        }
    } else {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
    }
    modem_end(&q);
}

/*
 * Changed files
 */

/* The number of the first file in the list, or 0 */
static int get_file(const struct command *command)
{
    struct field files;
    if (!find_field(command, TAG_FILES, &files) || files.size < 5)
        return 0;
    /* a count, then paths that begin with 3f00, or 7fff for the current program */
    int id = 0;
    for (int i = 1; i + 1 < files.size && i < 1 + FILE_PATH_MAX; i += 2) {
        int part = files.data[i] << 8 | files.data[i + 1];
        if (i > 1 && part == 0x3f00)
            break;
        id = part;
        int type = part >> 8;
        if (type == 0x2f || type == 0x6f || type == 0x4f) /* not a directory */
            return id;
    }
    return 0;
}

static void refresh(int sim, const struct command *command, int variant)
{
    enum { ALL_AND_FILES, FILES, START_AND_FILES, START, RESET, RESET_PROGRAM, RESET_SESSION };
    RIL_SimRefreshResponse_v7 r = { .result = SIM_INIT };

    if (variant > RESET_SESSION) {
        reply(sim, command, RESULT_NOT_POSSIBLE, NOTHING_MORE);
        return;
    }
    if (variant == RESET) {
        r.result = SIM_RESET; /* there is nobody to answer */
    } else {
        if (variant == FILES && (r.ef_id = get_file(command)))
            r.result = SIM_FILE_UPDATE; /* else everything is read again */
        reply(sim, command, RESULT_GOOD, NOTHING_MORE);
    }
    ALOGI("sim %d: files of the SIM have changed, %d", sim, variant);
    send_event(RIL_UNSOL_SIM_REFRESH, &r, sizeof(r), sim);
}

/*
 * Calls
 */

/* TS 24.008 10.5.4.7, but the digits after 9 are those of the SIM, TS 31.102 4.4.2.3 */
static bool read_number(const struct command *command, char *number, int size)
{
    static const char digits[] = "0123456789*#,";
    enum { INTERNATIONAL = 1, END = 15 };
    struct field address;
    int length = 0;

    if (!find_field(command, TAG_ADDRESS, &address) || address.size < 2)
        return false;
    if ((address.data[0] >> 4 & 7) == INTERNATIONAL)
        number[length++] = '+';
    for (int i = 2; i < 2 * address.size; i++) {
        int digit = i % 2 ? address.data[i / 2] >> 4 : address.data[i / 2] & 15;
        if (digit == END)
            break;
        if (digit >= (int)sizeof(digits) - 1 || length + 1 >= size)
            return false;
        number[length++] = digits[digit];
    }
    number[length] = 0;
    return length > 0;
}

/* The user's answer: whether the SIM may make its call */
void allow_sim_call(const struct request *request)
{
    int sim = request->sim, allowed = *(const int *)request->data;
    struct command command;
    struct field details;
    char number[NUMBER_MAX];

    pthread_mutex_lock(&lock);
    command = states[sim].call;
    states[sim].call.size = 0; /* only once */
    pthread_mutex_unlock(&lock);
    if (!read_details(&command, &details)) {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    answer(request, RIL_E_SUCCESS, NULL, 0);
    if (!allowed) {
        reply(sim, &command, RESULT_USER_REFUSES, NOTHING_MORE);
    } else if (!read_number(&command, number, sizeof(number))) {
        reply(sim, &command, RESULT_NOT_UNDERSTOOD, NOTHING_MORE);
    } else {
        /* 0, 1: only without other calls; 2, 3: hold them; 4, 5: end them */
        int others = details.data[2] >> 1;
        if (!make_room(sim, others == 1, others == 2)) {
            reply(sim, &command, RESULT_PHONE_BUSY, BUSY_WITH_CALL);
            return;
        }
        pthread_mutex_lock(&lock);
        states[sim].call = command; /* for its end */
        pthread_mutex_unlock(&lock);
        make_sim_call(sim, number);
    }
}

/* It is connected, or has ended before, with a cause of the network or -1 */
void on_sim_call(int sim, bool connected, int cause)
{
    pthread_mutex_lock(&lock);
    struct command command = states[sim].call;
    states[sim].call.size = 0;
    pthread_mutex_unlock(&lock);
    if (connected)
        reply(sim, &command, RESULT_GOOD, NOTHING_MORE);
    else
        reply(sim, &command, RESULT_NETWORK_REFUSES,
              cause >= 0 && cause < 0x80 ? 0x80 | cause : NO_REASON);
}

/*
 * From the SIM to Android
 */

static void pass_on(int sim, const struct command *command)
{
    char text[2 * COMMAND_MAX + 1];
    write_hex(text, command->data, command->size);
    send_event(RIL_UNSOL_STK_PROACTIVE_COMMAND, text, strlen(text), sim);
}

void on_sim_command(int sim, const void *content)
{
    const ProactiveCmdData *message = content;
    struct command command;
    struct field details;

    if (!message || !message->data_len || message->data_len > COMMAND_MAX)
        return;
    memset(&command, 0, sizeof(command));
    command.size = message->data_len;
    memcpy(command.data, message->data, command.size);
    if (!read_details(&command, &details)) {
        ALOGE("sim %d: unknown command of the SIM", sim);
        return;
    }
    int type = details.data[1];
    ALOGI("sim %d: the SIM has the command %x", sim, type);
    if (type == COMMAND_REFRESH) {
        refresh(sim, &command, details.data[2]);
        return;
    }
    if (type == COMMAND_SERVICE || type == COMMAND_TONES) { /* Android only shows them */
        reply(sim, &command, RESULT_NOT_POSSIBLE, NOTHING_MORE);
        return;
    }

    pthread_mutex_lock(&lock);
    if (type == COMMAND_CALL)
        states[sim].call = command;
    if (states[sim].ready)
        pass_on(sim, &command);
    else if (states[sim].waiting_count < WAITING_MAX)
        states[sim].waiting[states[sim].waiting_count++] = command;
    else
        ALOGE("sim %d: too many commands of the SIM", sim);
    pthread_mutex_unlock(&lock);
}

void on_toolkit_ready(const struct request *request)
{
    int sim = request->sim;
    answer(request, RIL_E_SUCCESS, NULL, 0);
    pthread_mutex_lock(&lock);
    states[sim].ready = true;
    for (int i = 0; i < states[sim].waiting_count; i++)
        pass_on(sim, &states[sim].waiting[i]);
    states[sim].waiting_count = 0;
    pthread_mutex_unlock(&lock);
}

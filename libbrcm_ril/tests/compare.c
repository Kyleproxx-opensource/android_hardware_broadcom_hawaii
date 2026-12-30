/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * For development only: runs the vendor's library, and shows how the answers
 * of this one differ. Install it as libbrcm_ril.so, and the vendor's library
 * as libbrcm_ril_vendor.so. Android gets the vendor's answers.
 * The log has no answers that identify the phone or the SIM.
 */
#define LOG_TAG "RILCOMPARE"

#include <dlfcn.h>
#include <log/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../modem.h"
#include "../ril.h"

const RIL_RadioFunctions *open_RIL_Init(const struct RIL_Env *e, int argc, char **argv);

/* The vendor's structs have more fields */
struct vendor_card {
    int head[6];
    struct { RIL_AppStatus app; int reserved[5]; } apps[RIL_CARD_MAX_APPS];
};

static const struct RIL_Env *env;
static RIL_RadioFunctions vendor;
static const RIL_RadioFunctions *open_functions;
static void *library;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

struct pair {
    int number;
    RIL_SOCKET_ID sim;
    char expected[1200];
    struct pair *next;
    RIL_Token token; /* the vendor's */
    void *data; /* a copy */
    size_t size;
    int command; /* of RIL_REQUEST_SIM_IO */
    int file;
};
static struct pair *pairs;

static size_t add(char *text, size_t n, const char *format, ...)
        __attribute__((format(printf, 3, 4)));
static size_t add(char *text, size_t n, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int length = vsnprintf(text + n, 1200 - n, format, args);
    va_end(args);
    return n + length < 1200 ? n + length : 599;
}

static void describe(char *text, int number, bool is_vendor, RIL_Errno e, const void *data,
                     size_t size)
{
    size_t n = add(text, 0, "error %d:", e);
    if (e || !data)
        return;
    switch (number) {
    case RIL_REQUEST_GET_SIM_STATUS: {
        const struct vendor_card *v = data;
        const RIL_CardStatus_v6 *o = data;
        const int *head = data;
        for (int i = 0; i < 6; i++)
            n = add(text, n, " %d", head[i]);
        for (int i = 0; i < head[5] && i < RIL_CARD_MAX_APPS; i++) {
            const RIL_AppStatus *a = is_vendor ? &v->apps[i].app : &o->applications[i];
            n = add(text, n, " [type %d state %d perso %d pins %d %d %d]", a->app_type,
                    a->app_state, a->perso_substate, a->pin1_replaced, a->pin1, a->pin2);
        }
        break;
    }
    case RIL_REQUEST_VOICE_REGISTRATION_STATE:
    case RIL_REQUEST_DATA_REGISTRATION_STATE:
    case RIL_REQUEST_OPERATOR:
        for (size_t i = 0; i < size / sizeof(char *); i++) {
            const char *s = ((const char *const *)data)[i];
            n = add(text, n, " %s", s ? s : "-");
        }
        break;
    case RIL_REQUEST_SIM_IO: {
        const RIL_SIM_IO_Response *r = data;
        n = add(text, n, " %x %x %s", r->sw1, r->sw2, r->simResponse ? r->simResponse : "-");
        break;
    }
    case RIL_REQUEST_GET_IMSI:
    case RIL_REQUEST_GET_IMEI:
    case RIL_REQUEST_GET_IMEISV:
    case RIL_REQUEST_BASEBAND_VERSION:
        n = add(text, n, "%s", (const char *)data);
        break;
    default:
        for (size_t i = 0; i < size / 4; i++)
            n = add(text, n, " %d", ((const int *)data)[i]);
    }
}

/* What only reads, so that asking twice does no harm */
static bool can_repeat(int number, int command)
{
    switch (number) {
    case RIL_REQUEST_SIM_IO: /* read a file, or its description */
        return command == 0xb0 || command == 0xb2 || command == 0xc0 || command == 0xf2;
    case RIL_REQUEST_RADIO_POWER:
    case RIL_REQUEST_ENTER_SIM_PIN:
    case RIL_REQUEST_ENTER_SIM_PUK:
    case RIL_REQUEST_ENTER_SIM_PIN2:
    case RIL_REQUEST_ENTER_SIM_PUK2:
    case RIL_REQUEST_CHANGE_SIM_PIN:
    case RIL_REQUEST_CHANGE_SIM_PIN2:
    case RIL_REQUEST_SET_FACILITY_LOCK:
    case RIL_REQUEST_DIAL:
    case RIL_REQUEST_HANGUP:
    case RIL_REQUEST_HANGUP_WAITING_OR_BACKGROUND:
    case RIL_REQUEST_HANGUP_FOREGROUND_RESUME_BACKGROUND:
    case RIL_REQUEST_SWITCH_WAITING_OR_HOLDING_AND_ACTIVE:
    case RIL_REQUEST_CONFERENCE:
    case RIL_REQUEST_UDUB:
    case RIL_REQUEST_ANSWER:
    case RIL_REQUEST_SEPARATE_CONNECTION:
    case RIL_REQUEST_EXPLICIT_CALL_TRANSFER:
    case RIL_REQUEST_DTMF:
    case RIL_REQUEST_DTMF_START:
    case RIL_REQUEST_DTMF_STOP:
    case RIL_REQUEST_SET_MUTE:
    case RIL_REQUEST_SEND_USSD:
    case RIL_REQUEST_CANCEL_USSD:
    case RIL_REQUEST_SET_CLIR:
    case RIL_REQUEST_SET_CALL_FORWARD:
    case RIL_REQUEST_SET_CALL_WAITING:
    case RIL_REQUEST_CHANGE_BARRING_PASSWORD:
    case RIL_REQUEST_SET_SUPP_SVC_NOTIFICATION:
    case RIL_REQUEST_SETUP_DATA_CALL:
    case RIL_REQUEST_DEACTIVATE_DATA_CALL:
    case RIL_REQUEST_SET_PREFERRED_NETWORK_TYPE:
    case RIL_REQUEST_ALLOW_DATA:
    case RIL_REQUEST_SET_NETWORK_SELECTION_AUTOMATIC:
    case RIL_REQUEST_SET_NETWORK_SELECTION_MANUAL:
    case RIL_REQUEST_QUERY_AVAILABLE_NETWORKS:
    case RIL_REQUEST_SET_TTY_MODE:
    case RIL_REQUEST_STK_SEND_ENVELOPE_COMMAND:
    case RIL_REQUEST_STK_SEND_ENVELOPE_WITH_STATUS:
    case RIL_REQUEST_STK_SEND_TERMINAL_RESPONSE:
    case RIL_REQUEST_STK_HANDLE_CALL_SETUP_REQUESTED_FROM_SIM:
    case RIL_REQUEST_SEND_SMS:
    case RIL_REQUEST_SEND_SMS_EXPECT_MORE:
    case RIL_REQUEST_SMS_ACKNOWLEDGE:
    case RIL_REQUEST_ACKNOWLEDGE_INCOMING_GSM_SMS_WITH_PDU:
    case RIL_REQUEST_WRITE_SMS_TO_SIM:
    case RIL_REQUEST_DELETE_SMS_ON_SIM:
    case RIL_REQUEST_GSM_GET_BROADCAST_SMS_CONFIG: /* the vendor's format is another */
    case RIL_REQUEST_GSM_SET_BROADCAST_SMS_CONFIG:
    case RIL_REQUEST_GSM_SMS_BROADCAST_ACTIVATION:
    case RIL_REQUEST_SET_SMSC_ADDRESS:
    case RIL_REQUEST_REPORT_SMS_MEMORY_STATUS:
        return false;
    }
    return true;
}

static char *copy_text(const char *text)
{
    return text ? strdup(text) : NULL;
}

static void copy_request(struct pair *p, const void *data, size_t size)
{
    if (p->number == RIL_REQUEST_SIM_IO) {
        /* the vendor's struct has one more field, at the start */
        RIL_SIM_IO_v6 *io = malloc(sizeof(*io));
        *io = *(const RIL_SIM_IO_v6 *)((const int *)data + 1);
        io->path = copy_text(io->path);
        io->data = copy_text(io->data);
        io->pin2 = copy_text(io->pin2);
        io->aidPtr = copy_text(io->aidPtr);
        p->command = io->command;
        p->file = io->fileid;
        p->data = io;
        p->size = sizeof(*io);
    } else if (p->number == RIL_REQUEST_QUERY_FACILITY_LOCK) {
        char **strings = malloc(size);
        for (size_t i = 0; i < size / sizeof(char *); i++)
            strings[i] = copy_text(((char *const *)data)[i]);
        p->data = strings;
        p->size = size;
    }
}

static void free_request(struct pair *p)
{
    if (p->number == RIL_REQUEST_SIM_IO) {
        RIL_SIM_IO_v6 *io = p->data;
        free(io->path);
        free(io->data);
        free(io->pin2);
        free(io->aidPtr);
    } else {
        for (size_t i = 0; i < p->size / sizeof(char *); i++)
            free(((char **)p->data)[i]);
    }
    free(p->data);
    free(p);
}

static bool is_private(int number, int command)
{
    return (number == RIL_REQUEST_SIM_IO && command != 0xc0) ||
           number == RIL_REQUEST_GET_IMSI || number == RIL_REQUEST_GET_IMEI ||
           number == RIL_REQUEST_GET_IMEISV || number == RIL_REQUEST_GET_SMSC_ADDRESS;
}

/* The vendor's library gets the notifications; tell this one what it knows */
static void copy_state(int sim)
{
    int (*app_type)(int) = dlsym(library, "KRIL_GetSimAppType");
    /* arrays, SIM 1 is at index 1 */
    const MSRegInfo *reg = dlsym(library, "gRegInfo"), *greg = dlsym(library, "gGRegInfo");
    if (app_type) {
        int32_t type = app_type(sim + 1);
        on_sim_detected(sim, &type);
    }
    const uint8_t *sockets = dlsym(library, "gIsimSocketId");
    if (sockets && sockets[sim + 1] != 0xff)
        isim_sockets[sim] = sockets[sim + 1];
    if (greg)
        on_registration(sim, true, &greg[sim + 1]);
    if (reg)
        on_registration(sim, false, &reg[sim + 1]);
}

static void on_open_complete(RIL_Token t, RIL_Errno e, void *data, size_t size)
{
    struct pair *p = t;
    char text[1200];
    describe(text, p->number, false, e, data, size);
    bool same = !strcmp(text, p->expected);
    if (is_private(p->number, p->command))
        ALOGD("%s request %d sim %d command %x file %x, vendor %zu characters, open %zu",
              same ? "SAME" : "DIFFERENT", p->number, p->sim, p->command, p->file,
              strlen(p->expected), strlen(text));
    else if (same)
        ALOGD("SAME request %d sim %d %s", p->number, p->sim, text);
    else
        ALOGD("DIFFERENT request %d sim %d\n vendor %s\n open   %s", p->number, p->sim,
              p->expected, text);
    free_request(p);
}

static void on_vendor_complete(RIL_Token t, RIL_Errno e, void *data, size_t size)
{
    struct pair *found = NULL;
    pthread_mutex_lock(&lock);
    for (struct pair **p = &pairs; *p; p = &(*p)->next) {
        if ((*p)->token == t) {
            found = *p;
            *p = found->next;
            break;
        }
    }
    pthread_mutex_unlock(&lock);
    if (found)
        describe(found->expected, found->number, true, e, data, size);
    env->OnRequestComplete(t, e, data, size);
    if (found) {
        copy_state(found->sim);
        open_functions->onRequest(found->number, found->data, found->size, found, found->sim);
    }
}

static void on_request(int number, void *data, size_t size, RIL_Token t, RIL_SOCKET_ID sim)
{
    if (open_functions && open_functions->supports(number) && sim < SIM_COUNT_MAX) {
        struct pair *p = calloc(1, sizeof(*p));
        if (p) {
            p->number = number;
            p->sim = sim;
            p->token = t;
            copy_request(p, data, size);
        }
        if (p && !can_repeat(number, p->command)) {
            free_request(p);
        } else if (p) {
            pthread_mutex_lock(&lock);
            p->next = pairs;
            pairs = p;
            pthread_mutex_unlock(&lock);
        }
    }
    vendor.onRequest(number, data, size, t, sim);
}

static void ignore_event(int number, const void *data, size_t size, RIL_SOCKET_ID sim)
{
}

__attribute__((visibility("default")))
const RIL_RadioFunctions *RIL_Init(const struct RIL_Env *e, int argc, char **argv)
{
    static struct RIL_Env vendor_env, open_env;
    static RIL_RadioFunctions functions;
    const RIL_RadioFunctions *(*init)(const struct RIL_Env *, int, char **);
    const RIL_RadioFunctions *f;

    env = e;
    vendor_env = open_env = *e;
    vendor_env.OnRequestComplete = on_vendor_complete;
    open_env.OnRequestComplete = on_open_complete;
    open_env.OnUnsolicitedResponse = ignore_event;

    library = dlopen("/system/lib/libbrcm_ril_vendor.so", RTLD_NOW);
    if (!library || !(init = dlsym(library, "RIL_Init"))) {
        ALOGE("%s", dlerror());
        return NULL;
    }
    f = init(&vendor_env, argc, argv);
    if (!f)
        return NULL;
    functions = vendor = *f;
    functions.onRequest = on_request;
    open_functions = open_RIL_Init(&open_env, argc, argv);
    ALOGD("open library %s", open_functions ? "ready" : "failed");
    return &functions;
}

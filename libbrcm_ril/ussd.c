/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Codes like *100#, that the network answers with a text. It may also want an
 * answer to that, then the session goes on. 3GPP TS 24.090.
 */
#define LOG_TAG "RIL"

#include <log/log.h>
#include <pthread.h>
#include <string.h>

#include "modem.h"
#include "ril.h"

/* Operations */
enum { OLD_DATA = 0x13, REQUEST = 0x3b, NETWORK_REQUEST = 0x3c, NETWORK_NOTICE = 0x3d };

/* What a message has */
enum { HAS_OLD_DATA = 9, HAS_QUESTION = 10, HAS_TEXT = 11, HAS_ERROR = 12 };

enum { COMPONENT_INVOKE = 0xa1 };
enum { CODING_7BIT = 0x0f, CODING_8BIT = 0x44 };

/* For Android */
#define TYPE_TEXT "0"
#define TYPE_QUESTION "1"
#define TYPE_ENDED "2"
#define TYPE_FAILED "4"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool active;
    uint32_t dialog; /* of the first request, 0: the network started it */
} sessions[SIM_COUNT_MAX];

static bool get_session(int sim, uint32_t *dialog)
{
    pthread_mutex_lock(&lock);
    bool active = sessions[sim].active;
    *dialog = sessions[sim].dialog;
    pthread_mutex_unlock(&lock);
    return active;
}

static void set_session(int sim, bool active, uint32_t dialog)
{
    pthread_mutex_lock(&lock);
    sessions[sim].active = active;
    sessions[sim].dialog = dialog;
    pthread_mutex_unlock(&lock);
}

void send_ussd(const struct request *request)
{
    int sim = request->sim;
    SS_UssdInfo info = { .dcs = CODING_7BIT };
    struct modem_question q;
    uint32_t dialog;

    int length = request->data ? write_7bit(info.data, sizeof(info.data), request->data) : 0;
    if (length <= 0) {
        ALOGE("sim %d: this code is empty, too long, or has other letters", sim);
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    info.length = length;

    bool active = get_session(sim, &dialog);
    modem_begin(&q, sim, MODEM_ANY);
    if (active) {
        SsApi_DataReq reply = { .ss_Operation = NETWORK_REQUEST };
        reply.u.value_0x3c = info;
        q.client.dialog = dialog;
        CAPI2_SsApi_DataReq(&q.client, &reply);
    } else {
        SsApi_UssdSrvReq code = { .configMode_0 = 1, .configMode_4 = 1, .ss_Operation = REQUEST,
                                  .ss_UssdInfo = info };
        set_session(sim, true, 0); /* the text may come before the answer */
        CAPI2_SsApi_UssdSrvReq(&q.client, &code);
        set_session(sim, true, q.client.dialog);
    }
    bool ok = modem_wait(&q) && (q.answer == 0x3b2d || q.answer == 0x3b33);
    if (!ok) {
        ALOGE("sim %d: code not sent, message %x, result %d", sim, q.answer, q.result);
        set_session(sim, false, 0);
    }
    modem_end(&q);
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

void cancel_ussd(const struct request *request)
{
    static const SsApi_SrvReq nothing;
    struct modem_question q;
    uint32_t dialog;
    bool ok = true;

    if (get_session(request->sim, &dialog)) {
        modem_begin(&q, request->sim, 0x3b31);
        q.client.dialog = dialog;
        CAPI2_SsApi_SsReleaseReq(&q.client, &nothing);
        ok = modem_wait(&q);
        modem_end(&q);
        set_session(request->sim, false, 0);
    }
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

static void send_text(int sim, const char *type, int operation, bool old, const SS_UssdInfo *info)
{
    char text[3 * sizeof(info->data) + 1] = "";
    const char *strings[2] = { type, text };
    int length = info && info->length < sizeof(info->data) ? info->length :
                 info ? sizeof(info->data) : 0;

    if (length && !strcmp(type, TYPE_ENDED))
        strings[0] = TYPE_TEXT;
    if (length)
        read_text(text, sizeof(text), old || operation == OLD_DATA ? CODING_8BIT : info->dcs,
                  info->data, length);
    send_event(RIL_UNSOL_ON_USSD, strings, sizeof(strings), sim);
}

/* The session goes on */
void on_ussd_answer(int sim, const void *content)
{
    const SS_SrvRsp *m = content;
    uint32_t dialog;
    if (!m || !get_session(sim, &dialog))
        return;
    bool has_text = m->ss_SrvType >= HAS_OLD_DATA && m->ss_SrvType <= HAS_TEXT;
    bool question = m->ss_SrvType == HAS_QUESTION || (m->ss_Component == COMPONENT_INVOKE &&
                                                      m->ss_Operation == NETWORK_REQUEST);
    send_text(sim, question ? TYPE_QUESTION : TYPE_TEXT, m->ss_Operation,
              m->ss_SrvType == HAS_OLD_DATA, has_text ? &m->u.value_0xa : NULL);
}

/* The network starts one */
void on_ussd_started(int sim, const void *content)
{
    const SS_SrvInd *m = content;
    uint32_t dialog;
    if (!m)
        return;
    if (!get_session(sim, &dialog))
        set_session(sim, true, 0);
    send_text(sim, m->ss_SrvType == HAS_QUESTION ? TYPE_QUESTION : TYPE_TEXT, m->ss_Operation,
              m->ss_SrvType == HAS_OLD_DATA, &m->u.value_0xa);
}

/* Returns false when this is the answer to another service */
bool on_ussd_end(int sim, const void *content)
{
    const SS_SrvRel *m = content;
    uint32_t dialog;

    if (!m || (m->ss_Operation != OLD_DATA &&
               (m->ss_Operation < REQUEST || m->ss_Operation > NETWORK_NOTICE)))
        return false;
    if (!get_session(sim, &dialog))
        return true;
    set_session(sim, false, 0);
    ALOGI("sim %d: code session ended, operation %x, type %d", sim, m->ss_Operation,
          m->ss_SrvType);
    if (m->ss_SrvType >= HAS_ERROR) {
        send_text(sim, TYPE_FAILED, m->ss_Operation, false, NULL);
    } else if (m->ss_SrvType >= HAS_OLD_DATA) {
        const SS_UssdInfo *info = &m->u.value_0xa;
        if (info->length || m->ss_Operation != NETWORK_NOTICE)
            send_text(sim, TYPE_TEXT, m->ss_Operation, m->ss_SrvType == HAS_OLD_DATA, info);
    } else {
        send_text(sim, TYPE_ENDED, m->ss_Operation, false, NULL);
    }
    return true;
}

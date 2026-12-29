/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Signal and registration.
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "modem.h"
#include "ril.h"

enum {
    ELEMENT_SELECTION_MODE = 0x803,
    ELEMENT_RNC = 0xe0a,
    ELEMENT_REGISTRATION = 0xe13,
};

/* MSRegStateInfo and MSRegInfo */
enum { REGISTERED_HOME = 1, REGISTRATION_DENIED = 3, REGISTERED_ROAMING = 5 };
enum { RAT_NONE = 0, RAT_GSM = 1, RAT_UMTS = 2, RAT_LTE = 3 };
enum { CAUSE_LIMITED = 0x22 };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    MSRegInfo voice, data; /* the last notifications */
    Uas_Conn_Info umts;
    int rat;
} states[SIM_COUNT_MAX];

static bool is_registered(int state)
{
    /* also when it is denied: emergency calls are possible */
    return state == REGISTERED_HOME || state == REGISTERED_ROAMING ||
           state == REGISTRATION_DENIED;
}

void on_registration(int sim, bool data, const void *content)
{
    const MSRegInfo *info = content;
    if (!info)
        return;
    pthread_mutex_lock(&lock);
    if (data)
        states[sim].data = *info;
    else
        states[sim].voice = *info;
    states[sim].rat = info->msNetworkInfo.rat;
    pthread_mutex_unlock(&lock);
    send_event(RIL_UNSOL_RESPONSE_VOICE_NETWORK_STATE_CHANGED, NULL, 0, sim);
}

void on_3g_state(int sim, const void *content)
{
    if (!content)
        return;
    pthread_mutex_lock(&lock);
    memcpy(&states[sim].umts, content, sizeof(states[sim].umts));
    pthread_mutex_unlock(&lock);
    send_event(RIL_UNSOL_RESPONSE_VOICE_NETWORK_STATE_CHANGED, NULL, 0, sim);
}

/* The RIL technology */
static int get_technology(int sim, int rat)
{
    /* what the cell supports: _c GPRS, _10 EDGE, _18 HSDPA, _1c HSUPA */
    const MSNetworkInfo *n = &states[sim].voice.msNetworkInfo;
    const Uas_Conn_Info *u = &states[sim].umts;
    switch (rat) {
    case RAT_GSM:
        if (n->msNetAccess_10 == 1)
            return 2; /* EDGE */
        return n->msNetAccess_c == 1 ? 1 : 16; /* GPRS, GSM */
    case RAT_UMTS:
        if (u->is_64QAM_DL_allocated == 1)
            return 15; /* HSPA+ */
        if (n->msNetAccess_18 == 1 || u->hsdpa_ch_allocated == 1)
            return n->msNetAccess_1c == 1 || u->hsupa_ch_allocated == 1 ? 11 : 9;
        return u->hsupa_ch_allocated == 1 ? 10 : 3;
    case RAT_LTE:
        return 14;
    }
    return 0;
}

void get_registration(const struct request *request)
{
    bool data = request->number == RIL_REQUEST_DATA_REGISTRATION_STATE;
    MSRegStateInfo info;
    uint16_t rnc;
    char text[7][12];
    char *fields[15] = { NULL };

    if (!modem_get_element(request->sim, ELEMENT_REGISTRATION, &info, sizeof(info))) {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    uint32_t cell = info.cell_id;
    if (info.rat == RAT_UMTS &&
        modem_get_element(request->sim, ELEMENT_RNC, &rnc, sizeof(rnc)))
        cell |= rnc << 16;

    pthread_mutex_lock(&lock);
    states[request->sim].rat = info.rat;
    int voice_state = info.msRegState_0, data_state = info.msRegState_4;
    if ((voice_state == REGISTRATION_DENIED &&
         states[request->sim].voice.networkCause == CAUSE_LIMITED) || info.changing_rat_band == 1)
        voice_state = REGISTERED_HOME;
    if (info.rat == RAT_LTE)
        voice_state = data_state;
    bool registered = is_registered(voice_state) || is_registered(data_state);
    int technology = registered ? get_technology(request->sim, info.rat) : 0;
    int cause = data ? states[request->sim].data.netCause : states[request->sim].voice.netCause;
    if (!data && cause == 6)
        cause = 4;
    pthread_mutex_unlock(&lock);

    int state = data ? data_state : voice_state;
    bool denied = state == REGISTRATION_DENIED;
    /* 13: denied, but emergency calls are possible */
    snprintf(text[0], sizeof(text[0]), "%d", denied ? 13 : state);
    snprintf(text[1], sizeof(text[1]), "%x", info.lac);
    snprintf(text[2], sizeof(text[2]), "%x", cell);
    snprintf(text[3], sizeof(text[3]), "%d", technology);
    snprintf(text[4], sizeof(text[4]), "%d", cause);
    fields[0] = text[0];
    if (data ? state == REGISTERED_HOME || state == REGISTERED_ROAMING : registered) {
        fields[1] = text[1];
        fields[2] = text[2];
    }
    fields[3] = text[3];
    if (data) {
        if (denied)
            fields[4] = text[4];
        fields[5] = "3"; /* connections at the same time */
        answer(request, RIL_E_SUCCESS, fields, 6 * sizeof(fields[0]));
    } else {
        fields[7] = "0"; /* no concurrent services */
        if (denied)
            fields[13] = text[4];
        answer(request, RIL_E_SUCCESS, fields, 15 * sizeof(fields[0]));
    }
}

static void convert_signal(RIL_SignalStrength_v6 *signal, int rat, int level, int quality)
{
    memset(signal, 0, sizeof(*signal));
    /* wanted: (dBm + 113) / 2 */
    if (level == 0xff || rat == RAT_NONE) {
        level = 99;
    } else {
        level = (level + (rat == RAT_GSM ? 3 : -7)) / 2;
        level = level < 0 ? 0 : level > 31 ? 31 : level;
    }
    signal->GW_SignalStrength.signalStrength = level;
    signal->GW_SignalStrength.bitErrorRate = rat == RAT_GSM && quality <= 7 ? quality : 99;
    signal->LTE_SignalStrength.signalStrength = 99;
    signal->LTE_SignalStrength.rsrp = 0x7fffffff;
    signal->LTE_SignalStrength.rsrq = 0x7fffffff;
    signal->LTE_SignalStrength.rssnr = 0x7fffffff;
    signal->LTE_SignalStrength.cqi = 0x7fffffff;
}

static int get_rat(int sim)
{
    pthread_mutex_lock(&lock);
    int rat = states[sim].rat;
    pthread_mutex_unlock(&lock);
    return rat;
}

/* Nothing changes: Android still wants the signal and the network when it is off */
void set_screen_state(const struct request *request)
{
    answer(request, RIL_E_SUCCESS, NULL, 0);
}

/* The notifications come always */
void set_location_updates(const struct request *request)
{
    answer(request, RIL_E_SUCCESS, NULL, 0);
}

void on_signal(int sim, const void *content)
{
    const RxSignalInfo *info = content;
    RIL_SignalStrength_v6 signal;
    int rat = get_rat(sim);
    if (!info || rat == RAT_NONE)
        return;
    convert_signal(&signal, rat, info->rssi, info->qual);
    send_event(RIL_UNSOL_SIGNAL_STRENGTH, &signal, sizeof(signal), sim);
}

void get_signal_strength(const struct request *request)
{
    struct modem_question q;
    RIL_SignalStrength_v6 signal;
    const PhoneCtrlApi_GetRxSignalInfo_Rsp *info;

    if (!MODEM_ASK(&q, request->sim, 0x4049, PhoneCtrlApi_GetRxSignalInfo) || !(info = q.data)) {
        modem_end(&q);
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    convert_signal(&signal, get_rat(request->sim), info->RxLev, info->RxQual);
    modem_end(&q);
    answer(request, RIL_E_SUCCESS, &signal, sizeof(signal));
}

/* Of the network: the modem has the digits in the order in which networks send them */
void write_plmn(char out[PLMN_TEXT_SIZE], uint16_t mcc, uint8_t mnc)
{
    int digit1 = mcc >> 8 & 15, digit2 = mcc >> 12, digit3 = mcc & 15;
    int mnc3 = mcc >> 4 & 15; /* 15: the mobile network code has two digits */
    int country = mcc & 0xf0f; /* without the second digit */
    /* in North America there are three */
    if (mnc3 == 15 && ((digit2 == 1 && (country & 0xf00) == 0x300 && digit3 <= 6) ||
                       (digit2 == 0 && country == 0x302)))
        mnc3 = 0;
    if (mnc3 == 15)
        snprintf(out, PLMN_TEXT_SIZE, "%X%X%X%X%X", digit1, digit2, digit3, mnc & 15, mnc >> 4);
    else
        snprintf(out, PLMN_TEXT_SIZE, "%X%X%X%X%X%X", digit1, digit2, digit3, mnc & 15, mnc >> 4,
                 mnc3);
}


/* In UTF-8; false: the network has not sent one */
bool read_name(char out[NAME_TEXT_SIZE], const PLMN_NAME *name)
{
    int size = name->name_size > NAME_MAX_BYTES ? NAME_MAX_BYTES : name->name_size, n = 0;
    if (name->alpha_CODING == 0) {
        for (int i = 0; i < size && name->data[i]; i++)
            out[n++] = name->data[i] < 0x80 ? name->data[i] : '?';
    } else {
        for (int i = 0; i + 1 < size; i += 2) {
            int c = name->data[i] << 8 | name->data[i + 1];
            if (!c)
                break;
            if (c < 0x80) {
                out[n++] = c;
            } else if (c < 0x800) {
                out[n++] = 0xc0 | c >> 6;
                out[n++] = 0x80 | (c & 0x3f);
            } else {
                out[n++] = 0xe0 | c >> 12;
                out[n++] = 0x80 | (c >> 6 & 0x3f);
                out[n++] = 0x80 | (c & 0x3f);
            }
        }
    }
    out[n] = 0;
    return n > 0;
}

void get_operator(const struct request *request)
{
    MSRegStateInfo info;
    char number[7], long_name[NAME_TEXT_SIZE], short_name[NAME_TEXT_SIZE];
    char *fields[3] = { NULL, NULL, number };

    if (!modem_get_element(request->sim, ELEMENT_REGISTRATION, &info, sizeof(info))) {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    int state = info.msRegState_0;
    if (info.changing_rat_band && !info.mcc && !info.mnc) {
        /* between two cells: the last network */
        info.mcc = info.msState.plmnId.mcc;
        info.mnc = info.msState.plmnId.mnc;
        info.lac = info.msState.lac;
        state = REGISTERED_HOME;
    } else if (!is_registered(state) && !info.changing_rat_band) {
        answer(request, RIL_E_OP_NOT_ALLOWED_BEFORE_REG_TO_NW, NULL, 0);
        return;
    }
    write_plmn(number, info.mcc, info.mnc);

    struct modem_question q;
    const NetRegApi_GetPLMNNameByCode_Rsp *names;
    if (state != REGISTRATION_DENIED &&
        MODEM_ASK(&q, request->sim, 0x4043, NetRegApi_GetPLMNNameByCode, info.mcc, info.mnc,
                  info.lac, 0) && (names = q.data)) {
        if (read_name(long_name, &names->plmn_NAME_0))
            fields[0] = long_name;
        if (read_name(short_name, &names->plmn_NAME_4c))
            fields[1] = short_name;
    }
    if (state != REGISTRATION_DENIED)
        modem_end(&q);
    answer(request, RIL_E_SUCCESS, fields, sizeof(fields));
}

void on_time(int sim, const void *content)
{
    const TimeZoneDate *t = content;
    char text[40];
    if (!t)
        return;
    /* the time is that of Greenwich, the zone in quarters of an hour */
    snprintf(text, sizeof(text), "%02d/%02d/%02d,%02d:%02d:%02d%c%02d,%d", t->rtcTime.Year % 100,
             t->rtcTime.Month, t->rtcTime.Day, t->rtcTime.Hour, t->rtcTime.Min, t->rtcTime.Sec,
             t->value < 0 ? '-' : '+', t->value < 0 ? -t->value : t->value, t->dstAdjust);
    send_event(RIL_UNSOL_NITZ_TIME_RECEIVED, text, strlen(text), sim);
}

void get_selection_mode(const struct request *request)
{
    int32_t mode;
    if (modem_get_element(request->sim, ELEMENT_SELECTION_MODE, &mode, sizeof(mode)))
        answer_number(request, mode != 0 && mode != 5); /* these are automatic */
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
}

bool has_data_network(int sim)
{
    MSRegStateInfo info;
    return modem_get_element(sim, ELEMENT_REGISTRATION, &info, sizeof(info)) &&
           is_registered(info.msRegState_4);
}

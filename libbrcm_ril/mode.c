/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which SIM has mobile data, and what kinds of networks are used. The modem can
 * do data and 3G only for one of them.
 */
#define LOG_TAG "RIL"

#include <cutils/properties.h>
#include <log/log.h>
#include <pthread.h>

#include "modem.h"
#include "ril.h"

/* The modem keeps this when rild restarts */
#define PROPERTY_DATA_SIM "ril.data.sim"

enum { ELEMENT_NETWORKS = 0xd03 };

enum { CLASS_WITH_DATA = 1, CLASS_WITHOUT_DATA = 3 };
enum { NETWORK_GSM = 0, NETWORK_BOTH = 2, NETWORK_UMTS = 3 };
enum { BAND_ANY = 0 };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int data_sim;
static int wanted[SIM_COUNT_MAX] = { PREF_NET_TYPE_GSM_WCDMA, PREF_NET_TYPE_GSM_WCDMA };

static int get_network(int sim)
{
    if (sim != data_sim || wanted[sim] == PREF_NET_TYPE_GSM_ONLY)
        return NETWORK_GSM;
    return wanted[sim] == PREF_NET_TYPE_WCDMA ? NETWORK_UMTS : NETWORK_BOTH;
}

static bool send_networks(int first, int second)
{
    struct modem_question q;
    modem_begin(&q, 0, 0x218);
    q.notification = true;
    q.any_sim = true; /* it comes for the SIM that changes */
    q.timeout = 180;  /* the modem may finish a search for networks first */
    CAPI2_NetRegApi_SetSupportedRATandBand(&q.client, first, BAND_ANY, second, BAND_ANY);
    bool ok = modem_wait(&q);
    modem_end(&q);
    if (!ok)
        ALOGE("networks %d and %d not set", first, second);
    return ok;
}

/* With the lock */
static bool set_networks(void)
{
    int first = get_network(0), second = get_network(1);
    int32_t networks[SIM_COUNT_MAX]; /* what the modem has */
    for (int i = 0; i < SIM_COUNT_MAX; i++) {
        if (!modem_get_element(i, ELEMENT_NETWORKS, &networks[i], sizeof(networks[i])))
            return false;
    }
    if (first == networks[0] && second == networks[1])
        return true;
    /* 3G cannot move directly from one to the other */
    if (first != networks[0] && second != networks[1] &&
        !send_networks(NETWORK_GSM, NETWORK_GSM))
        return false;
    return send_networks(first, second);
}

/* With the lock */
static bool set_data_sim(int sim)
{
    if (!TELL_AND_WAIT(1 - sim, 0x219, NetRegApi_SetMSClass, CLASS_WITHOUT_DATA) ||
        !TELL_AND_WAIT(sim, 0x219, NetRegApi_SetMSClass, CLASS_WITH_DATA))
        return false;
    TELL(sim, 0x44ef, PdpApi_SetPDPNWIControlFlag, 1);
    data_sim = sim;
    property_set(PROPERTY_DATA_SIM, sim ? "1" : "0");
    return true;
}

void start_networks(bool is_restart)
{
    pthread_mutex_lock(&lock);
    if (is_restart) {
        data_sim = property_get_int32(PROPERTY_DATA_SIM, 0) == 1;
    } else {
        set_data_sim(0);
        TELL(0, 0x46bd, PhoneCtrlApi_SetPagingStatus, 0);
        set_networks();
    }
    pthread_mutex_unlock(&lock);
}

/* The first SIM is only switched off when the other one is allowed */
void allow_data(const struct request *request)
{
    int sim = request->sim;
    bool ok = true;

    if (*(const int *)request->data) {
        pthread_mutex_lock(&lock);
        if (sim != data_sim) {
            forget_connections(1 - sim);
            ok = set_data_sim(sim);
            set_networks(); /* without 3G there is still data */
            ALOGI("sim %d: %s data", sim, ok ? "has" : "cannot have");
        }
        pthread_mutex_unlock(&lock);
    }
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

void set_network_type(const struct request *request)
{
    int type = *(const int *)request->data;
    pthread_mutex_lock(&lock);
    int old = wanted[request->sim];
    wanted[request->sim] = type == PREF_NET_TYPE_GSM_ONLY || type == PREF_NET_TYPE_WCDMA ?
                               type : PREF_NET_TYPE_GSM_WCDMA; /* no others */
    bool ok = set_networks();
    if (!ok)
        wanted[request->sim] = old;
    pthread_mutex_unlock(&lock);
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

void get_network_type(const struct request *request)
{
    pthread_mutex_lock(&lock);
    int type = wanted[request->sim];
    pthread_mutex_unlock(&lock);
    answer_number(request, type);
}

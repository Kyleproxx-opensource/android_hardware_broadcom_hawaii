/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The SIM card.
 */
#include <string.h>

#include "modem.h"
#include "ril.h"

/* What the modem says about the card */
enum {
    CARD_READY = 0,
    CARD_PIN1 = 1,
    CARD_PUK1 = 2,
    CARD_LOCKED_NETWORK = 3,
    CARD_LOCKED_CORPORATE = 4,
    CARD_PIN2 = 5,
    CARD_PUK2 = 6,
    CARD_LOCKED_FIRST = 7,
    CARD_LOCKED_LAST = 14,
    CARD_NOT_READY = 15,
    CARD_ABSENT = 16,
    CARD_PUK1_BLOCKED = 18,
    CARD_PUK2_BLOCKED = 19,
};

enum { APP_UNKNOWN = -1, APP_SIM = 0, APP_USIM = 1 };

static int app_types[SIM_COUNT_MAX] = { APP_UNKNOWN, APP_UNKNOWN };
static bool isim_active[SIM_COUNT_MAX];
int isim_sockets[SIM_COUNT_MAX] = { -1, -1 };

void on_sim_detected(int sim, const void *content)
{
    const int32_t *type = content;
    if (!type)
        return;
    app_types[sim] = *type;
    isim_active[sim] = false;
    isim_sockets[sim] = -1;
    run_later(sim, MAIN, read_emergency_numbers, NULL, 0);
    send_event(RIL_UNSOL_RESPONSE_SIM_STATUS_CHANGED, NULL, 0, sim);
}

bool is_usim(int sim)
{
    return app_types[sim] == APP_USIM;
}

/*
 * The application for calls over IP. When it is already active, for example
 * from before rild was restarted, the modem does not answer.
 */
static bool activate_isim(int sim)
{
    struct modem_question q;

    if (isim_active[sim])
        return true;
    modem_begin(&q, sim, 0xc65);
    q.timeout = 3;
    CAPI2_ISimApi_ActivateIsimAppli(&q.client);
    modem_wait(&q);
    const ISIM_ACTIVATE_RSP *result = q.result ? NULL : q.data;
    if (result && !result->simAccess)
        isim_sockets[sim] = result->socket_id;
    isim_active[sim] = !q.done || (result && !result->simAccess);
    modem_end(&q);
    return isim_active[sim];
}

/* A yes or no answer; false when there is none */
#define ASK_FLAG(flag, sim, answer, function, ...) ({ \
    struct modem_question q_; \
    bool ok_ = MODEM_ASK(&q_, sim, answer, function, ##__VA_ARGS__) && q_.data; \
    if (ok_) \
        flag = *(const uint8_t *)q_.data == 1; \
    modem_end(&q_); \
    ok_; \
})

void get_sim_status(const struct request *request)
{
    int sim = request->sim;
    struct modem_question q;
    RIL_CardStatus_v6 card;
    RIL_AppStatus *app = &card.applications[0];
    bool pin1 = false, pin2 = false, pin2_blocked = false, puk2_blocked = false, isim = false;
    int status = CARD_ABSENT;

    bool ok = MODEM_ASK(&q, sim, 0x408d, SimApi_GetPinStatus) && q.data;
    if (ok)
        status = *(const int32_t *)q.data;
    modem_end(&q);

    memset(&card, 0, sizeof(card));
    card.gsm_umts_subscription_app_index = -1;
    card.cdma_subscription_app_index = -1;
    card.ims_subscription_app_index = -1;
    if (status == CARD_ABSENT) {
        card.card_state = RIL_CARDSTATE_ABSENT;
        answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, &card, sizeof(card));
        return;
    }

    /* 1: PIN2 */
    if (!ASK_FLAG(pin1, sim, 0x405b, SimApi_IsPINRequired) ||
        !ASK_FLAG(puk2_blocked, sim, 0x4067, SimApi_IsPUKBlocked, 1) ||
        !ASK_FLAG(pin2_blocked, sim, 0x4065, SimApi_IsPINBlocked, 1) ||
        !ASK_FLAG(pin2, sim, 0x4063, SimApi_IsOperationRestricted) ||
        !ASK_FLAG(isim, sim, 0x4307, ISimApi_IsIsimSupported)) {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }

    card.card_state = RIL_CARDSTATE_PRESENT;
    card.gsm_umts_subscription_app_index = 0;
    card.num_applications = 1;
    app->app_type = app_types[sim] == APP_SIM ? RIL_APPTYPE_SIM :
                    app_types[sim] == APP_USIM ? RIL_APPTYPE_USIM : RIL_APPTYPE_UNKNOWN;
    app->pin1 = pin1 ? RIL_PINSTATE_ENABLED_VERIFIED : RIL_PINSTATE_DISABLED;
    app->perso_substate = RIL_PERSOSUBSTATE_UNKNOWN;
    switch (status) {
    case CARD_READY:
    case CARD_PIN2:
    case CARD_PUK2:
    case CARD_PUK2_BLOCKED:
        app->app_state = RIL_APPSTATE_READY;
        app->perso_substate = RIL_PERSOSUBSTATE_READY;
        break;
    case CARD_PIN1:
        app->app_state = RIL_APPSTATE_PIN;
        app->pin1 = RIL_PINSTATE_ENABLED_NOT_VERIFIED;
        break;
    case CARD_PUK1:
        app->app_state = RIL_APPSTATE_PUK;
        app->pin1 = RIL_PINSTATE_ENABLED_BLOCKED;
        break;
    case CARD_PUK1_BLOCKED:
        app->app_state = RIL_APPSTATE_PUK;
        app->pin1 = RIL_PINSTATE_ENABLED_PERM_BLOCKED;
        break;
    case CARD_NOT_READY:
        app->app_state = RIL_APPSTATE_DETECTED;
        break;
    default:
        if (status == CARD_LOCKED_NETWORK || status == CARD_LOCKED_CORPORATE ||
            (status >= CARD_LOCKED_FIRST && status <= CARD_LOCKED_LAST)) {
            app->app_state = RIL_APPSTATE_SUBSCRIPTION_PERSO;
            app->perso_substate = RIL_PERSOSUBSTATE_SIM_NETWORK;
        } else {
            app->app_state = RIL_APPSTATE_UNKNOWN;
        }
    }
    app->pin2 = puk2_blocked ? RIL_PINSTATE_ENABLED_PERM_BLOCKED :
                pin2_blocked ? RIL_PINSTATE_ENABLED_BLOCKED :
                pin2 ? RIL_PINSTATE_ENABLED_VERIFIED : RIL_PINSTATE_DISABLED;

    if (isim && activate_isim(sim)) {
        card.ims_subscription_app_index = card.num_applications++;
        app = &card.applications[card.ims_subscription_app_index];
        app->app_type = RIL_APPTYPE_ISIM;
        app->app_state = RIL_APPSTATE_READY;
        app->pin1 = RIL_PINSTATE_DISABLED;
        app->pin2 = RIL_PINSTATE_DISABLED;
    }
    answer(request, RIL_E_SUCCESS, &card, sizeof(card));
}

void get_imsi(const struct request *request)
{
    struct modem_question q;
    char imsi[17] = "";
    if (MODEM_ASK(&q, request->sim, 0x4091, SimApi_GetIMSI) && q.data)
        memcpy(imsi, q.data, sizeof(imsi) - 1);
    modem_end(&q);
    if (imsi[0])
        answer_text(request, imsi);
    else
        answer(request, RIL_E_SIM_ABSENT, NULL, 0);
}

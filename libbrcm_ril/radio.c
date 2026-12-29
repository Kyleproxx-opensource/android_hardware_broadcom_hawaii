/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The modem's settings at the start, and switching the radio on and off.
 */
#define LOG_TAG "RIL"

#include <cutils/properties.h>
#include <log/log.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "modem.h"
#include "ril.h"

#define REQUEST(name, ...) void CAPI2_##name(struct capi2_client *client, ##__VA_ARGS__)
REQUEST(CcApi_SetElement, int32_t element, const CcApi_CompareObject *compare,
        const CcApi_ElementValue *value);
REQUEST(MsDbApi_SetElementEx, uint8_t count, const MS_Element *elements);
REQUEST(SatkApi_SetTermProfile, const uint8_t *profile, uint8_t size);
#undef REQUEST

/* Is set to 1 when the modem has its settings; it keeps them when rild restarts */
#define PROPERTY_STARTED "ril.modem.started"

enum {
    ELEMENT_CLASSMARK = 0xb01,
    ELEMENT_TIME_ZONE = 0x602,
    ELEMENT_ATTACH_DATA = 0x816,
    CALL_ELEMENT_WIDEBAND = 6,
};

/* 0: one that may have mobile data, 1: only calls and messages */
enum { SIM_WITH_DATA = 0, SIM_WITHOUT_DATA = 1 };
enum { CLASS_WITH_DATA = 1, CLASS_WITHOUT_DATA = 3 };

enum { NETWORK_GSM = 0, NETWORK_GSM_AND_UMTS = 2 };
enum { BAND_ANY = 0 };

enum { CARD_OFF = 0, CARD_ON = 2 };
enum { CARD_RESULT_GOOD = 0, CARD_RESULT_RETRY = 2, CARD_RESULT_WAS_OFF = 3 };

static bool has_imei[SIM_COUNT_MAX];
static RIL_RadioState states[SIM_COUNT_MAX] = {
    RADIO_STATE_UNAVAILABLE, RADIO_STATE_UNAVAILABLE,
};

RIL_RadioState get_radio_state(int sim)
{
    return __atomic_load_n(&states[sim], __ATOMIC_SEQ_CST);
}

static void set_radio_state(int sim, RIL_RadioState state)
{
    if (__atomic_exchange_n(&states[sim], state, __ATOMIC_SEQ_CST) != state)
        send_event(RIL_UNSOL_RESPONSE_RADIO_STATE_CHANGED, NULL, 0, sim);
}

/* For questions where only the answer itself matters */
#define TELL(sim, answer, function, ...) ({ \
    struct modem_question q_; \
    bool ok_ = MODEM_ASK(&q_, sim, answer, function, ##__VA_ARGS__); \
    modem_end(&q_); \
    if (!ok_) \
        ALOGE("sim %d: %s failed", sim, #function); \
    ok_; \
})

#define TELL_AND_WAIT(sim, answer, function, ...) ({ \
    struct modem_question q_; \
    bool ok_ = MODEM_ASK_NOTIFICATION(&q_, sim, answer, function, ##__VA_ARGS__); \
    modem_end(&q_); \
    if (!ok_) \
        ALOGE("sim %d: %s failed", sim, #function); \
    ok_; \
})

static bool radio_off(int sim)
{
    return TELL_AND_WAIT(sim, 0x4, PhoneCtrlApi_ProcessNoRfReq);
}

static void set_elements(int sim)
{
    static const struct { int element, value; } flags[] = {
        { 0x511, 0 }, { 0x80d, 1 }, { 0x402, 1 }, { 0x405, 1 }, { 0x501, 1 }, { 0x50d, 1 },
        { 0x10a, 1 }, { 0x901, 0 }, { 0x1001, 1 }, { 0xf0f, 1 }, { 0x100a, 0 }, { 0x100c, 1 },
        { 0x510, 0 }, { 0x827, 0 } /* only SIM 1 */,
    };
    const int flag_count = sizeof(flags) / sizeof(flags[0]) - (sim == 0 ? 0 : 1);
    MS_Element *elements = calloc(flag_count + 2, sizeof(*elements));
    if (!elements)
        return;
    int n = 0;
    for (; n < flag_count; n++) {
        elements[n].ms_Element = flags[n].element;
        elements[n].u.value_0x511 = flags[n].value;
    }
    elements[n].ms_Element = 0x50a;
    elements[n++].u.value_0x50a = 2;

    /* only what is marked as updated changes */
    NVRAMClassmark *classmark = &elements[n].u.value_0xb01;
    elements[n++].ms_Element = ELEMENT_CLASSMARK;
    classmark->gasConfigParam.random_l2_fill_bits_updated = 1;
    classmark->gasConfigParam.random_l2_fill_bits = 1;
    classmark->nasConfigParam.r7_qos_ext_updated = 1;
    classmark->nasConfigParam.u2_sor_support_updated = 1;
    classmark->nasConfigParam.u2_sor_support = 1;

    TELL(sim, 0x46fd, MsDbApi_SetElementEx, n, elements);
    free(elements);
}

/* Which SIM may have 3G and data: the modem can do both only for one */
static void set_networks(void)
{
    TELL_AND_WAIT(SIM_WITHOUT_DATA, 0x219, NetRegApi_SetMSClass, CLASS_WITHOUT_DATA);
    TELL_AND_WAIT(SIM_WITH_DATA, 0x219, NetRegApi_SetMSClass, CLASS_WITH_DATA);
    TELL(SIM_WITH_DATA, 0x44ef, PdpApi_SetPDPNWIControlFlag, 1);
    TELL(0, 0x46bd, PhoneCtrlApi_SetPagingStatus, 0);
    TELL_AND_WAIT(0, 0x218, NetRegApi_SetSupportedRATandBand, NETWORK_GSM_AND_UMTS, BAND_ANY,
                  NETWORK_GSM, BAND_ANY);
}

static void set_events(int sim)
{
    /* what may wait while the phone sleeps, most of it about signal and cells */
    static const uint16_t messages[] = {
        0x204, 0xd86, 0x2413, 0x2000, 0x2414, 0x3e02, 0x2011, 0x2153, 0x216, 0x2423, 0x2424,
        0x201, 0x210,
    };
    struct modem_question q;
    modem_begin(&q, sim, 0x4115);
    CAPI2_SYS_SetFilteredEventMask(q.client.transaction, q.client.id, messages,
                                   sizeof(messages) / sizeof(messages[0]), 2);
    modem_wait(&q);
    modem_end(&q);
    TELL(sim, 0x4117, PhoneCtrlApi_SetRssiThreshold, 7, 20, 7, 20);
    TELL(sim, 0x46cb, NetRegApi_SetTZUpdateMode, 4);
    modem_set_flag(sim, ELEMENT_TIME_ZONE, 1);
}

static void set_features(int sim)
{
    /* what this phone does for the SIM's programs, 3GPP TS 31.111 5.2 */
    static const uint8_t toolkit_profile[] = {
        0xff, 0xff, 0xff, 0xff, 0x7f, 0x91, 0x00, 0xdf, 0xff, 0x00,
        0x00, 0x00, 0x00, 0x10, 0x20, 0xa6, 0x80, 0xeb, 0x00, 0x00,
        0x00, 0x02, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08,
    };
    static const uint32_t wideband = 1;
    NVRAMClassmark classmark;

    TELL(sim, 0x46a5, CcApi_SetElement, CALL_ELEMENT_WIDEBAND, NULL,
         (const CcApi_ElementValue *)&wideband);
    TELL(sim, 0x43b1, SatkApi_SetTermProfile, toolkit_profile, sizeof(toolkit_profile));

    memset(&classmark, 0, sizeof(classmark));
    classmark.uasConfigParam.urrc_version_updated = 1;
    classmark.uasConfigParam.urrc_version = 7; /* 3GPP release */
    modem_set_element(sim, ELEMENT_CLASSMARK, &classmark, sizeof(classmark));
}

static int switch_card(int sim, int on, int mode)
{
    struct modem_question q;
    int result = -1;
    modem_begin(&q, sim, 0xc42);
    q.timeout = 10; /* an empty slot may give no answer */
    CAPI2_SimApi_PowerOnOffCard(&q.client, on, mode);
    if (modem_wait(&q) && q.data)
        result = ((const SIM_GENERIC_APDU_RES_INFO *)q.data)->sim_GENERIC_APDU_RESULT;
    modem_end(&q);
    return result;
}

/* The modem tells about a card only once, so rild needs it to look again */
static void restart_card(int sim)
{
    int result = switch_card(sim, CARD_OFF, 2);
    if (result != CARD_RESULT_GOOD && result != CARD_RESULT_WAS_OFF)
        return;
    sleep(2);
    for (int i = 0; i < 10; i++) {
        if (switch_card(sim, CARD_ON, 1) != CARD_RESULT_RETRY)
            return;
    }
}

void start_radio(void)
{
    for (int sim = 0; sim < SIM_COUNT_MAX; sim++)
        has_imei[sim] = start_imei(sim);

    if (property_get_bool(PROPERTY_STARTED, false)) {
        ALOGI("the modem has its settings");
        for (int sim = 0; sim < SIM_COUNT_MAX; sim++) {
            radio_off(sim);
            restart_card(sim);
        }
    } else {
        for (int sim = 0; sim < SIM_COUNT_MAX; sim++)
            set_elements(sim);
        set_networks();
        for (int sim = 0; sim < SIM_COUNT_MAX; sim++) {
            TELL(sim, 0x42e5, SmsApi_SetSmsReadStatusChangeMode, 0);
            int32_t attach = 1; /* to the data network, without waiting for a connection */
            modem_set_element(sim, ELEMENT_ATTACH_DATA, &attach, sizeof(attach));
            TELL(sim, 0x42d5, SmsApi_SetVMIndOnOff, 1);
            set_events(sim);
            set_features(sim);
        }
        TELL(0, 0x4013, PhoneCtrlApi_ProcessNoRfReq);
        property_set(PROPERTY_STARTED, "1");
    }
    for (int sim = 0; sim < SIM_COUNT_MAX; sim++)
        set_radio_state(sim, RADIO_STATE_OFF);
    ALOGI("the modem is ready");
}

static bool is_shutting_down(void)
{
    /* the first character tells whether it starts again */
    char value[PROPERTY_VALUE_MAX];
    return property_get("sys.shutdown.requested", value, "") > 0 && value[0] == '0';
}

void set_radio_power(const struct request *request)
{
    int sim = request->sim;
    bool on = *(const int *)request->data > 0;

    if (on && !has_imei[sim]) {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    bool ok = on ? TELL(sim, 0x4017, PhoneCtrlApi_ProcessPowerUpReq) : radio_off(sim);

    if (!on && is_shutting_down())
        switch_card(sim, CARD_OFF, 2);
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
    if (ok)
        set_radio_state(sim, on ? RADIO_STATE_ON : RADIO_STATE_OFF);
}

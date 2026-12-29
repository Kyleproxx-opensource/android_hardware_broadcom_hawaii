/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * PIN and PUK. Every wrong one costs an attempt, so none is sent twice.
 */
#include <string.h>

#include "modem.h"
#include "ril.h"

/* How the modem numbers them */
enum { PIN1 = 0, PIN2 = 1 };

/* Results of the modem */
enum { ACCESS_GOOD = 0, ACCESS_WRONG = 1, ACCESS_BLOCKED = 2, ACCESS_NOT_VERIFIED = 13 };

enum { LONGEST_PIN = 8 };

static bool copy_pin(uint8_t *out, const char *pin)
{
    size_t length = pin ? strlen(pin) : 0;
    if (!length || length > LONGEST_PIN)
        return false;
    memset(out, 0, LONGEST_PIN + 1);
    memcpy(out, pin, length);
    return true;
}

/* Of a question about a PIN; also ends it */
static RIL_Errno read_result(struct modem_question *q, bool asked)
{
    int result = asked && q->data ? *(const int32_t *)q->data : -1;
    modem_end(q);
    switch (result) {
    case ACCESS_GOOD:
        return RIL_E_SUCCESS;
    case ACCESS_WRONG:
    case ACCESS_BLOCKED:
    case ACCESS_NOT_VERIFIED:
        return RIL_E_PASSWORD_INCORRECT;
    }
    return RIL_E_GENERIC_FAILURE;
}

RIL_Errno verify_pin2(int sim, const char *pin2)
{
    struct modem_question q;
    CHVString pin;
    if (!copy_pin(pin.data, pin2))
        return RIL_E_PASSWORD_INCORRECT;
    return read_result(&q, MODEM_ASK(&q, sim, 0xc13, SimApi_SendVerifyChvReq, PIN2, &pin));
}

/* Which of the four numbers of attempts matters */
enum attempts { ATTEMPTS_PIN1, ATTEMPTS_PIN2, ATTEMPTS_PUK1, ATTEMPTS_PUK2 };

static void answer_with_attempts(const struct request *request, RIL_Errno error,
                                 enum attempts which)
{
    struct modem_question q;
    const PIN_ATTEMPT_RESULT *left;
    int count = -1; /* not known */

    if (MODEM_ASK(&q, request->sim, 0xc04, SimApi_SendRemainingPinAttemptReq) &&
        (left = q.data) && !left->simAccess) {
        count = which == ATTEMPTS_PIN1 ? left->pin1_attempt_left :
                which == ATTEMPTS_PIN2 ? left->pin2_attempt_left :
                which == ATTEMPTS_PUK1 ? left->puk1_attempt_left : left->puk2_attempt_left;
    }
    modem_end(&q);
    answer(request, error, &count, sizeof(count));
}

/* The strings of a request */
static const char *get_text(const struct request *request, size_t i)
{
    return i < request->size / sizeof(char *) ? ((const char *const *)request->data)[i] : NULL;
}

void enter_pin(const struct request *request)
{
    bool second = request->number == RIL_REQUEST_ENTER_SIM_PIN2;
    RIL_Errno error = RIL_E_PASSWORD_INCORRECT;
    struct modem_question q;
    CHVString pin;

    if (copy_pin(pin.data, get_text(request, 0)))
        error = read_result(&q, MODEM_ASK(&q, request->sim, 0xc13, SimApi_SendVerifyChvReq,
                                          second ? PIN2 : PIN1, &pin));
    answer_with_attempts(request, error, second ? ATTEMPTS_PIN2 : ATTEMPTS_PIN1);
    send_event(RIL_UNSOL_RESPONSE_SIM_STATUS_CHANGED, NULL, 0, request->sim);
}

void enter_puk(const struct request *request)
{
    bool second = request->number == RIL_REQUEST_ENTER_SIM_PUK2;
    RIL_Errno error = RIL_E_PASSWORD_INCORRECT;
    struct modem_question q;
    PUKString puk;
    CHVString pin;

    if (copy_pin(puk.data, get_text(request, 0)) && copy_pin(pin.data, get_text(request, 1)))
        error = read_result(&q, MODEM_ASK(&q, request->sim, 0xc14, SimApi_SendUnblockChvReq,
                                          second ? PIN2 : PIN1, &puk, &pin));
    answer_with_attempts(request, error, second ? ATTEMPTS_PUK2 : ATTEMPTS_PUK1);
    send_event(RIL_UNSOL_RESPONSE_SIM_STATUS_CHANGED, NULL, 0, request->sim);
}

void change_pin(const struct request *request)
{
    bool second = request->number == RIL_REQUEST_CHANGE_SIM_PIN2;
    RIL_Errno error = RIL_E_PASSWORD_INCORRECT;
    struct modem_question q;
    CHVString old, new;

    if (copy_pin(old.data, get_text(request, 0)) && copy_pin(new.data, get_text(request, 1)))
        error = read_result(&q, MODEM_ASK(&q, request->sim, 0xc12, SimApi_SendChangeChvReq,
                                          second ? PIN2 : PIN1, &old, &new));
    answer_with_attempts(request, error, second ? ATTEMPTS_PIN2 : ATTEMPTS_PIN1);
}

/* 3GPP TS 27.007 7.4: SC asks for the PIN at start, FD allows only some numbers */
void get_lock(const struct request *request)
{
    const char *lock = get_text(request, 0);
    struct modem_question q;
    bool ok;

    if (is_barring(request)) {
        get_barring(request);
        return;
    }
    if (lock && !strcmp(lock, "SC")) {
        ok = MODEM_ASK(&q, request->sim, 0x405b, SimApi_IsPINRequired);
    } else if (lock && !strcmp(lock, "FD")) {
        ok = MODEM_ASK(&q, request->sim, 0x4063, SimApi_IsOperationRestricted);
    } else {
        answer(request, RIL_E_REQUEST_NOT_SUPPORTED, NULL, 0);
        return;
    }
    bool locked = ok && q.data && *(const uint8_t *)q.data;
    ok = ok && q.data;
    modem_end(&q);
    if (ok)
        answer_number(request, locked);
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
}

void set_lock(const struct request *request)
{
    const char *lock = get_text(request, 0), *on_text = get_text(request, 1);
    bool on = on_text && !strcmp(on_text, "1");
    bool sc = lock && !strcmp(lock, "SC"), fd = lock && !strcmp(lock, "FD");
    RIL_Errno error = RIL_E_PASSWORD_INCORRECT;
    struct modem_question q;
    CHVString pin;

    if (is_barring(request)) {
        set_barring(request);
        return;
    }
    if (!sc && !fd) {
        answer(request, RIL_E_REQUEST_NOT_SUPPORTED, NULL, 0);
        return;
    }
    if (copy_pin(pin.data, get_text(request, 2))) {
        bool asked = sc ? MODEM_ASK(&q, request->sim, 0xc11, SimApi_SendSetChv1OnOffReq, &pin, on) :
                          MODEM_ASK(&q, request->sim, 0xc10, SimApi_SendSetOperStateReq,
                                    on ? 1 : 2, &pin);
        error = read_result(&q, asked);
    }
    answer_with_attempts(request, error, sc ? ATTEMPTS_PIN1 : ATTEMPTS_PIN2);
}

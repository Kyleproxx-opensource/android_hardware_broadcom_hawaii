/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The version and the numbers of the phone.
 */
#include <stdio.h>
#include <string.h>

#include "modem.h"
#include "ril.h"

enum { ELEMENT_IMEI = 0x81b, ELEMENT_SOFTWARE_VERSION = 0x81c };

void get_baseband_version(const struct request *request)
{
    struct modem_question q;
    modem_begin(&q, request->sim, 0x4109);
    CAPI2_SYSPARM_GetSWVersion(q.client.transaction, q.client.id);
    if (modem_wait(&q) && q.data)
        answer_text(request, q.data);
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
    modem_end(&q);
}

void get_imei(const struct request *request)
{
    struct modem_question q;
    char imei[17] = "";
    if (MODEM_ASK(&q, request->sim, 0x46f7, SYSPARM_GetImeiString, request->sim) && q.data)
        memcpy(imei, q.data, sizeof(imei) - 1);
    modem_end(&q);
    if (imei[0])
        answer_text(request, imei);
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
}

void get_imeisv(const struct request *request)
{
    char version[3] = "";
    if (modem_get_element(request->sim, ELEMENT_SOFTWARE_VERSION, version, 2))
        answer_text(request, version);
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
}

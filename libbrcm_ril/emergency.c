/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The emergency numbers: those of the SIM card, and those that always work,
 * 3GPP TS 22.101 10.1.1. Android gets them in a property.
 */
#define LOG_TAG "RIL"

#include <cutils/properties.h>
#include <log/log.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "modem.h"
#include "ril.h"

enum { FILE_EMERGENCY_NUMBERS = 0x6fb7, DIGIT_BYTES = 3 };

#define ALWAYS "112,911"
#define WITHOUT_SIM ALWAYS ",000,08,110,118,119,999"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char lists[SIM_COUNT_MAX][PROPERTY_VALUE_MAX] = { WITHOUT_SIM, WITHOUT_SIM };

static bool contains(const char *list, const char *number)
{
    size_t length = strlen(number);
    for (const char *s = list; s; s = strchr(s, ',')) {
        s += *s == ',';
        if (length && strcspn(s, ",") == length && !strncmp(s, number, length))
            return true;
    }
    return false;
}

static void add_number(char *list, const uint8_t *digits)
{
    char number[2 * DIGIT_BYTES + 1];
    int n = 0;
    for (; n < 2 * DIGIT_BYTES; n++) {
        int digit = digits[n / 2] >> (n % 2 * 4) & 0xf;
        if (digit > 9)
            break;
        number[n] = '0' + digit;
    }
    number[n] = 0;
    if (n && !contains(list, number) && strlen(list) + 1 + n < PROPERTY_VALUE_MAX) {
        strcat(list, ",");
        strcat(list, number);
    }
}

void read_emergency_numbers(const struct request *request)
{
    int sim = request->sim, count = 0;
    char list[PROPERTY_VALUE_MAX] = ALWAYS, name[PROPERTY_KEY_MAX] = "ril.ecclist";
    uint8_t data[255];

    if (is_usim(sim)) { /* one in each record, with a name */
        int records = 0;
        int size = get_sim_record_size(sim, FILE_EMERGENCY_NUMBERS, DIRECTORY_GSM, &records);
        for (; count < records && size >= DIGIT_BYTES; count++) {
            if (access_sim_file(sim, COMMAND_READ_RECORD, FILE_EMERGENCY_NUMBERS, DIRECTORY_GSM,
                                count + 1, 4, size, data) < DIGIT_BYTES)
                break;
            add_number(list, data);
        }
    } else {
        int size = access_sim_file(sim, COMMAND_READ_BINARY, FILE_EMERGENCY_NUMBERS,
                                   DIRECTORY_GSM, 0, 0, 5 * DIGIT_BYTES, data);
        for (; (count + 1) * DIGIT_BYTES <= size; count++)
            add_number(list, &data[count * DIGIT_BYTES]);
    }
    if (!count) /* it has none, or could not be read: better too many */
        strcpy(list, WITHOUT_SIM);

    pthread_mutex_lock(&lock);
    strcpy(lists[sim], list);
    pthread_mutex_unlock(&lock);
    if (sim)
        snprintf(name, sizeof(name), "ril.ecclist%d", sim);
    property_set(name, list);
    ALOGI("sim %d: emergency numbers %s", sim, list);
}

bool is_emergency_number(int sim, const char *number)
{
    pthread_mutex_lock(&lock);
    bool result = contains(lists[sim], number);
    pthread_mutex_unlock(&lock);
    return result;
}

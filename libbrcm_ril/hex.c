/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ril.h"

static int from_hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
           c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int read_hex(const char *text, uint8_t *data, int size)
{
    int count = 0;
    for (; text && text[0]; text += 2) {
        int high = from_hex(text[0]);
        int low = high < 0 ? -1 : from_hex(text[1]);
        if (low < 0 || count == size)
            return -1;
        data[count++] = high << 4 | low;
    }
    return count;
}

void write_hex(char *text, const uint8_t *data, int count)
{
    static const char digits[] = "0123456789ABCDEF";
    for (int i = 0; i < count; i++) {
        *text++ = digits[data[i] >> 4];
        *text++ = digits[data[i] & 15];
    }
    *text = 0;
}

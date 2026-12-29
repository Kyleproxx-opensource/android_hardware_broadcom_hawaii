/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The alphabets of the network, 3GPP TS 23.038.
 */
#include <string.h>

#include "ril.h"

enum { ESCAPE = 0x1b, NO_CHARACTER = 0xffff };

static const uint16_t characters[128] = {
    '@', 0xa3, '$', 0xa5, 0xe8, 0xe9, 0xf9, 0xec, 0xf2, 0xc7, '\n', 0xd8, 0xf8, '\r', 0xc5, 0xe5,
    0x394, '_', 0x3a6, 0x393, 0x39b, 0x3a9, 0x3a0, 0x3a8, 0x3a3, 0x398, 0x39e, NO_CHARACTER,
    0xc6, 0xe6, 0xdf, 0xc9,
    ' ', '!', '"', '#', 0xa4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/',
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', ':', ';', '<', '=', '>', '?',
    0xa1, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
    'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 0xc4, 0xd6, 0xd1, 0xdc, 0xa7,
    0xbf, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
    'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z', 0xe4, 0xf6, 0xf1, 0xfc, 0xe0,
};

/* After the escape character */
static const struct {
    uint8_t code;
    uint16_t character;
} extension[] = {
    { 0x14, '^' }, { 0x28, '{' }, { 0x29, '}' }, { 0x2f, '\\' }, { 0x3c, '[' }, { 0x3d, '~' },
    { 0x3e, ']' }, { 0x40, '|' }, { 0x65, 0x20ac },
};
enum { EXTENSION_COUNT = sizeof(extension) / sizeof(extension[0]) };

enum alphabet get_alphabet(int coding)
{
    int bits = coding >> 2 & 3;
    if (coding == 0x11)
        return ALPHABET_UCS2;
    if (coding >> 6 == 1 || coding >> 4 == 9)
        return bits == 1 ? ALPHABET_8BIT : bits == 2 ? ALPHABET_UCS2 : ALPHABET_7BIT;
    if (coding >> 4 == 0xf)
        return coding & 4 ? ALPHABET_8BIT : ALPHABET_7BIT;
    return ALPHABET_7BIT;
}

static int read_utf8(const char **text)
{
    const uint8_t *s = (const uint8_t *)*text;
    int more = s[0] < 0x80 ? 0 : s[0] >> 5 == 6 ? 1 : s[0] >> 4 == 14 ? 2 :
               s[0] >> 3 == 30 ? 3 : -1;
    if (more < 0)
        return -1;
    int c = more ? s[0] & (0x3f >> more) : s[0];
    for (int i = 1; i <= more; i++) {
        if (s[i] >> 6 != 2)
            return -1;
        c = c << 6 | (s[i] & 0x3f);
    }
    *text += more + 1;
    return c;
}

int write_7bit(uint8_t *out, int size, const char *text)
{
    int count = 0;
    while (*text) {
        int c = read_utf8(&text), i = 0, e = 0;
        while (i < 128 && characters[i] != c)
            i++;
        if (i == 128) {
            while (e < EXTENSION_COUNT && extension[e].character != c)
                e++;
            if (e == EXTENSION_COUNT || count == size)
                return -1;
            out[count++] = ESCAPE;
            i = extension[e].code;
        }
        if (count == size)
            return -1;
        out[count++] = i;
    }
    return count;
}

static void add_character(char **out, char *end, int c)
{
    char *s = *out;
    int more = c < 0x80 ? 0 : c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    if (!c || end - s <= more + 1)
        return;
    *s++ = more ? (0xff00 >> (more + 1) & 0xff) | c >> 6 * more : c;
    while (more--)
        *s++ = 0x80 | (c >> 6 * more & 0x3f);
    *out = s;
}

static void read_7bit(char *text, char *end, const uint8_t *data, int size)
{
    int count = size * 8 / 7;
    bool escape = false;
    for (int i = 0; i < count; i++) {
        int bit = i * 7, code = data[bit / 8] >> bit % 8;
        if (bit % 8 > 1)
            code |= data[bit / 8 + 1] << (8 - bit % 8);
        code &= 0x7f;
        if (code == '\r' && i == count - 1 && count % 8 == 0)
            break; /* only there to fill the last byte */
        if (code == ESCAPE) {
            escape = true;
            continue;
        }
        int c = characters[code];
        for (int e = 0; e < EXTENSION_COUNT && escape; e++) {
            if (extension[e].code == code)
                c = extension[e].character;
        }
        escape = false;
        add_character(&text, end, c);
    }
    *text = 0;
}

static void read_ucs2(char *text, char *end, const uint8_t *data, int size)
{
    for (int i = 0; i + 1 < size; i += 2) {
        int c = data[i] << 8 | data[i + 1];
        if (c >> 10 == 0x36 && i + 3 < size && data[i + 2] >> 2 == 0x37) {
            c = 0x10000 + ((c & 0x3ff) << 10 | (data[i + 2] & 3) << 8 | data[i + 3]);
            i += 2;
        } else if (c >> 11 == 0x1b) {
            continue; /* only a half of one */
        }
        add_character(&text, end, c);
    }
    *text = 0;
}

void read_text(char *text, int text_size, int coding, const uint8_t *data, int size)
{
    char *end = text + text_size;
    switch (get_alphabet(coding)) {
    case ALPHABET_7BIT:
        read_7bit(text, end, data, size);
        break;
    case ALPHABET_UCS2:
        if (coding == 0x11 && size >= 2) /* first the language */
            read_ucs2(text, end, data + 2, size - 2);
        else
            read_ucs2(text, end, data, size);
        break;
    case ALPHABET_8BIT:
        for (int i = 0; i < size; i++)
            add_character(&text, end, data[i]);
        *text = 0;
        break;
    }
}

/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The modem does not keep the IMEI, it needs it at every start. This gives it
 * the one from the factory, which Samsung has signed, and nothing else: when the
 * signatures are not right, the modem gets none and the radio stays off.
 */
#define LOG_TAG "RIL"

#include <fcntl.h>
#include <log/log.h>
#include <openssl/bn.h>
#include <openssl/obj.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "imei_key.h"
#include "modem.h"
#include "ril.h"

#define PARTITION "/dev/block/platform/sdhci.1/by-name/cal"

/* Where the data is in the partition */
enum {
    OFFSET_NUMBERS = 0x80000,
    OFFSET_CERTIFICATES = OFFSET_NUMBERS + 80 + 32 + 5348,
};

enum { ELEMENT_IMEI = 0x81b, IMEI_LENGTH = 15, SIGNED_LENGTH = 14 };

struct numbers {
    char imei[40]; /* 15 digits */
};

/* A key as in libmincrypt: words with the least significant first */
struct key {
    uint32_t word_count;
    uint32_t inverse;
    uint8_t modulus[256];
    uint8_t rr[256];
};

struct certificate {
    uint8_t reserved[20];
    uint8_t imei_signature[256]; /* with the key below */
    struct key key;
    uint8_t key_signature[256]; /* with Samsung's key */
};

_Static_assert(sizeof(struct key) == 520, "key");
_Static_assert(sizeof(struct certificate) == 1052, "certificate");

static bool read_at(int fd, off_t offset, void *data, size_t size)
{
    return pread(fd, data, size, offset) == (ssize_t)size;
}

/* modulus: most significant byte first */
static bool is_signed(const uint8_t modulus[256], const uint8_t signature[256], const void *data,
                      size_t size)
{
    uint8_t hash[SHA_DIGEST_LENGTH];
    bool good = false;
    RSA *rsa = RSA_new();

    SHA1(data, size, hash);
    if (rsa) {
        rsa->n = BN_bin2bn(modulus, 256, NULL);
        rsa->e = BN_new();
        good = rsa->n && rsa->e && BN_set_word(rsa->e, 3) &&
               RSA_verify(NID_sha1, hash, sizeof(hash), signature, 256, rsa) == 1;
        RSA_free(rsa);
    }
    return good;
}

/* The key is for this model only: a number made from its name is signed with it */
static void write_model(char out[4])
{
    char name[20] = "KYLEPRO"; /* also kyleprods */
    uint8_t hash[SHA_DIGEST_LENGTH];
    char text[8];
    SHA1((const uint8_t *)name, sizeof(name), hash);
    uint32_t number = hash[0] | hash[1] << 8 | hash[2] << 16 | (uint32_t)hash[3] << 24;
    snprintf(text, sizeof(text), "%04u", number % 999);
    memcpy(out, text, 4);
}

static bool is_certified(const char imei[IMEI_LENGTH], const struct certificate *c)
{
    struct { struct key key; char model[4]; } signed_key = { .key = c->key };
    uint8_t modulus[256], signed_imei[20] = { 0 };

    write_model(signed_key.model);
    if (c->key.word_count != 64 ||
        !is_signed(samsung_key, c->key_signature, &signed_key, sizeof(signed_key)))
        return false;
    for (int i = 0; i < 256; i++)
        modulus[i] = c->key.modulus[255 - i];
    memcpy(signed_imei, imei, SIGNED_LENGTH);
    return is_signed(modulus, c->imei_signature, signed_imei, sizeof(signed_imei));
}

/* 14 digits are signed, the last one follows from them (3GPP TS 23.003 B) */
static bool is_imei(const char *imei)
{
    int sum = 0;
    for (int i = 0; i < IMEI_LENGTH; i++) {
        if (imei[i] < '0' || imei[i] > '9')
            return false;
        int digit = (imei[i] - '0') * (i % 2 ? 2 : 1);
        sum += digit / 10 + digit % 10;
    }
    return sum % 10 == 0;
}

bool start_imei(int sim)
{
    struct numbers numbers[2];
    struct certificate certificate;
    int fd = open(PARTITION, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("sim %d: cannot read the IMEI", sim);
        return false;
    }
    bool ok = read_at(fd, OFFSET_NUMBERS, numbers, sizeof(numbers)) &&
              read_at(fd, OFFSET_CERTIFICATES + sim * sizeof(certificate), &certificate,
                      sizeof(certificate));
    close(fd);

    if (!ok || !is_imei(numbers[sim].imei) || !is_certified(numbers[sim].imei, &certificate)) {
        ALOGE("sim %d: no IMEI with a certificate", sim);
        return false;
    }
    return modem_set_element(sim, ELEMENT_IMEI, numbers[sim].imei, IMEI_LENGTH);
}

/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Is this phone's IMEI accepted, and are others refused? Does not use the modem,
 * and does not show the IMEI.
 */
#include "../imei.c"

static int given;

bool modem_set_element(int sim, int element, const void *value, size_t size)
{
    given++;
    return element == ELEMENT_IMEI && size == IMEI_LENGTH;
}

static void fix_last_digit(char *imei)
{
    for (imei[14] = '0'; !is_imei(imei); imei[14]++)
        ;
}

int main(void)
{
    struct numbers numbers[2];
    struct certificate good, bad;
    int fd = open(PARTITION, O_RDONLY), failed = 0;

    if (!read_at(fd, OFFSET_NUMBERS, numbers, sizeof(numbers)) ||
        !read_at(fd, OFFSET_CERTIFICATES, &good, sizeof(good)))
        return 1;
    close(fd);
    for (int sim = 0; sim < 2; sim++)
        printf("sim %d: %s\n", sim, start_imei(sim) ? "accepted" : "refused");
    printf("given to the modem: %d\n", given);

    char *imei = numbers[0].imei;
    for (int i = 0; i < SIGNED_LENGTH; i++) {
        char other[IMEI_LENGTH];
        memcpy(other, imei, IMEI_LENGTH);
        other[i] = other[i] == '9' ? '0' : other[i] + 1;
        fix_last_digit(other);
        failed += is_certified(other, &good);
    }
    for (size_t i = sizeof(good.reserved); i < sizeof(good); i += 97) {
        bad = good;
        ((uint8_t *)&bad)[i] ^= 1;
        failed += is_certified(imei, &bad);
    }
    printf("wrong ones accepted: %d\n", failed);
    return failed != 0;
}

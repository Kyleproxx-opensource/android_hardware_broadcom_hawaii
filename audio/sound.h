/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef HAWAII_AUDIO_SOUND_H
#define HAWAII_AUDIO_SOUND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct filter {
    float b0, b1, b2, a1, a2;
    float z1, z2;
};

/* Cleans up what the microphone recorded, 16 bit mono. */
struct mic {
    struct filter high_pass[2];
    float release;            /* per block */
    float peak;
    float gain;
    bool level;
};

/* level: also raise the level, quiet sounds more than loud ones */
void mic_init(struct mic *mic, unsigned rate, bool level);
void mic_process(struct mic *mic, int16_t *samples, size_t count);

/* Makes the most of the small speaker, 16 bit stereo. */
struct speaker {
    struct filter filters[2][3];
    float release;            /* per block */
    float peak;
    float gain;
};

void speaker_init(struct speaker *speaker, unsigned rate);
void speaker_process(struct speaker *speaker, const int16_t *in, int16_t *out, size_t frames);

#endif

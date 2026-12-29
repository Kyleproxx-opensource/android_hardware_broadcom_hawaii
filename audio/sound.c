/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sound.h"

#include <math.h>

#define BLOCK 32 /* frames that share one gain */

/*
 * The microphone signal has a large offset and a lot of rumble, and is quiet
 * to leave room for loud sounds. This removes the first two and raises the
 * level: by MIC_GAIN_DB up to MIC_KNEE, then gradually less.
 */
#define MIC_CORNER 250.0f     /* Hz */
#define MIC_GAIN_DB 22.0f
#define MIC_KNEE 707.0f       /* peak, before the gain */
#define MIC_SLOPE 0.61f       /* dB less gain for each dB above it */
#define MIC_RELEASE 0.2f      /* seconds */

/*
 * The speaker cannot play low notes, they only take power and distort. Without
 * them everything else can be louder, up to a limit that is safe for it.
 */
#define SPEAKER_CORNER 360.0f /* Hz */
#define SPEAKER_GAIN_DB 14.0f
#define SPEAKER_SHELF_LOW 1400.0f  /* Hz, about 4 dB less above these two */
#define SPEAKER_SHELF_HIGH 2270.0f
#define SPEAKER_LIMIT 20700.0f     /* peak, after the gain */
#define SPEAKER_RELEASE 0.05f      /* seconds */

static float run(struct filter *f, float in)
{
    float out = f->b0 * in + f->z1;
    f->z1 = f->b1 * in - f->a1 * out + f->z2;
    f->z2 = f->b2 * in - f->a2 * out;
    return out;
}

/* Butterworth of the 4th order, bilinear transform */
static void high_pass(struct filter filters[2], float corner, unsigned rate)
{
    static const float damping[2] = { 0.765367f, 1.847759f };
    float w = tanf((float)M_PI * corner / rate);
    for (int i = 0; i < 2; i++) {
        float n = 1 / (1 + damping[i] * w + w * w);
        filters[i] = (struct filter) {
            .b0 = n, .b1 = -2 * n, .b2 = n,
            .a1 = 2 * (w * w - 1) * n, .a2 = (1 - damping[i] * w + w * w) * n,
        };
    }
}

/* First order: 1 below the first frequency, low / high above the second */
static void high_shelf(struct filter *filter, float low, float high, unsigned rate)
{
    float p = tanf((float)M_PI * low / rate), z = tanf((float)M_PI * high / rate);
    float n = 1 / (1 + p), k = p / z;
    *filter = (struct filter) {
        .b0 = k * (1 + z) * n, .b1 = k * (z - 1) * n, .a1 = (p - 1) * n,
    };
}

static int16_t clip(float v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v);
}

void mic_init(struct mic *mic, unsigned rate, bool level)
{
    high_pass(mic->high_pass, MIC_CORNER, rate);
    mic->release = expf(-BLOCK / (MIC_RELEASE * rate));
    mic->peak = 0;
    mic->gain = powf(10, MIC_GAIN_DB / 20);
    mic->level = level;
}

void mic_process(struct mic *mic, int16_t *samples, size_t count)
{
    float block[BLOCK];
    while (count) {
        size_t n = count < BLOCK ? count : BLOCK;
        float peak = 0;
        for (size_t i = 0; i < n; i++) {
            block[i] = run(&mic->high_pass[1], run(&mic->high_pass[0], samples[i]));
            peak = fmaxf(peak, fabsf(block[i]));
        }
        float gain = 1, step = 0;
        if (mic->level) {
            mic->peak = fmaxf(peak, mic->peak * mic->release);
            float target = powf(10, MIC_GAIN_DB / 20);
            if (mic->peak > MIC_KNEE)
                target *= powf(mic->peak / MIC_KNEE, -MIC_SLOPE);
            gain = mic->gain;
            step = (target - gain) / n;
            mic->gain = target;
        }
        for (size_t i = 0; i < n; i++) {
            gain += step;
            samples[i] = clip(block[i] * gain);
        }
        samples += n;
        count -= n;
    }
}

void speaker_init(struct speaker *speaker, unsigned rate)
{
    for (int c = 0; c < 2; c++) {
        high_pass(speaker->filters[c], SPEAKER_CORNER, rate);
        high_shelf(&speaker->filters[c][2], SPEAKER_SHELF_LOW, SPEAKER_SHELF_HIGH, rate);
    }
    speaker->release = expf(-BLOCK / (SPEAKER_RELEASE * rate));
    speaker->peak = 0;
    speaker->gain = powf(10, SPEAKER_GAIN_DB / 20);
}

void speaker_process(struct speaker *speaker, const int16_t *in, int16_t *out, size_t frames)
{
    float block[BLOCK][2];
    const float most = powf(10, SPEAKER_GAIN_DB / 20);
    while (frames) {
        size_t n = frames < BLOCK ? frames : BLOCK;
        float peak = 0;
        for (size_t i = 0; i < n; i++) {
            for (int c = 0; c < 2; c++) {
                float v = in[2 * i + c];
                for (int j = 0; j < 3; j++)
                    v = run(&speaker->filters[c][j], v);
                block[i][c] = v;
                peak = fmaxf(peak, fabsf(v));
            }
        }
        speaker->peak = fmaxf(peak, speaker->peak * speaker->release);
        float target = speaker->peak * most > SPEAKER_LIMIT ? SPEAKER_LIMIT / speaker->peak : most;
        float gain = speaker->gain, step = (target - gain) / n;
        /* going down: at once, so that nothing gets past the limit */
        if (step < 0) {
            gain = target;
            step = 0;
        }
        speaker->gain = target;
        for (size_t i = 0; i < n; i++) {
            gain += step;
            out[2 * i] = clip(block[i][0] * gain);
            out[2 * i + 1] = clip(block[i][1] * gain);
        }
        in += 2 * n;
        out += 2 * n;
        frames -= n;
    }
}

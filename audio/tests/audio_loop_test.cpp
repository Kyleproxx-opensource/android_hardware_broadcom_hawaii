/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Plays a tone through Android while recording it with the microphone, and
 * prints how loud the tone and everything else came back. For comparing two
 * audio HALs with the phone in the same place.
 * Usage: audio_loop_test [tone in Hz, 0 for silence] [recording rate, 0 to only play] [raw file]
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <vector>

#include <binder/ProcessState.h>
#include <media/AudioRecord.h>
#include <media/AudioTrack.h>

using namespace android;

int main(int argc, char **argv)
{
    const double tone = argc > 1 ? atof(argv[1]) : 1000;
    const uint32_t rate = argc > 2 ? atoi(argv[2]) : 48000;
    const uint32_t outRate = 48000;
    ProcessState::self()->startThreadPool();

    std::vector<int16_t> sound(outRate * 4 * 2);
    for (size_t i = 0; i < sound.size() / 2; i++)
        sound[2 * i] = sound[2 * i + 1] =
                tone ? lrint(8000 * sin(2 * M_PI * tone * i / outRate)) : 0;
    sp<AudioTrack> track = new AudioTrack(AUDIO_STREAM_MUSIC, outRate, AUDIO_FORMAT_PCM_16_BIT,
                                          AUDIO_CHANNEL_OUT_STEREO, (size_t)(outRate * 4));
    if (!rate) {
        if (track->initCheck())
            return 1;
        track->start();
        track->write(sound.data(), sound.size() * 2);
        sleep(4);
        track->stop();
        return 0;
    }
    sp<AudioRecord> record = new AudioRecord(AUDIO_SOURCE_MIC, rate, AUDIO_FORMAT_PCM_16_BIT,
                                             AUDIO_CHANNEL_IN_MONO, String16("shell"), rate);
    printf("track %d, record %d\n", track->initCheck(), record->initCheck());
    if (track->initCheck() || record->initCheck())
        return 1;
    track->write(sound.data(), sound.size() * 2, false);
    track->start();
    if (record->start()) {
        printf("cannot record\n");
        return 1;
    }
    std::vector<int16_t> heard(rate * 3);
    size_t written = 0, got = 0;
    nsecs_t begin = systemTime();
    while (got < heard.size()) {
        if (written < sound.size() * 2) {
            ssize_t n = track->write((char *)sound.data() + written, sound.size() * 2 - written, false);
            if (n > 0)
                written += n;
        }
        ssize_t n = record->read(&heard[got], (heard.size() - got) * 2, false);
        if (n > 0)
            got += n / 2;
        usleep(5000);
        if (systemTime() - begin > 8000000000LL) {
            printf("timeout after %zu samples\n", got);
            return 1;
        }
    }
    double seconds = (systemTime() - begin) / 1e9;
    AudioTimestamp stamp;
    status_t stamped = track->getTimestamp(stamp);
    record->stop();
    track->stop();

    if (argc > 3) {
        FILE *f = fopen(argv[3], "wb");
        if (f) {
            fwrite(heard.data(), 2, heard.size(), f);
            fclose(f);
        }
    }

    /* the last two seconds */
    double sum = 0, square = 0, re = 0, im = 0;
    size_t n = rate * 2, first = heard.size() - n, clipped = 0;
    for (size_t i = 0; i < n; i++) {
        double v = heard[first + i];
        sum += v;
        square += v * v;
        re += v * cos(2 * M_PI * tone * i / rate);
        im += v * sin(2 * M_PI * tone * i / rate);
        clipped += abs(heard[first + i]) > 32000;
    }
    double mean = sum / n, all = square / n - mean * mean;
    double wanted = tone ? 2 * (re * re + im * im) / n / n : 0;
    printf("%.0f Hz at %u: tone %.1f dB, rest %.1f dB, offset %.0f, clipped %zu, %.2f s, "
           "timestamp %d frame %u\n", tone, rate, 10 * log10(wanted + 1e-3),
           10 * log10(fmax(all - wanted, 1e-3)), mean, clipped, seconds, stamped, stamp.mPosition);
    return 0;
}

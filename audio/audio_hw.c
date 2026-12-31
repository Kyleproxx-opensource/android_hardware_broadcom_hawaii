/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Audio HAL for the Broadcom hawaii "caph" sound driver.
 *
 * The kernel does the routing: a stream has a selector ("P1-SEL", "C1-SEL",
 * "VC-SEL"), and "APP-SEL" picks the tuning profile for what is going on. All
 * volumes start with usable defaults in the kernel.
 */
#define LOG_TAG "audio_hw_hawaii"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cutils/log.h>
#include <cutils/str_parms.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <system/audio.h>
#include <tinyalsa/asoundlib.h>

#include "sound.h"

#define CARD 0
#define PCM_DEVICE 0

#define OUT_RATE 48000
#define OUT_PERIOD_FRAMES 4096 /* the driver always uses two periods */
#define IN_PERIOD_BYTES 4096
#define PERIODS 2

/* AUDIO_SINK_Enum_t in sound/caph_hawaii/include/audio_consts.h */
enum { SINK_EARPIECE = 0, SINK_HEADSET = 1, SINK_BT_SCO = 3, SINK_SPEAKER = 4, SINK_TTY = 5 };
/* AUDIO_SOURCE_Enum_t */
enum { SOURCE_MAIN_MIC = 1, SOURCE_HEADSET_MIC = 2, SOURCE_BT_SCO = 9 };
/* AudioApp_t */
enum {
    PROFILE_NONE = -1,
    PROFILE_VOICE_CALL = 0,
    PROFILE_VOIP = 5,
    PROFILE_RECORDING = 15,
    PROFILE_VOICE_RECOGNITION = 17,
};

struct device {
    struct audio_hw_device base;
    pthread_mutex_t lock; /* taken before the lock of a stream */
    struct mixer *mixer;
    audio_mode_t mode;
    audio_devices_t out_devices;
    bool in_call;
    bool mic_mute;
    int tty_sink;       /* SINK_TTY while a TTY is used in calls, or 0 */
    int call_profile;   /* what was selected and has to be removed again */
    int record_profile;
    struct stream_out *out;
    struct stream_in *in;
};

struct stream_out {
    struct audio_stream_out base;
    pthread_mutex_t lock;
    struct device *dev;
    struct pcm *pcm;
    struct speaker speaker;
    int16_t buffer[OUT_PERIOD_FRAMES * 2];
    uint64_t written;          /* since the HAL opened the stream */
    uint32_t rendered_standby; /* "written" at the last standby */
};

struct stream_in {
    struct audio_stream_in base;
    pthread_mutex_t lock;
    struct device *dev;
    struct pcm *pcm;
    audio_devices_t device;
    audio_source_t source;
    uint32_t rate;
    size_t period_frames;
    struct mic mic;
};

static void set_control(struct device *dev, const char *name, int value)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(dev->mixer, name);
    int ret = ctl ? mixer_ctl_set_value(ctl, 0, value) : -ENOENT;
    ALOGV("%s = %d: %d", name, value, ret);
    ALOGE_IF(ret, "cannot set %s to %d: %d", name, value, ret);
}

/* For controls whose two values belong together. */
static void set_pair(struct device *dev, const char *name, int first, int second)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(dev->mixer, name);
    long values[2] = { first, second };
    int ret = ctl ? mixer_ctl_set_array(ctl, values, 2) : -ENOENT;
    ALOGE_IF(ret, "cannot set %s to %d %d: %d", name, first, second, ret);
}

static void set_profile(struct device *dev, int *current, int profile)
{
    if (*current == profile)
        return;
    if (*current != PROFILE_NONE)
        set_control(dev, "APP-RMV", *current);
    if (profile != PROFILE_NONE)
        set_control(dev, "APP-SEL", profile);
    *current = profile;
}

static int sink_for(audio_devices_t devices)
{
    if (devices & AUDIO_DEVICE_OUT_ALL_SCO)
        return SINK_BT_SCO;
    if (devices & AUDIO_DEVICE_OUT_SPEAKER)
        return SINK_SPEAKER;
    if (devices & (AUDIO_DEVICE_OUT_WIRED_HEADSET | AUDIO_DEVICE_OUT_WIRED_HEADPHONE |
                   AUDIO_DEVICE_OUT_ANLG_DOCK_HEADSET))
        return SINK_HEADSET;
    if (devices & AUDIO_DEVICE_OUT_EARPIECE)
        return SINK_EARPIECE;
    return SINK_SPEAKER;
}

static int source_for(audio_devices_t device)
{
    switch (device) {
    case AUDIO_DEVICE_IN_WIRED_HEADSET:
        return SOURCE_HEADSET_MIC;
    case AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET:
        return SOURCE_BT_SCO;
    default:
        return SOURCE_MAIN_MIC;
    }
}

/* Playback, with the locks of the device and the stream held */

static void out_standby_locked(struct stream_out *out)
{
    if (!out->pcm)
        return;
    pcm_close(out->pcm);
    out->pcm = NULL;
    out->rendered_standby = out->written;
}

static void select_output(struct device *dev)
{
    const audio_devices_t headphones = AUDIO_DEVICE_OUT_WIRED_HEADSET |
                                       AUDIO_DEVICE_OUT_WIRED_HEADPHONE;
    int sink = sink_for(dev->out_devices);
    set_control(dev, "P1-SEL", sink);
    /* ringtones and alarms go to the headphones as well */
    if (sink == SINK_SPEAKER && (dev->out_devices & headphones))
        set_control(dev, "P1-ADD", SINK_HEADSET);
}

static int out_start_locked(struct stream_out *out)
{
    struct pcm_config config = {
        .channels = 2,
        .rate = OUT_RATE,
        .period_size = OUT_PERIOD_FRAMES,
        .period_count = PERIODS,
        .format = PCM_FORMAT_S16_LE,
    };
    speaker_init(&out->speaker, OUT_RATE);
    select_output(out->dev);
    out->pcm = pcm_open(CARD, PCM_DEVICE, PCM_OUT | PCM_MONOTONIC, &config);
    if (!out->pcm || !pcm_is_ready(out->pcm)) {
        ALOGE("cannot open playback: %s", out->pcm ? pcm_get_error(out->pcm) : "no memory");
        if (out->pcm)
            pcm_close(out->pcm);
        out->pcm = NULL;
        return -ENODEV;
    }
    return 0;
}

/* Calls: the modem's sound goes directly to the codec, the CPU only switches it. */

static void update_call(struct device *dev)
{
    bool want = dev->mode == AUDIO_MODE_IN_CALL;
    if (!want && !dev->in_call)
        return;

    /* the driver decides at the start of a stream whether to mix it into the call */
    if (want != dev->in_call && dev->out) {
        pthread_mutex_lock(&dev->out->lock);
        out_standby_locked(dev->out);
        pthread_mutex_unlock(&dev->out->lock);
    }
    if (!want) {
        set_control(dev, "VC-SWT", 0);
        set_profile(dev, &dev->call_profile, PROFILE_NONE);
        dev->in_call = false;
        return;
    }

    int sink = sink_for(dev->out_devices);
    int source = SOURCE_MAIN_MIC;
    if (sink == SINK_BT_SCO)
        source = SOURCE_BT_SCO;
    else if (dev->out_devices & AUDIO_DEVICE_OUT_WIRED_HEADSET)
        source = SOURCE_HEADSET_MIC;
    if (dev->tty_sink && sink == SINK_HEADSET)
        sink = dev->tty_sink;
    set_profile(dev, &dev->call_profile, PROFILE_VOICE_CALL);
    set_pair(dev, "VC-SEL", source, sink);
    if (!dev->in_call) {
        set_control(dev, "VC-SWT", 1);
        set_control(dev, "VC-MUT", dev->mic_mute);
        dev->in_call = true;
    }
}

static void set_output_devices(struct device *dev, audio_devices_t devices)
{
    bool changed = devices != dev->out_devices;
    dev->out_devices = devices;
    update_call(dev);
    if (changed) {
        /* reopened by the next write; a running stream cannot lose its second sink cleanly */
        if (dev->out && popcount(devices) > 1) {
            pthread_mutex_lock(&dev->out->lock);
            out_standby_locked(dev->out);
            pthread_mutex_unlock(&dev->out->lock);
        }
        select_output(dev);
    }
}

static uint32_t out_get_sample_rate(const struct audio_stream *stream)
{
    return OUT_RATE;
}

static int out_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return rate == OUT_RATE ? 0 : -ENOSYS;
}

static size_t out_get_buffer_size(const struct audio_stream *stream)
{
    return OUT_PERIOD_FRAMES * 4;
}

static audio_channel_mask_t out_get_channels(const struct audio_stream *stream)
{
    return AUDIO_CHANNEL_OUT_STEREO;
}

static audio_format_t get_format(const struct audio_stream *stream)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int set_format(struct audio_stream *stream, audio_format_t format)
{
    return format == AUDIO_FORMAT_PCM_16_BIT ? 0 : -ENOSYS;
}

static int out_standby(struct audio_stream *stream)
{
    struct stream_out *out = (struct stream_out *)stream;
    pthread_mutex_lock(&out->lock);
    out_standby_locked(out);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int stream_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int out_set_parameters(struct audio_stream *stream, const char *pairs)
{
    struct stream_out *out = (struct stream_out *)stream;
    struct str_parms *parms = str_parms_create_str(pairs);
    int devices;
    int ret = -ENOENT;
    if (parms && str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_ROUTING, &devices) >= 0) {
        pthread_mutex_lock(&out->dev->lock);
        if (devices)
            set_output_devices(out->dev, devices);
        pthread_mutex_unlock(&out->dev->lock);
        ret = 0;
    }
    if (parms)
        str_parms_destroy(parms);
    return ret;
}

static char *get_no_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static uint32_t out_get_latency(const struct audio_stream_out *stream)
{
    return OUT_PERIOD_FRAMES * PERIODS * 1000 / OUT_RATE;
}

static int out_set_volume(struct audio_stream_out *stream, float left, float right)
{
    return -ENOSYS;
}

static int out_write_locked(struct stream_out *out, const int16_t *samples, size_t bytes)
{
    if (sink_for(out->dev->out_devices) != SINK_SPEAKER)
        return pcm_write(out->pcm, samples, bytes);
    while (bytes) {
        size_t n = bytes < sizeof(out->buffer) ? bytes : sizeof(out->buffer);
        speaker_process(&out->speaker, samples, out->buffer, n / 4);
        int ret = pcm_write(out->pcm, out->buffer, n);
        if (ret)
            return ret;
        samples += n / 2;
        bytes -= n;
    }
    return 0;
}

static ssize_t out_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
    struct stream_out *out = (struct stream_out *)stream;
    int ret = 0;

    pthread_mutex_lock(&out->lock);
    if (!out->pcm) {
        /* the device's lock comes first */
        pthread_mutex_unlock(&out->lock);
        pthread_mutex_lock(&out->dev->lock);
        pthread_mutex_lock(&out->lock);
        if (!out->pcm)
            ret = out_start_locked(out);
        pthread_mutex_unlock(&out->dev->lock);
    }
    if (!ret) {
        ret = out_write_locked(out, buffer, bytes);
        if (ret) {
            ALOGE("write: %s", pcm_get_error(out->pcm));
            out_standby_locked(out);
        }
    }
    out->written += bytes / 4;
    pthread_mutex_unlock(&out->lock);
    if (ret)
        usleep(bytes / 4 * 1000000LL / OUT_RATE);
    return bytes;
}

static int out_get_render_position(const struct audio_stream_out *stream, uint32_t *frames)
{
    struct stream_out *out = (struct stream_out *)stream;
    pthread_mutex_lock(&out->lock);
    *frames = out->written - out->rendered_standby;
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_get_presentation_position(const struct audio_stream_out *stream, uint64_t *frames,
                                         struct timespec *time)
{
    struct stream_out *out = (struct stream_out *)stream;
    unsigned int avail;
    int ret = -ENODATA;
    pthread_mutex_lock(&out->lock);
    if (out->pcm && !pcm_get_htimestamp(out->pcm, &avail, time)) {
        uint64_t queued = pcm_get_buffer_size(out->pcm) - avail;
        if (out->written >= queued) {
            *frames = out->written - queued;
            ret = 0;
        }
    }
    pthread_mutex_unlock(&out->lock);
    return ret;
}

static int stream_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

/* Recording */

static uint32_t in_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct stream_in *)stream)->rate;
}

static int in_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return rate == in_get_sample_rate(stream) ? 0 : -ENOSYS;
}

static size_t in_get_buffer_size(const struct audio_stream *stream)
{
    return ((const struct stream_in *)stream)->period_frames * 2;
}

static audio_channel_mask_t in_get_channels(const struct audio_stream *stream)
{
    return AUDIO_CHANNEL_IN_MONO;
}

static void in_standby_locked(struct stream_in *in)
{
    if (!in->pcm)
        return;
    pcm_close(in->pcm);
    in->pcm = NULL;
    set_profile(in->dev, &in->dev->record_profile, PROFILE_NONE);
}

static int in_standby(struct audio_stream *stream)
{
    struct stream_in *in = (struct stream_in *)stream;
    pthread_mutex_lock(&in->dev->lock);
    pthread_mutex_lock(&in->lock);
    in_standby_locked(in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_unlock(&in->dev->lock);
    return 0;
}

static void select_input(struct stream_in *in)
{
    int profile = PROFILE_RECORDING;
    if (in->dev->mode == AUDIO_MODE_IN_COMMUNICATION ||
        in->source == AUDIO_SOURCE_VOICE_COMMUNICATION)
        profile = PROFILE_VOIP;
    else if (in->source == AUDIO_SOURCE_VOICE_RECOGNITION)
        profile = PROFILE_VOICE_RECOGNITION;
    if (!in->dev->in_call)
        set_profile(in->dev, &in->dev->record_profile, profile);
    set_control(in->dev, "C1-SEL", source_for(in->device));
}

static int in_start_locked(struct stream_in *in)
{
    struct pcm_config config = {
        .channels = 1,
        .rate = in->rate,
        .period_size = in->period_frames,
        .period_count = PERIODS,
        .format = PCM_FORMAT_S16_LE,
    };
    select_input(in);
    in->pcm = pcm_open(CARD, PCM_DEVICE, PCM_IN, &config);
    if (!in->pcm || !pcm_is_ready(in->pcm)) {
        ALOGE("cannot open recording: %s", in->pcm ? pcm_get_error(in->pcm) : "no memory");
        if (in->pcm)
            pcm_close(in->pcm);
        in->pcm = NULL;
        set_profile(in->dev, &in->dev->record_profile, PROFILE_NONE);
        return -ENODEV;
    }
    mic_init(&in->mic, in->rate, in->dev->record_profile == PROFILE_RECORDING);
    int ret = pcm_start(in->pcm);
    if (ret) {
        ALOGE("cannot start recording: %s", pcm_get_error(in->pcm));
        in_standby_locked(in);
        return ret;
    }
    return 0;
}

static int in_set_parameters(struct audio_stream *stream, const char *pairs)
{
    struct stream_in *in = (struct stream_in *)stream;
    struct str_parms *parms = str_parms_create_str(pairs);
    int value;
    int ret = -ENOENT;
    if (!parms)
        return ret;
    pthread_mutex_lock(&in->dev->lock);
    pthread_mutex_lock(&in->lock);
    if (str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_INPUT_SOURCE, &value) >= 0) {
        in->source = value;
        ret = 0;
    }
    if (str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_ROUTING, &value) >= 0) {
        if (value)
            in->device = value;
        ret = 0;
    }
    if (!ret && in->pcm)
        select_input(in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_unlock(&in->dev->lock);
    str_parms_destroy(parms);
    return ret;
}

static int in_set_gain(struct audio_stream_in *stream, float gain)
{
    return 0;
}

static ssize_t in_read(struct audio_stream_in *stream, void *buffer, size_t bytes)
{
    struct stream_in *in = (struct stream_in *)stream;
    int ret = 0;

    pthread_mutex_lock(&in->lock);
    if (!in->pcm) {
        pthread_mutex_unlock(&in->lock);
        pthread_mutex_lock(&in->dev->lock);
        pthread_mutex_lock(&in->lock);
        if (!in->pcm)
            ret = in_start_locked(in);
        pthread_mutex_unlock(&in->dev->lock);
    }
    if (!ret) {
        ret = pcm_read(in->pcm, buffer, bytes);
        ALOGE_IF(ret, "read: %s", pcm_get_error(in->pcm));
    }
    if (ret || in->dev->mic_mute)
        memset(buffer, 0, bytes);
    else
        mic_process(&in->mic, buffer, bytes / 2);
    pthread_mutex_unlock(&in->lock);
    if (ret)
        usleep(bytes / 2 * 1000000LL / in->rate);
    return bytes;
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in *stream)
{
    return 0;
}

/* The device */

static int open_output_stream(struct audio_hw_device *hw, audio_io_handle_t handle,
                              audio_devices_t devices, audio_output_flags_t flags,
                              struct audio_config *config, struct audio_stream_out **stream,
                              const char *address)
{
    struct device *dev = (struct device *)hw;
    *stream = NULL;
    if (config->sample_rate != OUT_RATE || config->format != AUDIO_FORMAT_PCM_16_BIT ||
        config->channel_mask != AUDIO_CHANNEL_OUT_STEREO) {
        bool any = !config->sample_rate && !config->channel_mask;
        config->sample_rate = OUT_RATE;
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
        if (!any)
            return -EINVAL;
    }
    struct stream_out *out = calloc(1, sizeof(*out));
    if (!out)
        return -ENOMEM;
    pthread_mutex_init(&out->lock, NULL);
    out->dev = dev;
    out->base.common.get_sample_rate = out_get_sample_rate;
    out->base.common.set_sample_rate = out_set_sample_rate;
    out->base.common.get_buffer_size = out_get_buffer_size;
    out->base.common.get_channels = out_get_channels;
    out->base.common.get_format = get_format;
    out->base.common.set_format = set_format;
    out->base.common.standby = out_standby;
    out->base.common.dump = stream_dump;
    out->base.common.set_parameters = out_set_parameters;
    out->base.common.get_parameters = get_no_parameters;
    out->base.common.add_audio_effect = stream_effect;
    out->base.common.remove_audio_effect = stream_effect;
    out->base.get_latency = out_get_latency;
    out->base.set_volume = out_set_volume;
    out->base.write = out_write;
    out->base.get_render_position = out_get_render_position;
    out->base.get_presentation_position = out_get_presentation_position;

    pthread_mutex_lock(&dev->lock);
    if (dev->out) {
        pthread_mutex_unlock(&dev->lock);
        free(out);
        return -EBUSY;
    }
    dev->out = out;
    if (devices)
        dev->out_devices = devices;
    pthread_mutex_unlock(&dev->lock);
    *stream = &out->base;
    return 0;
}

static void close_output_stream(struct audio_hw_device *hw, struct audio_stream_out *stream)
{
    struct device *dev = (struct device *)hw;
    pthread_mutex_lock(&dev->lock);
    out_standby(&stream->common);
    dev->out = NULL;
    pthread_mutex_unlock(&dev->lock);
    free(stream);
}

static uint32_t supported_input_rate(uint32_t rate)
{
    if (!rate)
        return OUT_RATE;
    /* 44100 does not work, Android converts from 48000 */
    return rate <= 8000 ? 8000 : rate <= 16000 ? 16000 : 48000;
}

static size_t input_period_frames(uint32_t rate)
{
    /* a period has to be between 4 and 8 KB */
    return rate <= 16000 ? IN_PERIOD_BYTES / 2 : IN_PERIOD_BYTES;
}

static size_t get_input_buffer_size(const struct audio_hw_device *hw,
                                    const struct audio_config *config)
{
    return input_period_frames(supported_input_rate(config->sample_rate)) * 2;
}

static int open_input_stream(struct audio_hw_device *hw, audio_io_handle_t handle,
                             audio_devices_t devices, struct audio_config *config,
                             struct audio_stream_in **stream, audio_input_flags_t flags,
                             const char *address, audio_source_t source)
{
    struct device *dev = (struct device *)hw;
    uint32_t rate = supported_input_rate(config->sample_rate);
    *stream = NULL;
    if (config->sample_rate != rate || config->format != AUDIO_FORMAT_PCM_16_BIT ||
        config->channel_mask != AUDIO_CHANNEL_IN_MONO) {
        config->sample_rate = rate;
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        config->channel_mask = AUDIO_CHANNEL_IN_MONO;
        return -EINVAL;
    }
    struct stream_in *in = calloc(1, sizeof(*in));
    if (!in)
        return -ENOMEM;
    pthread_mutex_init(&in->lock, NULL);
    in->dev = dev;
    in->device = devices;
    in->source = source;
    in->rate = rate;
    in->period_frames = input_period_frames(rate);
    in->base.common.get_sample_rate = in_get_sample_rate;
    in->base.common.set_sample_rate = in_set_sample_rate;
    in->base.common.get_buffer_size = in_get_buffer_size;
    in->base.common.get_channels = in_get_channels;
    in->base.common.get_format = get_format;
    in->base.common.set_format = set_format;
    in->base.common.standby = in_standby;
    in->base.common.dump = stream_dump;
    in->base.common.set_parameters = in_set_parameters;
    in->base.common.get_parameters = get_no_parameters;
    in->base.common.add_audio_effect = stream_effect;
    in->base.common.remove_audio_effect = stream_effect;
    in->base.set_gain = in_set_gain;
    in->base.read = in_read;
    in->base.get_input_frames_lost = in_get_input_frames_lost;

    pthread_mutex_lock(&dev->lock);
    if (dev->in) {
        pthread_mutex_unlock(&dev->lock);
        free(in);
        return -EBUSY;
    }
    dev->in = in;
    pthread_mutex_unlock(&dev->lock);
    *stream = &in->base;
    return 0;
}

static void close_input_stream(struct audio_hw_device *hw, struct audio_stream_in *stream)
{
    struct device *dev = (struct device *)hw;
    in_standby(&stream->common);
    pthread_mutex_lock(&dev->lock);
    dev->in = NULL;
    pthread_mutex_unlock(&dev->lock);
    free(stream);
}

static int init_check(const struct audio_hw_device *hw)
{
    return 0;
}

static int set_voice_volume(struct audio_hw_device *hw, float volume)
{
    struct device *dev = (struct device *)hw;
    pthread_mutex_lock(&dev->lock);
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(dev->mixer, "VC-VOL-LEVEL");
    if (ctl) {
        int min = mixer_ctl_get_range_min(ctl);
        int max = mixer_ctl_get_range_max(ctl);
        volume = volume < 0 ? 0 : volume > 1 ? 1 : volume;
        set_control(dev, "VC-VOL-LEVEL", min + (int)((max - min) * volume));
    }
    pthread_mutex_unlock(&dev->lock);
    return 0;
}

static int set_master_volume(struct audio_hw_device *hw, float volume)
{
    return -ENOSYS;
}

static int set_mode(struct audio_hw_device *hw, audio_mode_t mode)
{
    struct device *dev = (struct device *)hw;
    pthread_mutex_lock(&dev->lock);
    dev->mode = mode;
    /* A call starts with the routing that follows, which tells the right device. */
    if (mode != AUDIO_MODE_IN_CALL)
        update_call(dev);
    pthread_mutex_unlock(&dev->lock);
    return 0;
}

static int set_mic_mute(struct audio_hw_device *hw, bool mute)
{
    struct device *dev = (struct device *)hw;
    pthread_mutex_lock(&dev->lock);
    dev->mic_mute = mute;
    set_control(dev, "VC-MUT", mute);
    pthread_mutex_unlock(&dev->lock);
    return 0;
}

static int get_mic_mute(const struct audio_hw_device *hw, bool *mute)
{
    *mute = ((const struct device *)hw)->mic_mute;
    return 0;
}

static int set_parameters(struct audio_hw_device *hw, const char *pairs)
{
    struct device *dev = (struct device *)hw;
    struct str_parms *parms = str_parms_create_str(pairs);
    char value[32];
    if (!parms)
        return -ENOMEM;
    pthread_mutex_lock(&dev->lock);
    if (str_parms_get_str(parms, "bt_wbs", value, sizeof(value)) >= 0)
        set_control(dev, "BT-TST", !strcmp(value, "on") ? 2 : 0);
    if (str_parms_get_str(parms, "tty_mode", value, sizeof(value)) >= 0) {
        dev->tty_sink = strcmp(value, "tty_off") ? SINK_TTY : 0;
        if (dev->in_call)
            update_call(dev);
    }
    pthread_mutex_unlock(&dev->lock);
    str_parms_destroy(parms);
    return 0;
}

static char *get_parameters(const struct audio_hw_device *hw, const char *keys)
{
    return strdup("");
}

static int device_dump(const struct audio_hw_device *hw, int fd)
{
    const struct device *dev = (const struct device *)hw;
    dprintf(fd, "hawaii: mode %d, output 0x%x, in call %d, microphone muted %d\n", dev->mode,
            dev->out_devices, dev->in_call, dev->mic_mute);
    return 0;
}

static int device_close(struct hw_device_t *hw)
{
    struct device *dev = (struct device *)hw;
    mixer_close(dev->mixer);
    free(dev);
    return 0;
}

static int device_open(const struct hw_module_t *module, const char *name, struct hw_device_t **hw)
{
    if (strcmp(name, AUDIO_HARDWARE_INTERFACE))
        return -EINVAL;
    struct device *dev = calloc(1, sizeof(*dev));
    if (!dev)
        return -ENOMEM;
    dev->mixer = mixer_open(CARD);
    if (!dev->mixer) {
        ALOGE("cannot open the mixer");
        free(dev);
        return -ENODEV;
    }
    pthread_mutex_init(&dev->lock, NULL);
    dev->out_devices = AUDIO_DEVICE_OUT_SPEAKER;
    dev->call_profile = PROFILE_NONE;
    dev->record_profile = PROFILE_NONE;
    dev->base.common.tag = HARDWARE_DEVICE_TAG;
    dev->base.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    dev->base.common.module = (struct hw_module_t *)module;
    dev->base.common.close = device_close;
    dev->base.init_check = init_check;
    dev->base.set_voice_volume = set_voice_volume;
    dev->base.set_master_volume = set_master_volume;
    dev->base.set_mode = set_mode;
    dev->base.set_mic_mute = set_mic_mute;
    dev->base.get_mic_mute = get_mic_mute;
    dev->base.set_parameters = set_parameters;
    dev->base.get_parameters = get_parameters;
    dev->base.get_input_buffer_size = get_input_buffer_size;
    dev->base.open_output_stream = open_output_stream;
    dev->base.close_output_stream = close_output_stream;
    dev->base.open_input_stream = open_input_stream;
    dev->base.close_input_stream = close_input_stream;
    dev->base.dump = device_dump;
    *hw = &dev->base.common;
    return 0;
}

static struct hw_module_methods_t module_methods = {
    .open = device_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "Hawaii audio HAL",
        .author = "The LineageOS Project",
        .methods = &module_methods,
    },
};

/*
 * Copyright (C) 2016 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Primary audio HAL for a9y18qlte on the mainline (6.18 ACK) kernel.
 *
 * The kernel exposes an upstream QDSP6 ASoC card: MultiMedia1 (PCM 0) and
 * MultiMedia2 (PCM 1) front ends, routed by mixer controls to the TFA9872
 * speaker amp (tertiary MI2S) and the PM660L internal codec (earpiece,
 * headphones, DMIC2 main mic, AMIC2 headset mic). Playback uses PCM 0 and
 * capture PCM 1; device selection is done with audio_route paths from
 * mixer_paths_mainline.xml. Structure follows device/linaro/dragonboard.
 * Compressed streams play on MultiMedia3, see offload.c. MultiMedia4 (PCM 11)
 * has short buffers for the fast output and MultiMedia5 (PCM 12) records calls.
 */

#define LOG_TAG "audio_hw_mainline"
/* #define LOG_NDEBUG 0 */

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <log/log.h>

#include <audio_route/audio_route.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <system/audio.h>
#include <tinyalsa/asoundlib.h>

#include "offload.h"
#include "voice_acdb.h"

#define CARD_ID "A92018"
#ifndef MIXER_XML_PATH
#define MIXER_XML_PATH "/vendor/etc/mixer_paths_mainline.xml"
#endif

#define PCM_PLAYBACK 0
#define PCM_CAPTURE 1
#define PCM_VOICE 2
#define PCM_FAST 11
#define PCM_VOICE_RECORD 12

#define SAMPLE_RATE 48000
#define PLAYBACK_PERIOD_SIZE 960 /* 20 ms */
#define PLAYBACK_PERIOD_COUNT 4
#define FAST_PERIOD_SIZE 240 /* 5 ms */
#define FAST_PERIOD_COUNT 2
#define CAPTURE_PERIOD_SIZE 960 /* 20 ms */
#define CAPTURE_PERIOD_COUNT 4
#define VOICE_SAMPLE_RATE 8000
#define VOICE_PERIOD_SIZE 1024
#define VOICE_PERIOD_COUNT 2

#define DEVICE_OUT_ALL_HEADPHONES \
    (AUDIO_DEVICE_OUT_WIRED_HEADSET | AUDIO_DEVICE_OUT_WIRED_HEADPHONE)
#define DEVICE_OUT_ALL_SCO                                               \
    (AUDIO_DEVICE_OUT_BLUETOOTH_SCO | AUDIO_DEVICE_OUT_BLUETOOTH_SCO_HEADSET | \
     AUDIO_DEVICE_OUT_BLUETOOTH_SCO_CARKIT)

#define PCM_OPEN_RETRIES 10
#define PCM_OPEN_WAIT_MS 20

struct mainline_audio_device {
    struct audio_hw_device device;

    pthread_mutex_t lock; /* protects everything below and serialises routing */
    int card;
    struct mixer *mixer;
    struct audio_route *ar;
    audio_devices_t out_devices;
    audio_devices_t offload_devices; /* AUDIO_DEVICE_NONE without an offload stream */
    audio_devices_t in_device;
    audio_mode_t mode;
    bool mic_mute;
    bool bt_nrec;     /* the phone, not the headset, reduces noise and echo */
    bool bt_wideband; /* the headset negotiated 16 kHz speech */
    struct mainline_stream_out *output;
    struct mainline_stream_out *fast_output;
    struct mainline_stream_in *input;
    struct mainline_stream_in *voice_record;
    struct pcm *voice_rx;
    struct pcm *voice_tx;
};

struct mainline_stream_out {
    struct audio_stream_out stream;

    pthread_mutex_t lock; /* protects pcm and counters; take after the device lock */
    struct mainline_audio_device *dev;
    struct pcm_config config;
    unsigned int pcm_device;
    struct pcm *pcm;
    bool standby;
    audio_devices_t devices;
    uint64_t frames_written;
};

struct mainline_stream_in {
    struct audio_stream_in stream;

    pthread_mutex_t lock;
    struct mainline_audio_device *dev;
    struct pcm_config config;
    unsigned int pcm_device;
    struct pcm *pcm;
    bool standby;
    audio_devices_t device;
    audio_source_t source;
    int64_t frames_read;
};

static const struct pcm_config playback_config = {
    .channels = 2,
    .rate = SAMPLE_RATE,
    .period_size = PLAYBACK_PERIOD_SIZE,
    .period_count = PLAYBACK_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
    .start_threshold = PLAYBACK_PERIOD_SIZE * 2,
    .avail_min = PLAYBACK_PERIOD_SIZE,
};

static const struct pcm_config fast_config = {
    .channels = 2,
    .rate = SAMPLE_RATE,
    .period_size = FAST_PERIOD_SIZE,
    .period_count = FAST_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
    .start_threshold = FAST_PERIOD_SIZE * FAST_PERIOD_COUNT,
    .avail_min = FAST_PERIOD_SIZE,
};

static const struct pcm_config capture_config = {
    .channels = 1,
    .rate = SAMPLE_RATE,
    .period_size = CAPTURE_PERIOD_SIZE,
    .period_count = CAPTURE_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
};

static const struct pcm_config voice_config = {
    .channels = 1,
    .rate = VOICE_SAMPLE_RATE,
    .period_size = VOICE_PERIOD_SIZE,
    .period_count = VOICE_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
    .start_threshold = 1,
    .stop_threshold = INT32_MAX,
};

/* Find the card by its ALSA id so that a USB card enumerated first does not win. */
static int find_card(void)
{
    char path[64], id[32];

    for (int card = 0; card < 8; card++) {
        snprintf(path, sizeof(path), "/proc/asound/card%d/id", card);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        bool match = fgets(id, sizeof(id), f) && !strncmp(id, CARD_ID, strlen(CARD_ID));
        fclose(f);
        if (match)
            return card;
    }
    ALOGW("card %s not found, using card 0", CARD_ID);
    return 0;
}

/* Devices without a path of their own play on the speaker */
static bool uses_speaker(audio_devices_t out)
{
    return (out & AUDIO_DEVICE_OUT_SPEAKER) ||
           !(out & (AUDIO_DEVICE_OUT_EARPIECE | DEVICE_OUT_ALL_HEADPHONES | DEVICE_OUT_ALL_SCO));
}

/* Connects the front end of one output, the prefix selects which. */
static void apply_output_paths(struct mainline_audio_device *adev, const char *prefix,
                               audio_devices_t devices)
{
    static const struct {
        audio_devices_t devices;
        const char *path;
    } paths[] = {
        { AUDIO_DEVICE_OUT_EARPIECE, "earpiece" },
        { DEVICE_OUT_ALL_HEADPHONES, "headphones" },
        { DEVICE_OUT_ALL_SCO, "bt-sco" },
        { AUDIO_DEVICE_OUT_SPEAKER, "speaker" },
    };
    char name[32];

    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if (!(devices & paths[i].devices))
            continue;
        snprintf(name, sizeof(name), "%s%s", prefix, paths[i].path);
        audio_route_apply_path(adev->ar, name);
    }
}

/*
 * Must be called with the device lock held. Rebuilds the whole mixer state
 * from the current output and input devices.
 */
static void apply_routes(struct mainline_audio_device *adev)
{
    audio_devices_t out = adev->out_devices;
    audio_devices_t in = adev->in_device;
    bool headphones = out & DEVICE_OUT_ALL_HEADPHONES;
    bool sco = out & DEVICE_OUT_ALL_SCO;
    bool speaker = uses_speaker(out);

    if (!adev->ar)
        return;

    audio_route_reset(adev->ar);

    /*
     * The policy does not route outputs without active tracks. Leave them out
     * while another one plays, or it is also heard on their last device.
     */
    bool fast = adev->fast_output && !adev->fast_output->standby;

    if (!fast || adev->mode == AUDIO_MODE_IN_CALL || (adev->output && !adev->output->standby))
        apply_output_paths(adev, "", speaker ? out | AUDIO_DEVICE_OUT_SPEAKER : out);
    if (fast)
        apply_output_paths(adev, "fast-", adev->fast_output->devices);
    apply_output_paths(adev, "offload-", adev->offload_devices);

    if (adev->voice_record)
        audio_route_apply_path(adev->ar, "voice-record");

    if (adev->input) {
        if (in == AUDIO_DEVICE_IN_WIRED_HEADSET)
            audio_route_apply_path(adev->ar, "headset-mic");
        else if (in == AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET)
            audio_route_apply_path(adev->ar, "bt-sco-mic");
        else
            audio_route_apply_path(adev->ar, "main-mic");
    }

    if (adev->mode == AUDIO_MODE_IN_CALL) {
        if (out & AUDIO_DEVICE_OUT_EARPIECE)
            audio_route_apply_path(adev->ar, "voice-earpiece");
        if (headphones)
            audio_route_apply_path(adev->ar, "voice-headphones");
        if (speaker)
            audio_route_apply_path(adev->ar, "voice-speaker");
        if (sco)
            audio_route_apply_path(adev->ar, "voice-bt-sco");

        if (sco)
            audio_route_apply_path(adev->ar, "voice-bt-sco-mic");
        else if (headphones || in == AUDIO_DEVICE_IN_WIRED_HEADSET)
            audio_route_apply_path(adev->ar, "voice-headset-mic");
        else
            audio_route_apply_path(adev->ar, "voice-main-mic");
    }

    audio_route_update_mixer(adev->ar);
    ALOGV("%s: out %#x in %#x mode %d", __func__, out, adev->input ? in : 0, adev->mode);
}

/* Must be called with the device lock held. Sends the calibration of the call devices. */
static void send_voice_cal(struct mainline_audio_device *adev)
{
    audio_devices_t out = adev->out_devices;
    uint32_t tx_acdb_id = 4, rx_acdb_id = 7;

    if (out & DEVICE_OUT_ALL_HEADPHONES) {
        tx_acdb_id = 8;
        rx_acdb_id = 10;
    }
    if (uses_speaker(out)) {
        tx_acdb_id = 11;
        rx_acdb_id = 15;
    }
    if (out & DEVICE_OUT_ALL_SCO) {
        if (adev->bt_wideband) {
            tx_acdb_id = adev->bt_nrec ? 68 : 61;
        } else {
            tx_acdb_id = adev->bt_nrec ? 51 : 49;
        }
        rx_acdb_id = adev->bt_nrec ? 50 : 48;
    }
    voice_acdb_send_cal(tx_acdb_id, rx_acdb_id, adev->voice_rx != NULL);
}

/* Must be called with the device lock held, after a device or the mode changed. */
static void select_devices(struct mainline_audio_device *adev)
{
    apply_routes(adev);
    if (adev->ar && adev->mode == AUDIO_MODE_IN_CALL)
        send_voice_cal(adev);
}

static struct pcm *open_pcm(int card, unsigned int device, unsigned int flags,
                            struct pcm_config *config)
{
    for (int i = 0; i < PCM_OPEN_RETRIES; i++) {
        struct pcm *pcm = pcm_open(card, device, flags, config);
        if (pcm && pcm_is_ready(pcm))
            return pcm;
        ALOGE("cannot open pcm %d,%u: %s", card, device, pcm ? pcm_get_error(pcm) : "no memory");
        if (pcm)
            pcm_close(pcm);
        usleep(PCM_OPEN_WAIT_MS * 1000);
    }
    return NULL;
}

static void stop_voice_call(struct mainline_audio_device *adev)
{
    if (adev->voice_tx) {
        pcm_close(adev->voice_tx);
        adev->voice_tx = NULL;
    }
    if (adev->voice_rx) {
        pcm_close(adev->voice_rx);
        adev->voice_rx = NULL;
    }
}

static unsigned int select_voice_pcm(void)
{
    int override = property_get_int32("persist.vendor.audio.voice_pcm", 0);
    if (override > 0)
        return (unsigned int)override;

    char slot[PROPERTY_VALUE_MAX];
    property_get("vendor.calls.ims_slotid", slot, "-1");
    if (!strcmp(slot, "1"))
        return 4; /* VoiceMMode2 */
    if (!strcmp(slot, "0"))
        return PCM_VOICE; /* VoiceMMode1 */

    property_get("vendor.calls.slotid", slot, "-1");
    if (!strcmp(slot, "1"))
        return 4;
    if (!strcmp(slot, "0"))
        return PCM_VOICE;

    char sim[PROPERTY_VALUE_MAX];
    property_get("gsm.sim.state", sim, "");
    if (!strncmp(sim, "ABSENT,", 7) || !strncmp(sim, "NOT_READY,", 10))
        return 4;

    return PCM_VOICE;
}

static void start_voice_call(struct mainline_audio_device *adev)
{
    struct pcm_config cfg = voice_config;
    unsigned int voice_pcm = select_voice_pcm();

    if (adev->voice_rx || adev->voice_tx)
        return;

    adev->voice_rx = open_pcm(adev->card, voice_pcm, PCM_OUT, &cfg);
    if (!adev->voice_rx) {
        ALOGW("%s: failed to open voice PCM %u RX", __func__, voice_pcm);
        return;
    }
    adev->voice_tx = open_pcm(adev->card, voice_pcm, PCM_IN, &cfg);
    if (!adev->voice_tx) {
        ALOGW("%s: failed to open voice PCM %u TX", __func__, voice_pcm);
        pcm_close(adev->voice_rx);
        adev->voice_rx = NULL;
        return;
    }

    if (pcm_prepare(adev->voice_rx) < 0)
        ALOGW("%s: voice PCM %u RX prepare failed: %s", __func__, voice_pcm, pcm_get_error(adev->voice_rx));
    if (pcm_prepare(adev->voice_tx) < 0)
        ALOGW("%s: voice PCM %u TX prepare failed: %s", __func__, voice_pcm, pcm_get_error(adev->voice_tx));
    ALOGI("%s: voice PCM %u RX/TX prepared", __func__, voice_pcm);
}

/* ---------------------------------------------------------------------- */
/* Output stream */

static uint32_t out_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct mainline_stream_out *)stream)->config.rate;
}

static int out_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return -ENOSYS;
}

static size_t out_get_buffer_size(const struct audio_stream *stream)
{
    const struct mainline_stream_out *out = (const struct mainline_stream_out *)stream;

    return out->config.period_size *
           audio_stream_out_frame_size((const struct audio_stream_out *)stream);
}

static audio_channel_mask_t out_get_channels(const struct audio_stream *stream)
{
    return AUDIO_CHANNEL_OUT_STEREO;
}

static audio_format_t out_get_format(const struct audio_stream *stream)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int out_set_format(struct audio_stream *stream, audio_format_t format)
{
    return -ENOSYS;
}

/* Must be called with the device and stream locks held. */
static int start_output(struct mainline_stream_out *out)
{
    struct mainline_audio_device *adev = out->dev;

    out->standby = false;
    apply_routes(adev);
    out->pcm = open_pcm(adev->card, out->pcm_device, PCM_OUT | PCM_MONOTONIC, &out->config);
    if (!out->pcm) {
        out->standby = true;
        return -ENODEV;
    }
    return 0;
}

/* Must be called with the stream lock held. */
static void do_out_standby(struct mainline_stream_out *out)
{
    if (!out->standby) {
        pcm_close(out->pcm);
        out->pcm = NULL;
        out->standby = true;
    }
}

static int out_standby(struct audio_stream *stream)
{
    struct mainline_stream_out *out = (struct mainline_stream_out *)stream;
    struct mainline_audio_device *adev = out->dev;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&out->lock);
    if (!out->standby) {
        do_out_standby(out);
        apply_routes(adev);
    }
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int out_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int out_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct mainline_stream_out *out = (struct mainline_stream_out *)stream;
    struct mainline_audio_device *adev = out->dev;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    char value[32];

    if (!parms)
        return -ENOMEM;

    if (str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_ROUTING, value, sizeof(value)) >= 0) {
        audio_devices_t devices = (audio_devices_t)atoi(value);

        if (devices != AUDIO_DEVICE_NONE && devices != out->devices) {
            pthread_mutex_lock(&adev->lock);
            pthread_mutex_lock(&out->lock);
            do_out_standby(out);
            out->devices = devices;
            if (out == adev->output) {
                /* The primary output takes the call along */
                if (adev->mode == AUDIO_MODE_IN_CALL)
                    stop_voice_call(adev);
                adev->out_devices = devices;
            }
            select_devices(adev);
            if (out == adev->output && adev->mode == AUDIO_MODE_IN_CALL)
                start_voice_call(adev);
            pthread_mutex_unlock(&out->lock);
            pthread_mutex_unlock(&adev->lock);
        }
    }

    str_parms_destroy(parms);
    return 0;
}

static char *out_get_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static uint32_t out_get_latency(const struct audio_stream_out *stream)
{
    const struct mainline_stream_out *out = (const struct mainline_stream_out *)stream;

    return out->config.period_size * out->config.period_count * 1000 / out->config.rate;
}

static int out_set_volume(struct audio_stream_out *stream, float left, float right)
{
    return -ENOSYS;
}

static ssize_t out_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
    struct mainline_stream_out *out = (struct mainline_stream_out *)stream;
    struct mainline_audio_device *adev = out->dev;
    size_t frame_size = audio_stream_out_frame_size(stream);
    int ret = 0;

    pthread_mutex_lock(&out->lock);
    if (out->standby) {
        /* The device lock goes first */
        pthread_mutex_unlock(&out->lock);
        pthread_mutex_lock(&adev->lock);
        pthread_mutex_lock(&out->lock);
        if (out->standby)
            ret = start_output(out);
        pthread_mutex_unlock(&adev->lock);
        if (ret)
            goto exit;
    }

    ret = pcm_write(out->pcm, buffer, bytes);
    if (ret == 0) {
        out->frames_written += bytes / frame_size;
    } else {
        ALOGW("pcm_write: %s", pcm_get_error(out->pcm));
        do_out_standby(out);
    }

exit:
    pthread_mutex_unlock(&out->lock);
    if (ret != 0) {
        /* Keep AudioFlinger's timing sane while the device is unavailable */
        usleep(bytes * 1000000LL / frame_size / out->config.rate);
    }
    return bytes;
}

static int out_get_render_position(const struct audio_stream_out *stream, uint32_t *dsp_frames)
{
    return -ENOSYS;
}

static int out_get_presentation_position(const struct audio_stream_out *stream,
                                         uint64_t *frames, struct timespec *timestamp)
{
    struct mainline_stream_out *out = (struct mainline_stream_out *)stream;
    unsigned int avail;
    int ret = -ENODATA;

    pthread_mutex_lock(&out->lock);
    if (out->pcm && pcm_get_htimestamp(out->pcm, &avail, timestamp) == 0) {
        uint64_t queued = pcm_get_buffer_size(out->pcm) - avail;

        if (out->frames_written >= queued) {
            *frames = out->frames_written - queued;
            ret = 0;
        }
    }
    pthread_mutex_unlock(&out->lock);
    return ret;
}

static int out_add_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int out_remove_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *stream, int64_t *timestamp)
{
    return -ENOSYS;
}

/* ---------------------------------------------------------------------- */
/* Input stream */

static uint32_t in_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct mainline_stream_in *)stream)->config.rate;
}

static int in_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return -ENOSYS;
}

static size_t in_get_buffer_size(const struct audio_stream *stream)
{
    const struct mainline_stream_in *in = (const struct mainline_stream_in *)stream;

    return in->config.period_size * audio_stream_in_frame_size(&in->stream);
}

static audio_channel_mask_t in_get_channels(const struct audio_stream *stream)
{
    const struct mainline_stream_in *in = (const struct mainline_stream_in *)stream;

    if (in->pcm_device == PCM_VOICE_RECORD)
        return AUDIO_CHANNEL_IN_MONO;
    return audio_channel_in_mask_from_count(in->config.channels);
}

static audio_format_t in_get_format(const struct audio_stream *stream)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int in_set_format(struct audio_stream *stream, audio_format_t format)
{
    return -ENOSYS;
}

static void do_in_standby(struct mainline_stream_in *in)
{
    if (!in->standby) {
        pcm_close(in->pcm);
        in->pcm = NULL;
        in->standby = true;
    }
}

static int in_standby(struct audio_stream *stream)
{
    struct mainline_stream_in *in = (struct mainline_stream_in *)stream;

    pthread_mutex_lock(&in->lock);
    do_in_standby(in);
    pthread_mutex_unlock(&in->lock);
    return 0;
}

static int in_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int in_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct mainline_stream_in *in = (struct mainline_stream_in *)stream;
    struct mainline_audio_device *adev = in->dev;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    char value[32];

    if (!parms)
        return -ENOMEM;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&in->lock);
    if (str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_INPUT_SOURCE, value, sizeof(value)) >= 0)
        in->source = (audio_source_t)atoi(value);
    if (str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_ROUTING, value, sizeof(value)) >= 0) {
        audio_devices_t device = (audio_devices_t)atoi(value);

        if (device != AUDIO_DEVICE_NONE && device != in->device && in == adev->input) {
            do_in_standby(in);
            in->device = device;
            adev->in_device = device;
            select_devices(adev);
        }
    }
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_unlock(&adev->lock);

    str_parms_destroy(parms);
    return 0;
}

static char *in_get_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static int in_set_gain(struct audio_stream_in *stream, float gain)
{
    return 0;
}

/*
 * The DSP delivers the near end of the call on the left and the far end on the
 * right channel. Clients get the side they asked for or a mix of both, in mono.
 */
static int read_voice_record(struct mainline_stream_in *in, int16_t *buffer, size_t frames)
{
    int16_t stereo[CAPTURE_PERIOD_SIZE * 2];

    while (frames) {
        size_t n = frames < CAPTURE_PERIOD_SIZE ? frames : CAPTURE_PERIOD_SIZE;
        int ret = pcm_read(in->pcm, stereo, n * 2 * sizeof(int16_t));

        if (ret)
            return ret;
        for (size_t i = 0; i < n; i++) {
            int32_t near = stereo[2 * i], far = stereo[2 * i + 1];

            if (in->source == AUDIO_SOURCE_VOICE_UPLINK)
                far = 0;
            else if (in->source == AUDIO_SOURCE_VOICE_DOWNLINK)
                near = 0;
            near += far;
            buffer[i] = near > INT16_MAX ? INT16_MAX : near < INT16_MIN ? INT16_MIN : near;
        }
        buffer += n;
        frames -= n;
    }
    return 0;
}

static ssize_t in_read(struct audio_stream_in *stream, void *buffer, size_t bytes)
{
    struct mainline_stream_in *in = (struct mainline_stream_in *)stream;
    struct mainline_audio_device *adev = in->dev;
    size_t frame_size = audio_stream_in_frame_size(stream);
    int ret = 0;

    pthread_mutex_lock(&in->lock);
    if (in->standby) {
        in->pcm = open_pcm(adev->card, in->pcm_device, PCM_IN | PCM_MONOTONIC, &in->config);
        if (!in->pcm) {
            ret = -ENODEV;
            goto exit;
        }
        in->standby = false;
    }

    if (in->pcm_device == PCM_VOICE_RECORD)
        ret = read_voice_record(in, buffer, bytes / sizeof(int16_t));
    else
        ret = pcm_read(in->pcm, buffer, bytes);
    if (ret == 0) {
        in->frames_read += bytes / frame_size;
        /* The voice service mutes the near end of a call by itself */
        if (adev->mic_mute && in->pcm_device != PCM_VOICE_RECORD)
            memset(buffer, 0, bytes);
    } else {
        ALOGW("pcm_read: %s", pcm_get_error(in->pcm));
        do_in_standby(in);
    }

exit:
    pthread_mutex_unlock(&in->lock);
    if (ret != 0) {
        memset(buffer, 0, bytes);
        usleep(bytes * 1000000LL / frame_size / in->config.rate);
    }
    return bytes;
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in *stream)
{
    return 0;
}

static int in_get_capture_position(const struct audio_stream_in *stream, int64_t *frames,
                                   int64_t *time)
{
    struct mainline_stream_in *in = (struct mainline_stream_in *)stream;
    struct timespec ts;
    unsigned int avail;
    int ret = -ENOSYS;

    pthread_mutex_lock(&in->lock);
    if (in->pcm && pcm_get_htimestamp(in->pcm, &avail, &ts) == 0) {
        *frames = in->frames_read + avail;
        *time = ts.tv_sec * 1000000000LL + ts.tv_nsec;
        ret = 0;
    }
    pthread_mutex_unlock(&in->lock);
    return ret;
}

static int in_add_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int in_remove_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

/* ---------------------------------------------------------------------- */
/* Device */

static void route_offload(void *cookie, audio_devices_t devices)
{
    struct mainline_audio_device *adev = cookie;

    pthread_mutex_lock(&adev->lock);
    if (adev->offload_devices != devices) {
        adev->offload_devices = devices;
        select_devices(adev);
    }
    pthread_mutex_unlock(&adev->lock);
}

static int adev_open_output_stream(struct audio_hw_device *dev, audio_io_handle_t handle,
                                   audio_devices_t devices, audio_output_flags_t flags,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out, const char *address)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)dev;
    struct mainline_stream_out *out;
    bool fast = (flags & AUDIO_OUTPUT_FLAG_FAST) && !(flags & AUDIO_OUTPUT_FLAG_PRIMARY);

    *stream_out = NULL;

    if (flags & AUDIO_OUTPUT_FLAG_COMPRESS_OFFLOAD) {
        if (!offload_supports(config))
            return -EINVAL;
        int ret = offload_open_stream(adev->card, adev->mixer, config, route_offload, adev,
                                      stream_out);
        if (!ret) {
            route_offload(adev, devices);
            ALOGI("%s: offload format %#x devices %#x", __func__, config->format, devices);
        }
        return ret;
    }

    if (config->format != AUDIO_FORMAT_PCM_16_BIT || config->sample_rate != SAMPLE_RATE ||
        config->channel_mask != AUDIO_CHANNEL_OUT_STEREO) {
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        config->sample_rate = SAMPLE_RATE;
        config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
        return -EINVAL;
    }

    out = calloc(1, sizeof(*out));
    if (!out)
        return -ENOMEM;

    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.add_audio_effect = out_add_audio_effect;
    out->stream.common.remove_audio_effect = out_remove_audio_effect;
    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
    out->stream.get_presentation_position = out_get_presentation_position;

    pthread_mutex_init(&out->lock, NULL);
    out->dev = adev;
    out->config = fast ? fast_config : playback_config;
    out->pcm_device = fast ? PCM_FAST : PCM_PLAYBACK;
    out->standby = true;
    out->devices = devices;

    pthread_mutex_lock(&adev->lock);
    if (fast) {
        adev->fast_output = out;
    } else {
        adev->output = out;
        if (devices != AUDIO_DEVICE_NONE)
            adev->out_devices = devices;
    }
    select_devices(adev);
    pthread_mutex_unlock(&adev->lock);

    *stream_out = &out->stream;
    ALOGI("%s: devices %#x flags %#x", __func__, devices, flags);
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device *dev, struct audio_stream_out *stream)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)dev;
    struct mainline_stream_out *out = (struct mainline_stream_out *)stream;

    if (offload_is_stream(stream)) {
        offload_close_stream(stream);
        route_offload(adev, AUDIO_DEVICE_NONE);
        return;
    }

    out_standby(&stream->common);
    pthread_mutex_lock(&adev->lock);
    if (adev->output == out)
        adev->output = NULL;
    if (adev->fast_output == out) {
        adev->fast_output = NULL;
        select_devices(adev);
    }
    pthread_mutex_unlock(&adev->lock);
    pthread_mutex_destroy(&out->lock);
    free(out);
}

/*
 * Must be called with the device lock held. The rate and the calibration only
 * take effect when a stream opens, so restart whatever uses the headset.
 */
static void apply_bt_sco_config(struct mainline_audio_device *adev)
{
    struct mainline_stream_out *out = adev->output;
    struct mainline_stream_out *fast = adev->fast_output;
    struct mainline_stream_in *in = adev->input;
    bool sco_out = adev->out_devices & DEVICE_OUT_ALL_SCO;
    bool sco_in = in && adev->in_device == AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET;
    bool sco_call = sco_out && adev->mode == AUDIO_MODE_IN_CALL;

    if (out)
        pthread_mutex_lock(&out->lock);
    if (fast)
        pthread_mutex_lock(&fast->lock);
    if (in)
        pthread_mutex_lock(&in->lock);

    if (out && sco_out)
        do_out_standby(out);
    if (fast && (fast->devices & DEVICE_OUT_ALL_SCO))
        do_out_standby(fast);
    if (sco_in)
        do_in_standby(in);
    if (sco_call)
        stop_voice_call(adev);

    if (adev->mixer) {
        struct mixer_ctl *ctl = mixer_get_ctl_by_name(adev->mixer, "BT SampleRate");

        if (!ctl || mixer_ctl_set_enum_by_string(ctl, adev->bt_wideband ? "KHZ_16" : "KHZ_8"))
            ALOGE("%s: cannot set the Bluetooth sample rate", __func__);
    }

    if (sco_call) {
        select_devices(adev);
        start_voice_call(adev);
    }

    if (in)
        pthread_mutex_unlock(&in->lock);
    if (fast)
        pthread_mutex_unlock(&fast->lock);
    if (out)
        pthread_mutex_unlock(&out->lock);
}

static int adev_set_parameters(struct audio_hw_device *dev, const char *kvpairs)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)dev;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    char value[32];

    if (!parms)
        return -ENOMEM;

    pthread_mutex_lock(&adev->lock);
    bool nrec = adev->bt_nrec, wideband = adev->bt_wideband;

    if (str_parms_get_str(parms, AUDIO_PARAMETER_KEY_BT_NREC, value, sizeof(value)) >= 0)
        nrec = !strcmp(value, AUDIO_PARAMETER_VALUE_ON);
    if (str_parms_get_str(parms, AUDIO_PARAMETER_KEY_BT_SCO_WB, value, sizeof(value)) >= 0)
        wideband = !strcmp(value, AUDIO_PARAMETER_VALUE_ON);

    if (nrec != adev->bt_nrec || wideband != adev->bt_wideband) {
        adev->bt_nrec = nrec;
        adev->bt_wideband = wideband;
        apply_bt_sco_config(adev);
        ALOGI("%s: Bluetooth calls: wideband %d nrec %d", __func__, wideband, nrec);
    }
    pthread_mutex_unlock(&adev->lock);

    str_parms_destroy(parms);
    return 0;
}

static char *adev_get_parameters(const struct audio_hw_device *dev, const char *keys)
{
    return strdup("");
}

static int adev_init_check(const struct audio_hw_device *dev)
{
    const struct mainline_audio_device *adev = (const struct mainline_audio_device *)dev;

    return adev->ar ? 0 : -ENODEV;
}

static int adev_set_voice_volume(struct audio_hw_device *dev, float volume)
{
    return voice_acdb_set_volume(volume);
}

static int adev_set_master_volume(struct audio_hw_device *dev, float volume)
{
    return -ENOSYS;
}

static int adev_get_master_volume(struct audio_hw_device *dev, float *volume)
{
    return -ENOSYS;
}

static int adev_set_master_mute(struct audio_hw_device *dev, bool muted)
{
    return -ENOSYS;
}

static int adev_get_master_mute(struct audio_hw_device *dev, bool *muted)
{
    return -ENOSYS;
}

static int adev_set_mode(struct audio_hw_device *dev, audio_mode_t mode)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    if (adev->mode != mode) {
        if (adev->mode == AUDIO_MODE_IN_CALL)
            stop_voice_call(adev);
        adev->mode = mode;
        select_devices(adev);
        if (mode == AUDIO_MODE_IN_CALL)
            start_voice_call(adev);
    }
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_set_mic_mute(struct audio_hw_device *dev, bool state)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    adev->mic_mute = state;
    voice_acdb_set_mic_mute(state);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state)
{
    *state = ((const struct mainline_audio_device *)dev)->mic_mute;
    return 0;
}

static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev,
                                         const struct audio_config *config)
{
    return CAPTURE_PERIOD_SIZE * audio_channel_count_from_in_mask(config->channel_mask) *
           sizeof(int16_t);
}

static int adev_open_input_stream(struct audio_hw_device *dev, audio_io_handle_t handle,
                                  audio_devices_t devices, struct audio_config *config,
                                  struct audio_stream_in **stream_in,
                                  audio_input_flags_t flags, const char *address,
                                  audio_source_t source)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)dev;
    struct mainline_stream_in *in;
    unsigned int channels = audio_channel_count_from_in_mask(config->channel_mask);
    bool voice_record = devices == AUDIO_DEVICE_IN_VOICE_CALL;

    *stream_in = NULL;

    /* AudioFlinger resamples and remixes when we propose a supported config */
    if (config->format != AUDIO_FORMAT_PCM_16_BIT || config->sample_rate != SAMPLE_RATE ||
        (channels != 1 && (channels != 2 || voice_record))) {
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        config->sample_rate = SAMPLE_RATE;
        config->channel_mask = AUDIO_CHANNEL_IN_MONO;
        return -EINVAL;
    }

    pthread_mutex_lock(&adev->lock);
    if (voice_record ? adev->voice_record : adev->input) {
        /* One capture front end each: the policy should never open a second one */
        pthread_mutex_unlock(&adev->lock);
        ALOGE("%s: an input stream is already open", __func__);
        return -EBUSY;
    }
    pthread_mutex_unlock(&adev->lock);

    in = calloc(1, sizeof(*in));
    if (!in)
        return -ENOMEM;

    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = in_dump;
    in->stream.common.set_parameters = in_set_parameters;
    in->stream.common.get_parameters = in_get_parameters;
    in->stream.common.add_audio_effect = in_add_audio_effect;
    in->stream.common.remove_audio_effect = in_remove_audio_effect;
    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;
    in->stream.get_capture_position = in_get_capture_position;

    pthread_mutex_init(&in->lock, NULL);
    in->dev = adev;
    in->config = capture_config;
    in->config.channels = voice_record ? 2 : channels;
    in->pcm_device = voice_record ? PCM_VOICE_RECORD : PCM_CAPTURE;
    in->standby = true;
    in->device = devices;
    in->source = source;

    pthread_mutex_lock(&adev->lock);
    if (voice_record) {
        adev->voice_record = in;
    } else {
        adev->input = in;
        if (devices != AUDIO_DEVICE_NONE)
            adev->in_device = devices;
    }
    select_devices(adev);
    pthread_mutex_unlock(&adev->lock);

    *stream_in = &in->stream;
    ALOGI("%s: device %#x source %d channels %u", __func__, devices, source, channels);
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device *dev, struct audio_stream_in *stream)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)dev;
    struct mainline_stream_in *in = (struct mainline_stream_in *)stream;

    in_standby(&stream->common);
    pthread_mutex_lock(&adev->lock);
    if (adev->input == in || adev->voice_record == in) {
        if (adev->input == in)
            adev->input = NULL;
        else
            adev->voice_record = NULL;
        select_devices(adev);
    }
    pthread_mutex_unlock(&adev->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

static int adev_dump(const audio_hw_device_t *device, int fd)
{
    return 0;
}

static int adev_close(hw_device_t *device)
{
    struct mainline_audio_device *adev = (struct mainline_audio_device *)device;

    if (adev->ar)
        audio_route_free(adev->ar);
    stop_voice_call(adev);
    if (adev->mixer)
        mixer_close(adev->mixer);
    pthread_mutex_destroy(&adev->lock);
    free(adev);
    return 0;
}

static int adev_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
    struct mainline_audio_device *adev;

    if (strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0)
        return -EINVAL;

    adev = calloc(1, sizeof(*adev));
    if (!adev)
        return -ENOMEM;

    adev->device.common.tag = HARDWARE_DEVICE_TAG;
    adev->device.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    adev->device.common.module = (struct hw_module_t *)module;
    adev->device.common.close = adev_close;

    adev->device.init_check = adev_init_check;
    adev->device.set_voice_volume = adev_set_voice_volume;
    adev->device.set_master_volume = adev_set_master_volume;
    adev->device.get_master_volume = adev_get_master_volume;
    adev->device.set_master_mute = adev_set_master_mute;
    adev->device.get_master_mute = adev_get_master_mute;
    adev->device.set_mode = adev_set_mode;
    adev->device.set_mic_mute = adev_set_mic_mute;
    adev->device.get_mic_mute = adev_get_mic_mute;
    adev->device.set_parameters = adev_set_parameters;
    adev->device.get_parameters = adev_get_parameters;
    adev->device.get_input_buffer_size = adev_get_input_buffer_size;
    adev->device.open_output_stream = adev_open_output_stream;
    adev->device.close_output_stream = adev_close_output_stream;
    adev->device.open_input_stream = adev_open_input_stream;
    adev->device.close_input_stream = adev_close_input_stream;
    adev->device.dump = adev_dump;

    pthread_mutex_init(&adev->lock, NULL);
    adev->mode = AUDIO_MODE_NORMAL;
    adev->out_devices = AUDIO_DEVICE_OUT_SPEAKER;
    adev->in_device = AUDIO_DEVICE_IN_BUILTIN_MIC;
    adev->bt_nrec = true;

    /*
     * The sound card appears once the ADSP audio services are up (pd-mapper
     * must be running), which can be after audioserver starts.
     */
    for (int i = 0; i < 100; i++) {
        adev->card = find_card();
        adev->mixer = mixer_open(adev->card);
        if (adev->mixer)
            break;
        usleep(100000);
    }
    if (!adev->mixer) {
        ALOGE("unable to open the mixer of card %d", adev->card);
        adev_close(&adev->device.common);
        return -ENODEV;
    }

    adev->ar = audio_route_init(adev->card, MIXER_XML_PATH);
    if (!adev->ar) {
        ALOGE("unable to init audio route from %s", MIXER_XML_PATH);
        adev_close(&adev->device.common);
        return -ENODEV;
    }

    voice_acdb_init();

    pthread_mutex_lock(&adev->lock);
    apply_bt_sco_config(adev);
    select_devices(adev);
    pthread_mutex_unlock(&adev->lock);

    *device = &adev->device.common;
    ALOGI("opened card %d", adev->card);
    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = adev_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "a9y18qlte mainline audio HAL",
        .author = "The LineageOS Project",
        .methods = &hal_module_methods,
    },
};

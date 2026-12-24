/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Compressed playback: the ADSP decodes MP3, AAC and FLAC from a large buffer
 * (MultiMedia3 front end), so the CPUs can sleep while music plays.
 *
 * AudioFlinger uses the stream in non-blocking mode. A write that does not fit
 * and a drain are finished by the callback thread, which waits in the kernel
 * without holding the stream lock and then notifies AudioFlinger.
 */

#define LOG_TAG "audio_hw_offload"
/* #define LOG_NDEBUG 0 */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>

#include <cutils/str_parms.h>
#include <log/log.h>
#include <sound/compress_offload.h>
#include <sound/compress_params.h>
#include <system/audio.h>
#include <system/thread_defs.h>
#include <tinycompress/tinycompress.h>

#include "offload.h"

#define COMPRESS_PLAYBACK 10
#define VOLUME_CTL "MultiMedia3 Playback Volume"

/* 1 MB holds about a minute of 128 kbit/s music */
#define FRAGMENT_SIZE (32 * 1024)
#define FRAGMENTS 32

#define LATENCY_MS 96

/* An early drain notice comes this long before the last sample has been played */
#define DRAIN_EARLY_NS 200000000LL

/* AAC with SBR runs its core decoder at half of the output rate */
#define MAX_SBR_CORE_RATE 24000

enum offload_state {
    STATE_IDLE,    /* nothing started since open, standby or flush */
    STATE_PLAYING,
    STATE_PAUSED,
};

enum offload_cmd {
    CMD_NONE,
    CMD_WAIT_FOR_SPACE,
    CMD_PARTIAL_DRAIN,
    CMD_DRAIN,
    CMD_ERROR,
    CMD_EXIT,
};

struct offload_stream {
    struct audio_stream_out stream;

    offload_route_t route;
    void *route_cookie;
    int card;
    struct mixer_ctl *volume_ctl;

    audio_format_t format;
    uint32_t sample_rate;
    audio_channel_mask_t channel_mask;
    uint32_t bit_rate;
    uint32_t bit_width;

    pthread_mutex_t lock; /* protects everything below */
    pthread_cond_t cond;  /* signals changes of cmd and busy */
    pthread_t thread;
    enum offload_cmd cmd;
    bool busy;     /* the thread uses compr without the lock */
    bool aborted;  /* the running command was cut short, do not report it */

    struct compress *compr;
    enum offload_state state;
    bool drained;  /* played to the very end, reopen for more data */
    bool has_data; /* written since the last drain or flush */
    struct compr_gapless_mdata gapless;
    bool send_gapless;
    uint64_t track_start; /* position of the current track, in kernel frames */
    int64_t track_end;    /* time when the last track is over after an early notice */

    stream_callback_t callback;
    void *callback_cookie;
};

static bool is_he_aac(audio_format_t format)
{
    switch (format) {
    case AUDIO_FORMAT_AAC_HE_V1:
    case AUDIO_FORMAT_AAC_HE_V2:
    case AUDIO_FORMAT_AAC_ADTS_HE_V1:
    case AUDIO_FORMAT_AAC_ADTS_HE_V2:
        return true;
    default:
        return false;
    }
}

static bool format_supported(audio_format_t format)
{
    switch (format) {
    case AUDIO_FORMAT_MP3:
    case AUDIO_FORMAT_AAC_LC:
    case AUDIO_FORMAT_AAC_ADTS_LC:
    case AUDIO_FORMAT_FLAC:
        return true;
    default:
        return is_he_aac(format);
    }
}

bool offload_supports(const struct audio_config *config)
{
    uint32_t channels = audio_channel_count_from_out_mask(config->channel_mask);

    return format_supported(config->format) && channels >= 1 && channels <= 2 &&
           config->sample_rate >= 8000 && config->sample_rate <= 48000;
}

/*
 * Reads the sample size from a FLAC STREAMINFO block or frame header, because
 * the decoder drops everything when it does not match the stream. Returns the
 * length of the metadata in front of the first frame, which the DSP must not get.
 */
static size_t parse_flac(const uint8_t *data, size_t size, struct snd_dec_flac *flac)
{
    static const uint8_t sample_sizes[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };
    size_t pos = 0;

    if (size >= 4 && !memcmp(data, "fLaC", 4)) {
        bool last = false;

        pos = 4;
        while (!last && size - pos >= 4) {
            const uint8_t *block = data + pos;
            size_t length = block[1] << 16 | block[2] << 8 | block[3];

            last = block[0] & 0x80;
            if (length > size - pos - 4) {
                ALOGW("FLAC metadata does not fit in the first write");
                return 0;
            }
            if ((block[0] & 0x7f) == 0 && length >= 34) {
                block += 4;
                flac->min_blk_size = block[0] << 8 | block[1];
                flac->max_blk_size = block[2] << 8 | block[3];
                flac->min_frame_size = block[4] << 16 | block[5] << 8 | block[6];
                flac->max_frame_size = block[7] << 16 | block[8] << 8 | block[9];
                flac->sample_size = ((block[12] & 1) << 4 | block[13] >> 4) + 1;
            }
            pos += 4 + length;
        }
    }

    if (size - pos >= 4 && data[pos] == 0xff && (data[pos + 1] & 0xfe) == 0xf8) {
        uint8_t sample_size = sample_sizes[data[pos + 3] >> 1 & 7];
        uint8_t block_size = data[pos + 2] >> 4;

        if (sample_size)
            flac->sample_size = sample_size;
        /* A stream without STREAMINFO, for example from an MP4 file */
        if (!pos && !(data[pos + 1] & 1)) {
            if (block_size >= 8)
                flac->min_blk_size = 256 << (block_size - 8);
            else if (block_size >= 2 && block_size <= 5)
                flac->min_blk_size = 576 << (block_size - 2);
        }
    }
    return pos;
}

/* Must be called with the stream lock held. Skips *skip bytes of the first write. */
static int open_compress(struct offload_stream *out, const void *data, size_t size, size_t *skip)
{
    struct snd_codec codec = {
        .ch_in = audio_channel_count_from_out_mask(out->channel_mask),
        .ch_out = audio_channel_count_from_out_mask(out->channel_mask),
        .sample_rate = out->sample_rate,
        .bit_rate = out->bit_rate,
    };
    struct compr_config config = {
        .fragment_size = FRAGMENT_SIZE,
        .fragments = FRAGMENTS,
        .codec = &codec,
    };

    *skip = 0;
    switch (out->format) {
    case AUDIO_FORMAT_MP3:
        codec.id = SND_AUDIOCODEC_MP3;
        break;
    case AUDIO_FORMAT_FLAC:
        codec.id = SND_AUDIOCODEC_FLAC;
        codec.options.flac_d.sample_size = out->bit_width;
        codec.options.flac_d.min_blk_size = 16;
        codec.options.flac_d.max_blk_size = 65535;
        *skip = parse_flac(data, size, &codec.options.flac_d);
        break;
    default:
        codec.id = SND_AUDIOCODEC_AAC;
        codec.format = (out->format & AUDIO_FORMAT_MAIN_MASK) == AUDIO_FORMAT_AAC_ADTS ?
                SND_AUDIOSTREAMFORMAT_MP4ADTS : SND_AUDIOSTREAMFORMAT_RAW;
        if (is_he_aac(out->format) && codec.sample_rate > MAX_SBR_CORE_RATE)
            codec.sample_rate /= 2;
        break;
    }

    out->compr = compress_open(out->card, COMPRESS_PLAYBACK, COMPRESS_IN, &config);
    if (!out->compr || !is_compress_ready(out->compr)) {
        ALOGE("cannot open the compressed device: %s",
              out->compr ? compress_get_error(out->compr) : "no memory");
        if (out->compr)
            compress_close(out->compr);
        out->compr = NULL;
        return -ENODEV;
    }

    compress_nonblock(out->compr, out->callback != NULL);
    out->state = STATE_IDLE;
    out->drained = false;
    out->send_gapless = true;
    out->track_start = 0;
    ALOGI("opened format %#x rate %u (decoder %u) channels %u", out->format, out->sample_rate,
          codec.sample_rate, codec.ch_in);
    return 0;
}

/* Must be called with the stream lock held. */
static void queue_cmd(struct offload_stream *out, enum offload_cmd cmd)
{
    out->cmd = cmd;
    pthread_cond_broadcast(&out->cond);
}

/* Must be called with the stream lock held. Drops everything that was not played yet. */
static void stop_compress(struct offload_stream *out)
{
    out->cmd = CMD_NONE;
    out->aborted = out->busy;
    if (out->compr && out->state != STATE_IDLE && !out->drained && compress_stop(out->compr))
        ALOGW("stop: %s", compress_get_error(out->compr));
    while (out->busy)
        pthread_cond_wait(&out->cond, &out->lock);
    out->state = STATE_IDLE;
    out->send_gapless = true;
    out->has_data = false;
    out->track_start = 0;
    out->track_end = 0;
}

static int64_t now_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000000LL + now.tv_nsec;
}

/* Must be called with the stream lock held. */
static void close_compress(struct offload_stream *out)
{
    /* Players close the stream on the early notice, so let the track end first */
    if (out->state == STATE_PLAYING && out->track_end > now_ns()) {
        struct timespec end = {
            .tv_sec = out->track_end / 1000000000LL,
            .tv_nsec = out->track_end % 1000000000LL,
        };
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &end, NULL);
    }
    stop_compress(out);
    if (out->compr) {
        compress_close(out->compr);
        out->compr = NULL;
    }
}

/* Must be called with the stream lock held. */
static int get_kernel_frames(const struct offload_stream *out, uint64_t *frames, unsigned int *rate)
{
    unsigned long samples;

    if (!out->compr || out->state == STATE_IDLE)
        return -ENODATA;
    if (compress_get_tstamp(out->compr, &samples, rate) || !*rate)
        return -ENODATA;
    *frames = samples;
    return 0;
}

/* Must be called with the stream lock held. */
static int get_position(const struct offload_stream *out, uint64_t *frames)
{
    unsigned int rate;
    uint64_t position;
    int ret = get_kernel_frames(out, &position, &rate);

    if (ret)
        return ret;
    position = position > out->track_start ? position - out->track_start : 0;
    *frames = position * out->sample_rate / rate;
    return 0;
}

static bool wait_for_space(struct offload_stream *out, stream_callback_event_t *event)
{
    /* Report errors too: the next write then fails and tells AudioFlinger */
    compress_wait(out->compr, -1);
    *event = STREAM_CBK_EVENT_WRITE_READY;
    return true;
}

static bool drain(struct offload_stream *out, bool partial, stream_callback_event_t *event)
{
    int ret = -1;

    *event = STREAM_CBK_EVENT_DRAIN_READY;

    /*
     * AudioFlinger repeats a drain that was paused. The DSP never reports the
     * end of a track without data.
     */
    pthread_mutex_lock(&out->lock);
    bool has_data = out->compr && out->has_data;
    pthread_mutex_unlock(&out->lock);
    if (!has_data)
        return true;

    if (partial) {
        ret = compress_next_track(out->compr);
        if (!ret)
            ret = compress_partial_drain(out->compr);
        if (ret)
            ALOGW("partial drain: %s", compress_get_error(out->compr));
    }

    pthread_mutex_lock(&out->lock);
    bool aborted = out->aborted;
    pthread_mutex_unlock(&out->lock);
    if (aborted)
        return false;

    if (ret) {
        partial = false;
        if (compress_drain(out->compr))
            ALOGW("drain: %s", compress_get_error(out->compr));
    }

    pthread_mutex_lock(&out->lock);
    if (!out->aborted) {
        unsigned int rate;

        /* What follows is another track, whose position starts at zero */
        if (!partial)
            out->drained = true;
        else if (get_kernel_frames(out, &out->track_start, &rate))
            out->track_start = 0;
        if (partial)
            out->track_end = now_ns() + DRAIN_EARLY_NS;
        out->has_data = false;
        out->send_gapless = true;
    }
    pthread_mutex_unlock(&out->lock);
    return true;
}

static void *callback_thread(void *context)
{
    struct offload_stream *out = context;

    setpriority(PRIO_PROCESS, 0, ANDROID_PRIORITY_AUDIO);
    prctl(PR_SET_NAME, (unsigned long)"offload_cb", 0, 0, 0);

    pthread_mutex_lock(&out->lock);
    for (;;) {
        stream_callback_event_t event;
        stream_callback_t callback;
        enum offload_cmd cmd;
        void *cookie;
        bool notify;

        while (out->cmd == CMD_NONE)
            pthread_cond_wait(&out->cond, &out->lock);

        cmd = out->cmd;
        if (cmd == CMD_EXIT)
            break;
        out->cmd = CMD_NONE;
        /* Space only matters to a stream that is still open */
        if (!out->compr && cmd == CMD_WAIT_FOR_SPACE)
            continue;
        out->aborted = false;
        out->busy = true;
        pthread_mutex_unlock(&out->lock);

        if (cmd == CMD_ERROR) {
            event = STREAM_CBK_EVENT_ERROR;
            notify = true;
        } else if (cmd == CMD_WAIT_FOR_SPACE) {
            notify = wait_for_space(out, &event);
        } else {
            notify = drain(out, cmd == CMD_PARTIAL_DRAIN, &event);
        }

        pthread_mutex_lock(&out->lock);
        notify = notify && !out->aborted;
        callback = out->callback;
        cookie = out->callback_cookie;
        out->busy = false;
        pthread_cond_broadcast(&out->cond);
        if (notify && callback) {
            /* One-way call into the framework, which may call us back */
            pthread_mutex_unlock(&out->lock);
            callback(event, NULL, cookie);
            pthread_mutex_lock(&out->lock);
        }
    }
    pthread_mutex_unlock(&out->lock);
    return NULL;
}

/* ---------------------------------------------------------------------- */
/* audio_stream */

static uint32_t offload_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct offload_stream *)stream)->sample_rate;
}

static int offload_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return -ENOSYS;
}

static size_t offload_get_buffer_size(const struct audio_stream *stream)
{
    return FRAGMENT_SIZE;
}

static audio_channel_mask_t offload_get_channels(const struct audio_stream *stream)
{
    return ((const struct offload_stream *)stream)->channel_mask;
}

static audio_format_t offload_get_format(const struct audio_stream *stream)
{
    return ((const struct offload_stream *)stream)->format;
}

static int offload_set_format(struct audio_stream *stream, audio_format_t format)
{
    return -ENOSYS;
}

static int offload_standby(struct audio_stream *stream)
{
    struct offload_stream *out = (struct offload_stream *)stream;

    pthread_mutex_lock(&out->lock);
    close_compress(out);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int offload_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int offload_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct offload_stream *out = (struct offload_stream *)stream;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    int value;

    if (!parms)
        return -ENOMEM;

    /* The kernel moves a running stream, so there is no need to stop it */
    if (str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_ROUTING, &value) >= 0 &&
        value != AUDIO_DEVICE_NONE)
        out->route(out->route_cookie, (audio_devices_t)value);

    pthread_mutex_lock(&out->lock);
    if (str_parms_get_int(parms, AUDIO_OFFLOAD_CODEC_DELAY_SAMPLES, &value) >= 0 && value >= 0)
        out->gapless.encoder_delay = value;
    if (str_parms_get_int(parms, AUDIO_OFFLOAD_CODEC_PADDING_SAMPLES, &value) >= 0 && value >= 0)
        out->gapless.encoder_padding = value;
    pthread_mutex_unlock(&out->lock);

    str_parms_destroy(parms);
    return 0;
}

static char *offload_get_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static int offload_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

/* ---------------------------------------------------------------------- */
/* audio_stream_out */

static uint32_t offload_get_latency(const struct audio_stream_out *stream)
{
    return LATENCY_MS;
}

static int offload_set_volume(struct audio_stream_out *stream, float left, float right)
{
    struct offload_stream *out = (struct offload_stream *)stream;
    int max = mixer_ctl_get_range_max(out->volume_ctl);
    long volume[2] = { left * max + 0.5f, right * max + 0.5f };

    if (left < 0 || left > 1 || right < 0 || right > 1)
        return -EINVAL;
    if (audio_channel_count_from_out_mask(out->channel_mask) == 1)
        volume[1] = volume[0];
    return mixer_ctl_set_array(out->volume_ctl, volume, 2) ? -EIO : 0;
}

static ssize_t offload_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
    struct offload_stream *out = (struct offload_stream *)stream;
    ssize_t ret;
    size_t skip = 0;

    pthread_mutex_lock(&out->lock);
    if (out->drained)
        close_compress(out);
    if (!out->compr) {
        ret = open_compress(out, buffer, bytes, &skip);
        if (ret)
            goto error;
    }

    out->track_end = 0;
    if (out->send_gapless) {
        if (compress_set_gapless_metadata(out->compr, &out->gapless))
            ALOGW("gapless metadata: %s", compress_get_error(out->compr));
        out->send_gapless = false;
    }

    ret = compress_write(out->compr, (const uint8_t *)buffer + skip, bytes - skip);
    if (ret < 0) {
        ALOGE("write: %s", compress_get_error(out->compr));
        goto error;
    }

    if (ret > 0)
        out->has_data = true;

    if (out->state == STATE_IDLE && ret > 0) {
        if (compress_start(out->compr)) {
            ALOGE("start: %s", compress_get_error(out->compr));
            ret = -EIO;
            goto error;
        }
        out->state = STATE_PLAYING;
    }

    ret += skip;
    if (out->callback && (size_t)ret < bytes)
        queue_cmd(out, CMD_WAIT_FOR_SPACE);
    pthread_mutex_unlock(&out->lock);
    return ret;

error:
    /* AudioFlinger then invalidates the track and the player decodes on the CPU */
    close_compress(out);
    queue_cmd(out, CMD_ERROR);
    pthread_mutex_unlock(&out->lock);
    return ret;
}

static int offload_get_render_position(const struct audio_stream_out *stream, uint32_t *dsp_frames)
{
    struct offload_stream *out = (struct offload_stream *)stream;
    uint64_t frames = 0;

    pthread_mutex_lock(&out->lock);
    get_position(out, &frames);
    pthread_mutex_unlock(&out->lock);
    *dsp_frames = (uint32_t)frames;
    return 0;
}

static int offload_get_presentation_position(const struct audio_stream_out *stream,
                                             uint64_t *frames, struct timespec *timestamp)
{
    struct offload_stream *out = (struct offload_stream *)stream;
    int ret;

    pthread_mutex_lock(&out->lock);
    ret = get_position(out, frames);
    clock_gettime(CLOCK_MONOTONIC, timestamp);
    pthread_mutex_unlock(&out->lock);
    return ret;
}

static int offload_get_next_write_timestamp(const struct audio_stream_out *stream,
                                            int64_t *timestamp)
{
    return -ENOSYS;
}

static int offload_set_callback(struct audio_stream_out *stream, stream_callback_t callback,
                                void *cookie)
{
    struct offload_stream *out = (struct offload_stream *)stream;

    pthread_mutex_lock(&out->lock);
    out->callback = callback;
    out->callback_cookie = cookie;
    if (out->compr)
        compress_nonblock(out->compr, callback != NULL);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int offload_pause(struct audio_stream_out *stream)
{
    struct offload_stream *out = (struct offload_stream *)stream;
    int ret = -ENODATA;

    pthread_mutex_lock(&out->lock);
    if (out->compr && out->state == STATE_PLAYING && !out->drained) {
        ret = compress_pause(out->compr) ? -EIO : 0;
        if (ret)
            ALOGE("pause: %s", compress_get_error(out->compr));
        else
            out->state = STATE_PAUSED;
    }
    pthread_mutex_unlock(&out->lock);
    return ret;
}

static int offload_resume(struct audio_stream_out *stream)
{
    struct offload_stream *out = (struct offload_stream *)stream;
    int ret = -ENODATA;

    pthread_mutex_lock(&out->lock);
    if (out->compr && out->state == STATE_PAUSED) {
        ret = compress_resume(out->compr) ? -EIO : 0;
        if (ret)
            ALOGE("resume: %s", compress_get_error(out->compr));
        else
            out->state = STATE_PLAYING;
    } else if (out->compr && out->state == STATE_IDLE) {
        ret = 0; /* flushed in the meantime, the next write starts it */
    }
    pthread_mutex_unlock(&out->lock);
    return ret;
}

static int offload_drain(struct audio_stream_out *stream, audio_drain_type_t type)
{
    struct offload_stream *out = (struct offload_stream *)stream;

    pthread_mutex_lock(&out->lock);
    queue_cmd(out, type == AUDIO_DRAIN_EARLY_NOTIFY ? CMD_PARTIAL_DRAIN : CMD_DRAIN);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int offload_flush(struct audio_stream_out *stream)
{
    struct offload_stream *out = (struct offload_stream *)stream;

    pthread_mutex_lock(&out->lock);
    stop_compress(out);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

/* ---------------------------------------------------------------------- */

bool offload_is_stream(const struct audio_stream_out *stream)
{
    return stream->write == offload_write;
}

int offload_open_stream(int card, struct mixer *mixer, const struct audio_config *config,
                        offload_route_t route, void *cookie,
                        struct audio_stream_out **stream_out)
{
    struct offload_stream *out = calloc(1, sizeof(*out));
    int ret;

    if (!out)
        return -ENOMEM;

    out->volume_ctl = mixer_get_ctl_by_name(mixer, VOLUME_CTL);
    if (!out->volume_ctl) {
        ALOGE("no %s control, the kernel has no compressed playback", VOLUME_CTL);
        free(out);
        return -ENODEV;
    }

    out->stream.common.get_sample_rate = offload_get_sample_rate;
    out->stream.common.set_sample_rate = offload_set_sample_rate;
    out->stream.common.get_buffer_size = offload_get_buffer_size;
    out->stream.common.get_channels = offload_get_channels;
    out->stream.common.get_format = offload_get_format;
    out->stream.common.set_format = offload_set_format;
    out->stream.common.standby = offload_standby;
    out->stream.common.dump = offload_dump;
    out->stream.common.set_parameters = offload_set_parameters;
    out->stream.common.get_parameters = offload_get_parameters;
    out->stream.common.add_audio_effect = offload_audio_effect;
    out->stream.common.remove_audio_effect = offload_audio_effect;
    out->stream.get_latency = offload_get_latency;
    out->stream.set_volume = offload_set_volume;
    out->stream.write = offload_write;
    out->stream.get_render_position = offload_get_render_position;
    out->stream.get_next_write_timestamp = offload_get_next_write_timestamp;
    out->stream.set_callback = offload_set_callback;
    out->stream.pause = offload_pause;
    out->stream.resume = offload_resume;
    out->stream.drain = offload_drain;
    out->stream.flush = offload_flush;
    out->stream.get_presentation_position = offload_get_presentation_position;

    out->card = card;
    out->route = route;
    out->route_cookie = cookie;
    out->format = config->format;
    out->sample_rate = config->sample_rate;
    out->channel_mask = config->channel_mask;
    out->bit_rate = config->offload_info.bit_rate;
    out->bit_width = config->offload_info.bit_width ? config->offload_info.bit_width : 16;

    pthread_mutex_init(&out->lock, NULL);
    pthread_cond_init(&out->cond, NULL);
    ret = pthread_create(&out->thread, NULL, callback_thread, out);
    if (ret) {
        pthread_cond_destroy(&out->cond);
        pthread_mutex_destroy(&out->lock);
        free(out);
        return -ret;
    }

    *stream_out = &out->stream;
    return 0;
}

void offload_close_stream(struct audio_stream_out *stream)
{
    struct offload_stream *out = (struct offload_stream *)stream;

    pthread_mutex_lock(&out->lock);
    close_compress(out);
    queue_cmd(out, CMD_EXIT);
    pthread_mutex_unlock(&out->lock);
    pthread_join(out->thread, NULL);
    pthread_cond_destroy(&out->cond);
    pthread_mutex_destroy(&out->lock);
    free(out);
}

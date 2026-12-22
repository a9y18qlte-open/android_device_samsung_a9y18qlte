/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "sound_trigger_dbmdx"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <hardware/hardware.h>
#include <hardware/sound_trigger.h>
#include <log/log.h>
#include <tinyalsa/asoundlib.h>

struct q_offload_info {
    uint16_t version;
    uint16_t size;
    uint32_t sample_rate;
    audio_channel_mask_t channel_mask;
    audio_format_t format;
    audio_stream_type_t stream_type;
    uint32_t bit_rate;
    int64_t duration_us;
    bool has_video;
    bool is_streaming;
    uint32_t bit_width;
    uint32_t offload_buffer_size;
    audio_usage_t usage;
};

struct q_audio_config {
    uint32_t sample_rate;
    audio_channel_mask_t channel_mask;
    audio_format_t format;
    struct q_offload_info offload_info;
    uint32_t frame_count;
};

struct q_recognition_event {
    int status;
    sound_trigger_sound_model_type_t type;
    sound_model_handle_t model;
    bool capture_available;
    int capture_session;
    int capture_delay_ms;
    int capture_preamble_ms;
    bool trigger_in_data;
    struct q_audio_config audio_config;
    uint32_t data_size;
    uint32_t data_offset;
};

struct q_phrase_event {
    struct q_recognition_event common;
    unsigned int num_phrases;
    struct sound_trigger_phrase_recognition_extra phrase_extras[SOUND_TRIGGER_MAX_PHRASES];
};

#define SLOTS 16

#define STOCK_HAL "/vendor/lib/hw/sound_trigger.primary.dbmdx.so"
#define AUDIO_HAL "/vendor/lib/hw/audio.primary.sdm660-a9y18qlte.so"

enum {
    AUDIO_EVENT_STOP_LAB = 4,
    AUDIO_EVENT_READ_SAMPLES = 7,
};

enum {
    ST_EVENT_SESSION_REGISTER = 0,
    ST_EVENT_SESSION_DEREGISTER = 1,
};

struct session_info {
    void *p_ses;
    int capture_handle;
    struct pcm *pcm;
    struct pcm_config config;
};

struct session_event {
    struct session_info st_ses;
    bool st_ec_ref_enabled;
};

struct read_request {
    void *ses_info;
    void *buf;
    size_t num_bytes;
};

struct audio_event_info;

static struct slot {
    sound_model_handle_t handle;
    recognition_callback_t callback;
    void *cookie;
    int capture_handle;
    bool capture_requested;
    bool registered;
} slots[SLOTS];

static struct {
    int (*start_recognition)(const struct sound_trigger_hw_device *, sound_model_handle_t,
                             const struct sound_trigger_recognition_config *,
                             recognition_callback_t, void *);
    int (*stop_recognition)(const struct sound_trigger_hw_device *, sound_model_handle_t);
    int (*unload_sound_model)(const struct sound_trigger_hw_device *, sound_model_handle_t);
    int (*open_for_streaming)(void);
    int (*read_samples)(int, void *, size_t);
    int (*close_for_streaming)(int);
} stock;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int stream;

static void notify_audio_hal(int event, struct slot *slot)
{
    static void (*call_back)(int, struct session_event *);
    struct session_event info = {
        .st_ses = {
            .p_ses = slot,
            .capture_handle = slot->capture_handle,
            .config = {
                .channels = 1,
                .rate = 16000,
                .period_size = 320,
                .period_count = 4,
                .format = PCM_FORMAT_S16_LE,
            },
        },
    };

    if (!call_back) {
        void *lib = dlopen(AUDIO_HAL, RTLD_NOW | RTLD_NOLOAD);
        if (lib)
            call_back = dlsym(lib, "audio_hw_call_back");
    }
    if (call_back)
        call_back(event, &info);
    else
        ALOGE("audio HAL callback not found");
}

static void close_capture_locked(void)
{
    if (stream > 0) {
        stock.close_for_streaming(stream);
        stream = 0;
    }
}

static int read_capture_locked(char *buf, size_t bytes)
{
    if (!stock.read_samples)
        return -ENODEV;
    if (stream <= 0)
        stream = stock.open_for_streaming();
    if (stream <= 0)
        return -EIO;

    while (bytes) {
        int ret = stock.read_samples(stream, buf, bytes);
        if (ret <= 0)
            return -EIO;
        buf += ret;
        bytes -= ret;
    }
    return 0;
}

static void end_session(sound_model_handle_t handle)
{
    struct slot *slot = &slots[(unsigned int)handle % SLOTS];

    pthread_mutex_lock(&lock);
    close_capture_locked();
    pthread_mutex_unlock(&lock);
    if (slot->registered) {
        notify_audio_hal(ST_EVENT_SESSION_DEREGISTER, slot);
        slot->registered = false;
    }
}

__attribute__((visibility("default")))
int sound_trigger_hw_call_back(int event, struct audio_event_info *info)
{
    int ret = 0;

    pthread_mutex_lock(&lock);
    if (event == AUDIO_EVENT_READ_SAMPLES) {
        const struct read_request *request = (const void *)info;

        ret = read_capture_locked(request->buf, request->num_bytes);
    } else if (event == AUDIO_EVENT_STOP_LAB) {
        close_capture_locked();
    }
    pthread_mutex_unlock(&lock);
    return ret;
}

static void convert_common(struct sound_trigger_recognition_event *out,
                           const struct q_recognition_event *in)
{
    out->status = in->status;
    out->type = in->type;
    out->model = in->model;
    out->capture_available = in->capture_available;
    out->capture_session = in->capture_session;
    out->capture_delay_ms = in->capture_delay_ms;
    out->capture_preamble_ms = in->capture_preamble_ms;
    out->trigger_in_data = in->trigger_in_data;
    out->audio_config.sample_rate = in->audio_config.sample_rate;
    out->audio_config.channel_mask = in->audio_config.channel_mask;
    out->audio_config.format = in->audio_config.format;
    out->audio_config.frame_count = in->audio_config.frame_count;
    out->data_size = in->data_size;
}

static void forward_event(struct sound_trigger_recognition_event *raw, void *cookie)
{
    const struct q_recognition_event *in = (const struct q_recognition_event *)raw;
    struct slot *slot = cookie;
    bool phrase = in->type == SOUND_MODEL_TYPE_KEYPHRASE;
    size_t head = phrase ? sizeof(struct sound_trigger_phrase_recognition_event)
                         : sizeof(struct sound_trigger_generic_recognition_event);
    char *buf = calloc(1, head + in->data_size);

    if (!buf)
        return;

    struct sound_trigger_recognition_event *out = (void *)buf;
    convert_common(out, in);
    out->data_offset = head;
    if (in->data_size)
        memcpy(buf + head, (const char *)in + in->data_offset, in->data_size);

    if (phrase) {
        const struct q_phrase_event *pin = (const void *)in;
        struct sound_trigger_phrase_recognition_event *pout = (void *)buf;
        pout->num_phrases = pin->num_phrases;
        memcpy(pout->phrase_extras, pin->phrase_extras, sizeof(pout->phrase_extras));
    }

    if (slot->capture_requested && out->capture_available && !slot->registered) {
        notify_audio_hal(ST_EVENT_SESSION_REGISTER, slot);
        slot->registered = true;
    }

    slot->callback(out, slot->cookie);
    free(buf);
}

static int dbmdx_start(const struct sound_trigger_hw_device *dev, sound_model_handle_t handle,
                       const struct sound_trigger_recognition_config *config,
                       recognition_callback_t callback, void *cookie)
{
    struct slot *slot = &slots[(unsigned int)handle % SLOTS];

    end_session(handle);
    slot->handle = handle;
    slot->callback = callback;
    slot->cookie = cookie;
    slot->capture_handle = config->capture_handle;
    slot->capture_requested = config->capture_requested;
    return stock.start_recognition(dev, handle, config, forward_event, slot);
}

static int dbmdx_stop(const struct sound_trigger_hw_device *dev, sound_model_handle_t handle)
{
    end_session(handle);
    return stock.stop_recognition(dev, handle);
}

static int dbmdx_unload(const struct sound_trigger_hw_device *dev, sound_model_handle_t handle)
{
    end_session(handle);
    return stock.unload_sound_model(dev, handle);
}

static int dbmdx_open(const hw_module_t *module __unused, const char *name, hw_device_t **device)
{
    void *lib = dlopen(STOCK_HAL, RTLD_NOW);
    if (!lib) {
        ALOGE("cannot load stock HAL: %s", dlerror());
        return -ENODEV;
    }

    struct sound_trigger_module *hmi = dlsym(lib, HAL_MODULE_INFO_SYM_AS_STR);
    stock.open_for_streaming = dlsym(lib, "sound_trigger_open_for_streaming");
    stock.read_samples = dlsym(lib, "sound_trigger_read_samples");
    stock.close_for_streaming = dlsym(lib, "sound_trigger_close_for_streaming");
    if (!hmi || !stock.open_for_streaming || !stock.read_samples || !stock.close_for_streaming)
        return -ENODEV;

    int ret = hmi->common.methods->open(&hmi->common, name, device);
    if (ret)
        return ret;

    struct sound_trigger_hw_device *st = (struct sound_trigger_hw_device *)*device;
    if (st->start_recognition != dbmdx_start) {
        stock.start_recognition = st->start_recognition;
        stock.stop_recognition = st->stop_recognition;
        stock.unload_sound_model = st->unload_sound_model;
        st->start_recognition = dbmdx_start;
        st->stop_recognition = dbmdx_stop;
        st->unload_sound_model = dbmdx_unload;
    }
    return 0;
}

static struct hw_module_methods_t dbmdx_methods = {
    .open = dbmdx_open,
};

struct sound_trigger_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = SOUND_TRIGGER_MODULE_API_VERSION_1_0,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = SOUND_TRIGGER_HARDWARE_MODULE_ID,
        .name = "DBMDX sound trigger wrapper",
        .author = "a9y18qlte",
        .methods = &dbmdx_methods,
    },
};

#include "audio_diagnostics.h"
#ifdef __linux__
#include <dlfcn.h>
#include <time.h>
static void audio_diag_pulse_init(void* device);
static void audio_timing_begin(void* device, unsigned int frames, int capture);
static void audio_timing_end(void);
static void audio_capture_hole(uint64_t offset);
static _Thread_local uint64_t audio_alsa_capture_head;
#define MA_AUDIO_TIMING_BEGIN(device, frames, capture) audio_timing_begin(device, frames, capture)
#define MA_AUDIO_TIMING_END() audio_timing_end()
#define MA_AUDIO_CAPTURE_HOLE(offset) audio_capture_hole(offset)
#define MA_AUDIO_TIMING_CAPTURE_HEAD(us) (audio_alsa_capture_head = (us))
#define MA_DIAGNOSTIC_DEVICE_INIT(device) audio_diag_pulse_init(device)
#elif defined(_WIN32)
static void audio_timing_begin(void* device, unsigned int frames, int capture);
static void audio_timing_end(void);
static _Thread_local uint64_t audio_wasapi_capture_head;
#define MA_AUDIO_TIMING_WASAPI_CAPTURE_HEAD(qpc, offset, rate) \
    (audio_wasapi_capture_head = (qpc) && (rate) ? (qpc) + (uint64_t)(offset) * 10000000 / (rate) : 0)
#define MA_AUDIO_TIMING_BEGIN(device, frames, capture) audio_timing_begin(device, frames, capture)
#define MA_AUDIO_TIMING_END() audio_timing_end()
#endif
#if defined(__linux__) || defined(_WIN32)
#define MA_DIAGNOSTIC_EVENT(device, kind, stage, value, detail) audio_diag_event(device, kind, stage, value, detail)
#define MA_DIAGNOSTIC_LOG(log, level, message) audio_diag_log(log, level, message)
#endif
#define MINIAUDIO_IMPLEMENTATION
#include "../../../lib/miniaudio.h"
#include "mp3_seek_index.inc"

#if defined(MA_HAS_PULSEAUDIO)
static void audio_pulse_monitor_source(ma_pa_context* context, const ma_pa_sink_info* sink, int end, void* user) {
    (void)context;
    if (end || !sink || !sink->monitor_source_name) return;
    ma_device_id* out = user;
    const size_t size = strlen(sink->monitor_source_name);
    if (size && size < sizeof(out->pulse)) memcpy(out->pulse, sink->monitor_source_name, size + 1);
}
#endif

/* Тот же ключ физического маршрута для GUI и data callback. */
uint64_t audio_route_key(const char* name) {
    if (!name || !*name) return 0;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (; *name; ++name) { hash ^= (unsigned char)*name; hash *= UINT64_C(1099511628211); }
    return hash;
}

/* Заполняет ID monitor source для явно выбранного sink; без PulseAudio возвращает MA_NO_BACKEND. */
ma_result audio_pulse_monitor_id(ma_context* context, const ma_device_id* selected, ma_device_id* out) {
#if defined(MA_HAS_PULSEAUDIO)
    if (!context || context->backend != ma_backend_pulseaudio || !selected || !selected->pulse[0] || !out) return MA_INVALID_ARGS;
    memset(out, 0, sizeof(*out));
    ma_pa_operation* op = ((ma_pa_context_get_sink_info_by_name_proc)context->pulse.pa_context_get_sink_info_by_name)(
        (ma_pa_context*)context->pulse.pPulseContext, selected->pulse, audio_pulse_monitor_source, out);
    if (!op) return MA_ERROR;
    const ma_result rc = ma_wait_for_operation_and_unref__pulse(context, context->pulse.pMainLoop, op);
    return rc == MA_SUCCESS && !out->pulse[0] ? MA_NO_DEVICE : rc;
#else
    (void)context; (void)selected; (void)out;
    return MA_NO_BACKEND;
#endif
}

#ifdef __linux__
int audio_linux_system_capture_available(const ma_context* context) {
    return context && context->backend == ma_backend_pulseaudio;
}

#if defined(MA_HAS_PULSEAUDIO)
struct pa_proplist;
typedef const char* (*audio_pa_proplist_gets)(const struct pa_proplist*, const char*);
struct audio_pulse_route {
    audio_pa_proplist_gets gets;
    ma_device_id* id; // Для ALSA — hw PCM, для общего входа — имя узла PipeWire.
    unsigned* channels; // Только при поиске источника PipeWire.
};

static int audio_alsa_number(const char* value) {
    return value && *value && value[strspn(value, "0123456789")] == '\0';
}

static void audio_pulse_alsa_hardware(struct audio_pulse_route* route, const void* proplist) {
    if (!proplist) return;
    const char* card = route->gets(proplist, "alsa.card");
    const char* device = route->gets(proplist, "alsa.device");
    const char* sub = route->gets(proplist, "alsa.subdevice");
    if (!audio_alsa_number(card) || !audio_alsa_number(device)) return;
    int size = audio_alsa_number(sub) ? snprintf(route->id->alsa, sizeof(route->id->alsa), "hw:%s,%s,%s", card, device, sub)
                                     : snprintf(route->id->alsa, sizeof(route->id->alsa), "hw:%s,%s", card, device);
    if (size < 0 || (size_t)size >= sizeof(route->id->alsa)) route->id->alsa[0] = '\0';
}

static void audio_pulse_capture_hardware(ma_pa_context* context, const ma_pa_source_info* info, int end, void* user) {
    (void)context;
    if (end || !info || info->monitor_of_sink != (ma_uint32)-1) return;
    struct audio_pulse_route* route = user;
    if (route->channels) {
        // Только точное соответствие локального источника. Monitor, alias и обычный PA оставляем на прежнем пути.
        const char* node = info->proplist ? route->gets(info->proplist, "node.name") : NULL;
        if (!node || !*node || !info->name || strcmp(node, info->name) || strlen(node) >= sizeof(route->id->pulse)) return;
        if (!route->gets(info->proplist, "object.serial") || !info->sample_spec.channels) return;
        memcpy(route->id->pulse, node, strlen(node) + 1);
        *route->channels = info->sample_spec.channels;
    } else if (info->flags & MA_PA_SOURCE_HARDWARE) audio_pulse_alsa_hardware(user, info->proplist);
}

static void audio_pulse_playback_hardware(ma_pa_context* context, const ma_pa_sink_info* info, int end, void* user) {
    (void)context;
    if (end || !info || !(info->flags & MA_PA_SINK_HARDWARE)) return;
    audio_pulse_alsa_hardware(user, info->proplist);
}

static ma_result audio_pulse_device_id(ma_context* context, ma_device_type type, const ma_device_id* selected,
                                       ma_device_id* id, unsigned* pipewireChannels) {
    typedef int (*is_local_proc)(const ma_pa_context*);
#ifndef MA_NO_RUNTIME_LINKING
    is_local_proc is_local = (is_local_proc)dlsym(context->pulse.pulseSO, "pa_context_is_local");
    audio_pa_proplist_gets gets = (audio_pa_proplist_gets)dlsym(context->pulse.pulseSO, "pa_proplist_gets");
#else
    is_local_proc is_local = pa_context_is_local;
    audio_pa_proplist_gets gets = pa_proplist_gets;
#endif
    if (!is_local || !gets) return MA_NOT_IMPLEMENTED;
    ma_pa_context* pulse = (ma_pa_context*)context->pulse.pPulseContext;
    int local = is_local(pulse);
    if (local != 1) return local < 0 ? MA_ERROR : MA_NO_DEVICE;
    struct audio_pulse_route route = { gets, id, pipewireChannels };
    const char* name = selected ? selected->pulse : NULL;
    ma_pa_operation* op = type == ma_device_type_capture
        ? ((ma_pa_context_get_source_info_by_name_proc)context->pulse.pa_context_get_source_info_by_name)(
            pulse, name, audio_pulse_capture_hardware, &route)
        : ((ma_pa_context_get_sink_info_by_name_proc)context->pulse.pa_context_get_sink_info_by_name)(
            pulse, name, audio_pulse_playback_hardware, &route);
    if (!op) return MA_ERROR;
    ma_result result = ma_wait_for_operation_and_unref__pulse(context, context->pulse.pMainLoop, op);
    if (result != MA_SUCCESS) return result;
    return (pipewireChannels ? id->pulse[0] : id->alsa[0]) ? MA_SUCCESS : MA_NO_DEVICE;
}

/* Выбранный вход системного контекста и его канальность до преобразования PipeWire. */
ma_result audio_pipewire_capture_id(ma_context* context, const ma_device_id* selected, ma_device_id* node, unsigned* channels) {
    MA_ZERO_OBJECT(node);
    *channels = 0;
    if (!selected || !selected->pulse[0] || context->backend != ma_backend_pulseaudio) return MA_NO_DEVICE;
    return audio_pulse_device_id(context, ma_device_type_capture, selected, node, channels);
}
#endif

#if defined(MA_HAS_ALSA)
static ma_result audio_alsa_default_device_id(ma_context* context, ma_device_type type, const char* name, ma_device_id* id) {
    typedef int (*card_proc)(const ma_snd_pcm_info_t*);
    typedef unsigned int (*index_proc)(const ma_snd_pcm_info_t*);
#ifndef MA_NO_RUNTIME_LINKING
    card_proc get_card = (card_proc)dlsym(context->alsa.asoundSO, "snd_pcm_info_get_card");
    index_proc get_device = (index_proc)dlsym(context->alsa.asoundSO, "snd_pcm_info_get_device");
    index_proc get_subdevice = (index_proc)dlsym(context->alsa.asoundSO, "snd_pcm_info_get_subdevice");
#else
    card_proc get_card = snd_pcm_info_get_card;
    index_proc get_device = snd_pcm_info_get_device;
    index_proc get_subdevice = snd_pcm_info_get_subdevice;
#endif
    if (!get_card || !get_device || !get_subdevice) return MA_NOT_IMPLEMENTED;
    ma_snd_pcm_t* pcm;
    ma_snd_pcm_stream_t direction = type == ma_device_type_capture ? MA_SND_PCM_STREAM_CAPTURE : MA_SND_PCM_STREAM_PLAYBACK;
    int result = ((ma_snd_pcm_open_proc)context->alsa.snd_pcm_open)(&pcm, name, direction, MA_SND_PCM_NONBLOCK);
    if (result < 0) return ma_result_from_errno(-result);
    ma_snd_pcm_info_t* info = ma_malloc(((ma_snd_pcm_info_sizeof_proc)context->alsa.snd_pcm_info_sizeof)(), &context->allocationCallbacks);
    ma_result status = MA_OUT_OF_MEMORY;
    if (info) {
        result = ((ma_snd_pcm_info_proc)context->alsa.snd_pcm_info)(pcm, info);
        if (result >= 0 && get_card(info) >= 0)
            snprintf(id->alsa, sizeof(id->alsa), "hw:%d,%u,%u", get_card(info), get_device(info), get_subdevice(info));
        ma_free(info, &context->allocationCallbacks);
        status = result < 0 ? ma_result_from_errno(-result) : id->alsa[0] ? MA_SUCCESS : MA_NO_DEVICE;
    }
    ((ma_snd_pcm_close_proc)context->alsa.snd_pcm_close)(pcm);
    return status;
}
#endif

/* Определяет соответствующий локальный hw PCM, selected=NULL выбирает default контекста. */
static ma_result audio_alsa_device_id(ma_context* context, ma_device_type type, const ma_device_id* selected, ma_device_id* id) {
    MA_ZERO_OBJECT(id);
#if defined(MA_HAS_PULSEAUDIO)
    if (context->backend == ma_backend_pulseaudio) return audio_pulse_device_id(context, type, selected, id, NULL);
#endif
#if defined(MA_HAS_ALSA)
    if (context->backend == ma_backend_alsa) {
        const char* name = selected ? selected->alsa : "default";
        if (strncmp(name, "plughw:", 7) == 0) name += 4;
        if (strncmp(name, "hw:", 3) == 0) {
            memcpy(id->alsa, name, strlen(name) + 1);
            return MA_SUCCESS;
        }
        if (name[0] == ':' && name[1]) {
            int size = snprintf(id->alsa, sizeof(id->alsa), "hw%s", name);
            return size >= 0 && (size_t)size < sizeof(id->alsa) ? MA_SUCCESS : MA_INVALID_ARGS;
        }
        if (!strcmp(name, "default") || !strcmp(name, "sysdefault") || strncmp(name, "sysdefault:", 11) == 0)
            return audio_alsa_default_device_id(context, type, name, id);
        return MA_NO_DEVICE;
    }
#endif
    (void)context; (void)type; (void)selected;
    return MA_NOT_IMPLEMENTED;
}

ma_result audio_alsa_capture_id(ma_context* context, const ma_device_id* input, ma_device_id* id) {
    return audio_alsa_device_id(context, ma_device_type_capture, input, id);
}

/* Только GUI: фиксируем общий порядок PCM лишь для входа и выхода одного локального ALSA PCM. */
uint64_t audio_pulse_shared_capture_route(ma_context* context, const ma_device_id* input, const ma_device_id* output,
                                         const ma_device_id* directInput) {
    ma_device_id capture, render, defaultInput;
    unsigned micCard, micPcm, outCard, outPcm;
    if (!context || context->backend != ma_backend_pulseaudio || !output) return 0;
    if (!input && !directInput) {
        ma_device_info* sources = NULL;
        ma_uint32 count = 0;
        if (ma_context_get_devices(context, NULL, NULL, &sources, &count) != MA_SUCCESS) return 0;
        for (ma_uint32 i = 0; i < count; ++i) if (sources[i].isDefault) { defaultInput = sources[i].id; input = &defaultInput; break; }
    }
    if (directInput) capture = *directInput;
    else if (!input || audio_alsa_device_id(context, ma_device_type_capture, input, &capture) != MA_SUCCESS) return 0;
    if (audio_alsa_device_id(context, ma_device_type_playback, output, &render) != MA_SUCCESS) return 0;
    if (sscanf(capture.alsa, "hw:%u,%u", &micCard, &micPcm) != 2 || sscanf(render.alsa, "hw:%u,%u", &outCard, &outPcm) != 2 ||
        micCard != outCard || micPcm != outPcm) return 0;
    return audio_route_key(directInput ? directInput->alsa : input->pulse);
}

#ifdef MA_SUPPORT_PULSEAUDIO
static void audio_diag_pulse_underflow(ma_pa_stream* stream, void* userdata) {
    (void)stream;
    ma_device__on_notification(ma_device_notification_init(userdata, ma_device_notification_type_playback_underrun));
}
static void audio_diag_pulse_overflow(ma_pa_stream* stream, void* userdata) {
    ma_device* device = userdata;
    if (stream == device->pulse.pStreamCapture)
        ma_device__on_notification(ma_device_notification_init(device, ma_device_notification_type_capture_overrun));
    else audio_diag_event(userdata, AUDIO_DIAG_BACKEND_OVERFLOW, AUDIO_DIAG_WRITE, 1, 0);
}
static void audio_diag_pulse_started(ma_pa_stream* stream, void* userdata) {
    (void)stream;
    audio_diag_event(userdata, AUDIO_DIAG_BACKEND_STARTED, AUDIO_DIAG_WRITE, 1, 0);
}

static double audio_buffer_ms(ma_uint32 bytes, ma_uint32 bytes_per_second) {
    return bytes == (ma_uint32)-1 ? -1.0 : (double)bytes * 1000 / bytes_per_second;
}

/* После init, до запуска worker: размеры PA относятся к внутреннему PCM, не к client PCM. */
static void audio_diag_pulse_buffer(ma_device* device, int capture) {
    ma_pa_stream* stream = capture ? device->pulse.pStreamCapture : device->pulse.pStreamPlayback;
    if (!stream) return;
    const ma_pa_buffer_attr* attr = ((ma_pa_stream_get_buffer_attr_proc)device->pContext->pulse.pa_stream_get_buffer_attr)(stream);
    ma_format format = capture ? device->capture.internalFormat : device->playback.internalFormat;
    ma_uint32 channels = capture ? device->capture.internalChannels : device->playback.internalChannels;
    ma_uint32 rate = capture ? device->capture.internalSampleRate : device->playback.internalSampleRate;
    ma_uint32 bpf = ma_get_bytes_per_frame(format, channels);
    if (!attr || !rate || !bpf) {
        audio_diag_log(ma_device_get_log(device), MA_LOG_LEVEL_WARNING, "PulseAudio buffer snapshot unavailable");
        return;
    }
    ma_log_postf(ma_device_get_log(device), MA_LOG_LEVEL_INFO,
                 "[PulseAudio] dev=%p %s PCM format=%s channels=%u rate=%u bpf=%u\n",
                 (void*)device, capture ? "capture" : "playback", ma_get_format_name(format), channels, rate, bpf);
    ma_log_postf(ma_device_get_log(device), MA_LOG_LEVEL_INFO,
                 "[PulseAudio] dev=%p %s buffer_ms tlength=%.3f fragsize=%.3f minreq=%.3f maxlength=%.3f prebuf=%.3f (-1=default)\n",
                 (void*)device, capture ? "capture" : "playback", audio_buffer_ms(attr->tlength, rate * bpf),
                 audio_buffer_ms(attr->fragsize, rate * bpf), audio_buffer_ms(attr->minreq, rate * bpf),
                 audio_buffer_ms(attr->maxlength, rate * bpf), audio_buffer_ms(attr->prebuf, rate * bpf));
}
#endif

/* Только init-поток: backend-callbacks остаются короткими наблюдателями. */
static void audio_diag_pulse_init(void* device) {
#ifdef MA_SUPPORT_PULSEAUDIO
    ma_device* dev = (ma_device*)device;
    ma_pa_stream_set_suspended_callback_proc underflow, overflow, started;
    if (dev->pContext->backend != ma_backend_pulseaudio) return;
    audio_diag_pulse_buffer(dev, 1);
    audio_diag_pulse_buffer(dev, 0);
#ifndef MA_NO_RUNTIME_LINKING
    underflow = (ma_pa_stream_set_suspended_callback_proc)dlsym(dev->pContext->pulse.pulseSO, "pa_stream_set_underflow_callback");
    overflow = (ma_pa_stream_set_suspended_callback_proc)dlsym(dev->pContext->pulse.pulseSO, "pa_stream_set_overflow_callback");
    started = (ma_pa_stream_set_suspended_callback_proc)dlsym(dev->pContext->pulse.pulseSO, "pa_stream_set_started_callback");
#else
    underflow = pa_stream_set_underflow_callback;
    overflow = pa_stream_set_overflow_callback;
    started = pa_stream_set_started_callback;
#endif
    if (!underflow || !overflow || !started) {
        audio_diag_log(ma_device_get_log(dev), MA_LOG_LEVEL_WARNING, "PulseAudio xrun/started callbacks unavailable");
        return;
    }
    if (dev->pulse.pStreamCapture) overflow((ma_pa_stream*)dev->pulse.pStreamCapture, audio_diag_pulse_overflow, dev);
    if (dev->pulse.pStreamPlayback) {
        underflow((ma_pa_stream*)dev->pulse.pStreamPlayback, audio_diag_pulse_underflow, dev);
        overflow((ma_pa_stream*)dev->pulse.pStreamPlayback, audio_diag_pulse_overflow, dev);
        started((ma_pa_stream*)dev->pulse.pStreamPlayback, audio_diag_pulse_started, dev);
    }
    audio_diag_log(ma_device_get_log(dev), MA_LOG_LEVEL_INFO, "PulseAudio xrun/started observers registered");
#else
    (void)device;
#endif
}
#endif

/* Вызывается только владельцем общего контекста (GUI), вне device callbacks. */
int audio_context_failed(ma_context* context) {
#ifdef MA_SUPPORT_PULSEAUDIO
    if (context && context->backend == ma_backend_pulseaudio) {
        int result = ((ma_pa_mainloop_iterate_proc)context->pulse.pa_mainloop_iterate)((ma_pa_mainloop*)context->pulse.pMainLoop, 0, NULL);
        ma_pa_context_state_t state = ((ma_pa_context_get_state_proc)context->pulse.pa_context_get_state)((ma_pa_context*)context->pulse.pPulseContext);
        if (result < 0 || state == MA_PA_CONTEXT_FAILED || state == MA_PA_CONTEXT_TERMINATED) {
            ma_log_postf(ma_context_get_log(context), MA_LOG_LEVEL_ERROR, "[PulseAudio] Shared context failed iterate=%d state=%d errno=%d.\n",
                         result, state, ((ma_pa_context_errno_proc)context->pulse.pa_context_errno)((ma_pa_context*)context->pulse.pPulseContext));
            return 1;
        }
    }
#endif
    return 0;
}

/* Только device callback того же PA mainloop: запрос использует готовый timing snapshot без roundtrip. */
int64_t audio_stream_latency_us(ma_device* device, int capture, int* valid) {
    *valid = 0;
#ifdef MA_SUPPORT_PULSEAUDIO
    if (device && device->pContext->backend == ma_backend_pulseaudio && device->pContext->pulse.pa_stream_get_latency) {
        ma_pa_stream* stream = capture ? device->pulse.pStreamCapture : device->pulse.pStreamPlayback;
        ma_uint64 latency = 0; int negative = 0;
        if (stream && ((ma_pa_stream_get_latency_proc)device->pContext->pulse.pa_stream_get_latency)(stream, &latency, &negative) == 0) {
            *valid = 1;
            return negative ? -(int64_t)latency : (int64_t)latency;
        }
    }
#endif
    return 0;
}

/* PA device name читается в его mainloop; GUI получает только непрозрачный идентификатор маршрута. */
uint64_t audio_stream_route(ma_device* device, int capture) {
#ifdef MA_SUPPORT_PULSEAUDIO
    if (device && device->pContext->backend == ma_backend_pulseaudio) {
        ma_pa_stream* stream = capture ? device->pulse.pStreamCapture : device->pulse.pStreamPlayback;
        const char* name = stream ? ((ma_pa_stream_get_device_name_proc)device->pContext->pulse.pa_stream_get_device_name)(stream) : NULL;
        return audio_route_key(name);
    }
#else
    (void)device; (void)capture;
#endif
    return 0;
}

/* Reporter копирует сообщение в bounded очередь; DEBUG/file I/O в аппаратном потоке не выполняются. */
void audio_stream_log_route(ma_device* device, int capture) {
#ifdef MA_SUPPORT_PULSEAUDIO
    if (device && device->pContext->backend == ma_backend_pulseaudio) {
        ma_pa_stream* stream = capture ? device->pulse.pStreamCapture : device->pulse.pStreamPlayback;
        const char* name = stream ? ((ma_pa_stream_get_device_name_proc)device->pContext->pulse.pa_stream_get_device_name)(stream) : NULL;
        if (name) {
            char message[320];
            snprintf(message, sizeof(message), "PulseAudio physical %s route: %.255s", capture ? "capture" : "playback", name);
            audio_diag_log(ma_device_get_log(device), MA_LOG_LEVEL_INFO, message);
        }
    }
#else
    (void)device; (void)capture;
#endif
}

#ifdef __linux__
/* Один backend dispatch может породить несколько client callbacks при конвертации.
 * Начало snapshot фиксируется один раз; offset растёт по фактически выданному client PCM. */
static _Thread_local struct {
    ma_device* device;
    int valid;
    int64_t first_us, capture_estimate_us;
    uint64_t frames;
    uint64_t hole_offset;
    int missing, hole_pending;
} audio_timing;

static void audio_timing_begin(void* opaque, unsigned int frames, int capture) {
    ma_device* device = opaque;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int valid = 0;
    int64_t latency = audio_stream_latency_us(device, capture, &valid);
    ma_uint32 rate = capture ? device->capture.internalSampleRate : device->playback.internalSampleRate;
    ma_uint64 converter_delay = capture ? ma_data_converter_get_output_latency(&device->capture.converter)
                                        : ma_data_converter_get_input_latency(&device->playback.converter);
    audio_timing.device = device;
    audio_timing.missing = audio_timing.hole_pending;
    audio_timing.valid = valid && device->noFixedSizedCallback;
    int64_t time = now.tv_sec * INT64_C(1000000) + now.tv_nsec / 1000;
    if (capture) {
        time -= valid ? latency : (int64_t)frames * 1000000 / rate;
        time -= (int64_t)converter_delay * 1000000 / device->sampleRate;
        if (audio_timing.missing) time += (int64_t)audio_timing.hole_offset * 1000000 / rate;
    } else {
        time += latency + (int64_t)(converter_delay + device->playback.inputCacheRemaining) * 1000000 / device->sampleRate;
    }
    audio_timing.first_us = time; audio_timing.frames = 0;
    audio_timing.capture_estimate_us = 0;
    if (capture && !audio_timing.missing && device->noFixedSizedCallback) {
        if (valid) audio_timing.capture_estimate_us = time;
        if (audio_alsa_capture_head) {
            audio_timing.capture_estimate_us = (int64_t)audio_alsa_capture_head - (int64_t)converter_delay * 1000000 / device->sampleRate;
        }
    }
    audio_alsa_capture_head = 0;
    if (capture) {
        struct audio_capture_timing timing = {time, latency, (int64_t)converter_delay * 1000000 / device->sampleRate,
                                             frames, rate, audio_timing.valid, audio_timing.missing};
        audio_diag_capture_clock(device, &timing);
    } else {
        struct audio_playback_timing timing = {latency,
            (int64_t)(converter_delay + device->playback.inputCacheRemaining) * 1000000 / device->sampleRate,
            frames, rate, audio_timing.valid};
        audio_diag_playback_clock(device, &timing);
    }
    audio_timing.hole_pending = 0;
}
static void audio_timing_end(void) { audio_timing.device = NULL; }
static void audio_capture_hole(uint64_t offset) { audio_timing.hole_pending = 1; audio_timing.hole_offset = offset; }
#endif

#ifdef MA_SUPPORT_WASAPI
static _Thread_local const ma_device* audio_wasapi_estimate_device;
static _Thread_local int64_t audio_wasapi_estimate_us, audio_wasapi_padding_us;

/* Только поток устройства: API-снимок не меняет PTS и не подменяет callback-estimate.
 * WASAPI заполняется после callback; время блокирующего write видно в стадии write. */
static void audio_wasapi_playback_snapshot(ma_device* device, unsigned int frames) {
    audio_wasapi_estimate_device = device;
    audio_wasapi_estimate_us = audio_wasapi_padding_us = -1;
    if (device->pContext->backend != ma_backend_wasapi || device->type != ma_device_type_playback) return;
    ma_IAudioClient* client = (ma_IAudioClient*)device->wasapi.pAudioClientPlayback;
    if (!client) { audio_diag_event(device, AUDIO_DIAG_ERROR, AUDIO_DIAG_WRITE, 1, MA_INVALID_OPERATION); return; }
    struct audio_wasapi_timing timing = {0};
    MA_REFERENCE_TIME latency = 0;
    timing.frames = frames; timing.rate = device->sampleRate; timing.device_rate = device->playback.internalSampleRate;
    timing.buffer_frames = device->wasapi.actualBufferSizeInFramesPlayback;
    timing.period_frames = device->playback.internalPeriodSizeInFrames; timing.periods = device->playback.internalPeriods;
    timing.mapped_frames = device->wasapi.mappedBufferPlaybackLen;
    timing.shared = device->playback.shareMode == ma_share_mode_shared; timing.fixed_callback = !device->noFixedSizedCallback;
    timing.padding_result = ma_IAudioClient_GetCurrentPadding(client, &timing.padding_frames);
    timing.latency_result = ma_IAudioClient_GetStreamLatency(client, &latency);
    if (timing.latency_result >= 0) timing.stream_latency_us = latency / 10;
    if (timing.rate) timing.converter_us = (int64_t)(ma_data_converter_get_input_latency(&device->playback.converter)
        + device->playback.inputCacheRemaining) * 1000000 / timing.rate;
    if (timing.shared && timing.padding_result >= 0 && timing.device_rate && timing.padding_frames <= timing.buffer_frames) {
        audio_wasapi_padding_us = (int64_t)timing.padding_frames * 1000000 / timing.device_rate;
        audio_wasapi_estimate_us = audio_wasapi_padding_us + timing.converter_us;
    }
    audio_diag_wasapi_playback(device, &timing);
}
#endif

#ifdef _WIN32
int64_t audio_stream_wasapi_output_estimate(ma_device* device, int64_t* queue_us) {
    *queue_us = -1;
#ifdef MA_SUPPORT_WASAPI
    if (audio_wasapi_estimate_device == device) {
        *queue_us = audio_wasapi_padding_us;
        return audio_wasapi_estimate_us;
    }
#else
    (void)device;
#endif
    return -1;
}
#endif

#ifdef _WIN32
static _Thread_local struct {
    ma_device* device;
    int64_t first_us;
    uint64_t frames;
} audio_capture_qpc;

static void audio_timing_begin(void* opaque, unsigned int frames, int capture) {
    ma_device* device = opaque;
    (void)frames;
    if (capture && device->pContext->backend == ma_backend_wasapi && device->noFixedSizedCallback && audio_wasapi_capture_head) {
        const int64_t time = audio_wasapi_qpc_us(audio_wasapi_capture_head);
        const ma_uint64 delay = ma_data_converter_get_output_latency(&device->capture.converter);
        audio_capture_qpc.device = device;
        audio_capture_qpc.first_us = time ? time - (int64_t)delay * 1000000 / device->sampleRate : 0;
        audio_capture_qpc.frames = 0;
    }
    audio_wasapi_capture_head = 0;
}

static void audio_timing_end(void) { audio_capture_qpc.device = NULL; }
#endif

int64_t audio_stream_frame_time(ma_device* device, unsigned int frames, int* valid) {
    *valid = 0;
#ifdef __linux__
    if (audio_timing.device == device) {
        int64_t time = audio_timing.first_us + (int64_t)audio_timing.frames * 1000000 / device->sampleRate;
        audio_timing.frames += frames; *valid = audio_timing.valid;
        if (device->pContext->backend == ma_backend_alsa) return 0; /* Оценка АЦП отдельно от существующего PTS. */
        return time;
    }
#elif defined(MA_SUPPORT_WASAPI)
    if (audio_capture_qpc.device == device) audio_capture_qpc.frames += frames;
    audio_wasapi_playback_snapshot(device, frames);
#else
    (void)device; (void)frames;
#endif
    return 0;
}

/* После frame_time того же callback: оценка первого PCM независимо от часов PTS. */
int64_t audio_stream_capture_estimate(ma_device* device, unsigned int frames) {
#ifdef __linux__
    if (audio_timing.device == device && audio_timing.capture_estimate_us > 0 && audio_timing.frames >= frames)
        return audio_timing.capture_estimate_us + (int64_t)(audio_timing.frames - frames) * 1000000 / device->sampleRate;
#elif defined(_WIN32)
    if (audio_capture_qpc.device == device && audio_capture_qpc.first_us > 0 && audio_capture_qpc.frames >= frames)
        return audio_capture_qpc.first_us + (int64_t)(audio_capture_qpc.frames - frames) * 1000000 / device->sampleRate;
#else
    (void)device; (void)frames;
#endif
    return 0;
}

int audio_stream_capture_missing(ma_device* device) {
#ifdef __linux__
    return audio_timing.device == device && audio_timing.missing;
#else
    (void)device; return 0;
#endif
}

#ifdef __linux__
#include "stream_audio_device_linux.inc"

struct stream_audio_device* stream_audio_device_open_alsa_deadline(ma_backend backend, const ma_device_id* id, intptr_t wake, int* error) {
    ma_device_id raw = {0};
    ma_context route;
    ma_result result = ma_context_init(&backend, 1, NULL, &route);
    if (result == MA_SUCCESS) {
        result = route.backend == backend ? audio_alsa_device_id(&route, ma_device_type_playback, id, &raw) : MA_NO_BACKEND;
        ma_context_uninit(&route);
    }
    if (result != MA_SUCCESS || strncmp(raw.alsa, "hw:", 3) || !raw.alsa[3]) {
        if (result == MA_SUCCESS) result = MA_NO_DEVICE;
        if (error) *error = result == MA_BUSY ? -EBUSY : result == MA_ACCESS_DENIED ? -EACCES : -ENODEV;
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct ALSA playback route unavailable backend=%s selected=%d result=%d (%s)",
                   ma_get_backend_name(backend), id != NULL, result, ma_result_description(result));
        return NULL;
    }
    return stream_audio_device_open_linux(ma_backend_alsa, &raw, STREAM_ALSA_DEADLINE_RING, wake, 1, error);
}
#endif

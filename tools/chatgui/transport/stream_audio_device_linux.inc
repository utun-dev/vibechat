/* Включается после реализации miniaudio для доступа к её ABI PulseAudio и ALSA. */
#include "stream_audio_device.h"
#include "../../../lib/debug_config.h"
#include "../../../lib/mem.h"
#include <poll.h>
#include <sys/time.h>
#include <unistd.h>

#if defined(MA_SUPPORT_PULSEAUDIO)
typedef int (*stream_pulse_poll)(struct pollfd*, unsigned long, int, void*);
typedef void (*stream_pulse_set_poll)(ma_pa_mainloop*, stream_pulse_poll, void*);
typedef int (*stream_pulse_step)(ma_pa_mainloop*);
typedef int (*stream_pulse_prepare)(ma_pa_mainloop*, int);
typedef void (*stream_pulse_notify)(ma_pa_stream*, ma_pa_stream_notify_cb_t, void*);
#ifdef MA_NO_RUNTIME_LINKING
typedef pa_timing_info stream_pulse_timing;
#else
/* Публичный ABI pa_timing_info до read_index для сборки без заголовков libpulse. Индексы в байтах. */
typedef struct {
    struct timeval timestamp;
    int synchronized_clocks;
    ma_uint64 sink_usec, source_usec, transport_usec;
    int playing, write_index_corrupt;
    int64_t write_index;
    int read_index_corrupt;
    int64_t read_index;
} stream_pulse_timing;
#endif
typedef const stream_pulse_timing* (*stream_pulse_get_timing)(ma_pa_stream*);
typedef int64_t (*stream_pulse_get_underrun)(const ma_pa_stream*);
typedef ma_pa_operation* (*stream_pulse_update_timing)(ma_pa_stream*, ma_pa_stream_success_cb_t, void*);
#endif

#if defined(MA_SUPPORT_ALSA)
typedef int (*stream_alsa_set_params)(ma_snd_pcm_t*, ma_snd_pcm_format_t, ma_snd_pcm_access_t, unsigned, unsigned, int, unsigned);
typedef int (*stream_alsa_get_params)(ma_snd_pcm_t*, ma_snd_pcm_uframes_t*, ma_snd_pcm_uframes_t*);
typedef int (*stream_alsa_avail_delay)(ma_snd_pcm_t*, ma_snd_pcm_sframes_t*, ma_snd_pcm_sframes_t*);
typedef int (*stream_alsa_poll_count)(ma_snd_pcm_t*);
typedef int (*stream_alsa_poll_fill)(ma_snd_pcm_t*, struct pollfd*, unsigned);
#endif

struct stream_audio_device {
    ma_context ctx;
    int wake, started, underrun;
    struct pollfd* pollfds;
    unsigned pollcount, pollcapacity;
    unsigned capacity, period;
    int wait_error, deadline;
    char alsa_name[sizeof(((ma_device_id*)0)->alsa)];
    uint64_t null_written, null_played, null_at, null_elapsed_frames;
#if defined(MA_SUPPORT_PULSEAUDIO)
    ma_pa_stream* pulse;
    int pulse_playing, pulse_error, pulse_drained, pulse_timing_pending;
    uint64_t pulse_requested_at, pulse_timing_at, pulse_drain_at;
    uint64_t pulse_written, pulse_consumed, pulse_consumed_at;
    uint64_t pulse_underrun_at, pulse_resumed_at;
    int64_t pulse_underrun_frame;
    stream_pulse_get_timing pulse_get_timing;
    stream_pulse_get_underrun pulse_get_underrun;
    stream_pulse_update_timing pulse_update_timing;
    stream_pulse_prepare pulse_prepare;
    stream_pulse_step pulse_poll, pulse_dispatch;
#endif
#if defined(MA_SUPPORT_ALSA)
    ma_snd_pcm_t* alsa;
    stream_alsa_avail_delay alsa_avail_delay;
    int alsa_mmap; /* Записываем готовые кадры прямо в кольцо hw: через begin/commit. */
#endif
};

static uint64_t stream_native_now(void) {
    struct timespec spec;
    clock_gettime(CLOCK_MONOTONIC, &spec);
    return (uint64_t)spec.tv_sec * 1000000 + spec.tv_nsec / 1000;
}

#if defined(MA_SUPPORT_PULSEAUDIO)
#define STREAM_PA(out, fn) ((ma_ ## fn ## _proc)(out)->ctx.pulse.fn)
static int stream_pulse_poll_wake(struct pollfd* fds, unsigned long count, int timeout, void* arg) {
    struct stream_audio_device* out = arg;
    if (count >= out->pollcapacity) {
        struct pollfd* resized = u_realloc(out->pollfds, (count + 1) * sizeof(*resized));
        if (!resized) { errno = ENOMEM; return -1; }
        out->pollfds = resized; out->pollcapacity = (unsigned)count + 1;
    }
    if (count) memcpy(out->pollfds, fds, count * sizeof(*fds));
    out->pollfds[count] = (struct pollfd){out->wake, POLLIN, 0};
    int result = poll(out->pollfds, count + 1, timeout);
    if (result >= 0 && count) memcpy(fds, out->pollfds, count * sizeof(*fds));
    if (result > 0 && out->pollfds[count].revents) result--;
    return result;
}
static void stream_pulse_underflow(ma_pa_stream* stream, void* arg) {
    struct stream_audio_device* out = arg;
    if (!out->pulse_playing || out->pulse_drain_at) return;
    out->pulse_playing = 0;
    if (!out->underrun) {
        int64_t index = out->pulse_get_underrun(stream);
        out->pulse_underrun_frame = index < 0 ? -1 : index / 4;
        out->pulse_underrun_at = stream_native_now();
        out->underrun = 1;
    }
}

static void stream_pulse_started(ma_pa_stream* stream, void* arg) {
    (void)stream;
    struct stream_audio_device* out = arg;
    out->pulse_playing = 1;
    out->pulse_resumed_at = stream_native_now();
}

static void stream_pulse_uncorked(ma_pa_stream* stream, int success, void* arg) {
    (void)stream;
    struct stream_audio_device* out = arg;
    if (!success) {
        out->pulse_error = -EIO;
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio uncork failed pa_error=%d",
                    STREAM_PA(out, pa_context_errno)(out->ctx.pulse.pPulseContext));
    }
}

static void stream_pulse_timed(ma_pa_stream* stream, int success, void* arg) {
    struct stream_audio_device* out = arg;
    out->pulse_timing_pending = 0;
    if (!success) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio timing request failed pa_error=%d",
                   STREAM_PA(out, pa_context_errno)(out->ctx.pulse.pPulseContext));
        return;
    }
    out->pulse_timing_at = stream_native_now();
    const stream_pulse_timing* timing = out->pulse_get_timing(stream);
    if (!timing || timing->read_index_corrupt || timing->read_index < 0) return;
    uint64_t read = (uint64_t)timing->read_index / 4;
    uint64_t consumed = ma_min(read, out->pulse_written);
    if (consumed > out->pulse_consumed) {
        /* Привязка только при продвижении read. Повторный снимок остановленного read не продлевает хвост на устройстве. */
        uint64_t transit = ma_min(timing->transport_usec, out->pulse_timing_at - out->pulse_requested_at);
        uint64_t at = out->pulse_timing_at - transit + timing->sink_usec;
        /* При EOF PipeWire может дочитать квант с тишиной после последнего PCM. */
        uint64_t padding = (read - consumed) * 1000 / 48;
        out->pulse_consumed_at = at - ma_min(at, padding);
        out->pulse_consumed = consumed;
    }
}

static void stream_pulse_drained(ma_pa_stream* stream, int success, void* arg) {
    (void)stream;
    struct stream_audio_device* out = arg;
    if (!success) {
        out->pulse_error = -EIO;
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio drain failed pa_error=%d written_frames=%llu",
                    STREAM_PA(out, pa_context_errno)(out->ctx.pulse.pPulseContext), (unsigned long long)out->pulse_written);
        return;
    }
    out->pulse_drained = 1;
    uint64_t now = stream_native_now();
    if (out->pulse_consumed < out->pulse_written) {
        /* Drain может подтвердить короткий хвост раньше очередного ответа timing. */
        out->pulse_consumed = out->pulse_written;
        out->pulse_consumed_at = now;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio drain completed written_frames=%llu elapsed_us=%llu",
                (unsigned long long)out->pulse_written, (unsigned long long)(now - out->pulse_drain_at));
}

static int stream_pulse_open(struct stream_audio_device* out, const ma_device_id* id, unsigned target) {
    ma_pa_mainloop* loop = out->ctx.pulse.pMainLoop;
#define PA_LOAD(symbol, type) ((type)dlsym(out->ctx.pulse.pulseSO, symbol))
    stream_pulse_set_poll set_poll = PA_LOAD("pa_mainloop_set_poll_func", stream_pulse_set_poll);
    stream_pulse_notify set_underflow = PA_LOAD("pa_stream_set_underflow_callback", stream_pulse_notify);
    stream_pulse_notify set_started = PA_LOAD("pa_stream_set_started_callback", stream_pulse_notify);
    out->pulse_prepare = PA_LOAD("pa_mainloop_prepare", stream_pulse_prepare);
    out->pulse_poll = PA_LOAD("pa_mainloop_poll", stream_pulse_step);
    out->pulse_dispatch = PA_LOAD("pa_mainloop_dispatch", stream_pulse_step);
    out->pulse_get_timing = PA_LOAD("pa_stream_get_timing_info", stream_pulse_get_timing);
    out->pulse_get_underrun = PA_LOAD("pa_stream_get_underflow_index", stream_pulse_get_underrun);
    out->pulse_update_timing = PA_LOAD("pa_stream_update_timing_info", stream_pulse_update_timing);
#undef PA_LOAD
    if (!set_poll || !set_underflow || !set_started || !out->pulse_prepare || !out->pulse_poll || !out->pulse_dispatch
        || !out->pulse_get_timing || !out->pulse_get_underrun || !out->pulse_update_timing)
        return -ENOSYS;
    set_poll(loop, stream_pulse_poll_wake, out);
    ma_pa_sample_spec spec = {MA_PA_SAMPLE_S16LE, 48000, 2};
    out->pulse = STREAM_PA(out, pa_stream_new)(out->ctx.pulse.pPulseContext, "VibeChat Low Latency", &spec, NULL);
    if (!out->pulse) return -EIO;
    set_underflow(out->pulse, stream_pulse_underflow, out);
    set_started(out->pulse, stream_pulse_started, out);
    out->pulse_underrun_frame = -1;
    /* Сервер сохраняет недочитанный PCM при underrun. Дальше запись только с конца очереди. */
    ma_pa_buffer_attr attr = {(uint32_t)-1, target * 4, 240 * 4, 240 * 4, (uint32_t)-1};
    int flags = MA_PA_STREAM_START_CORKED | MA_PA_STREAM_ADJUST_LATENCY;
    if (id) flags |= MA_PA_STREAM_DONT_MOVE;
    int result = STREAM_PA(out, pa_stream_connect_playback)(out->pulse, id ? id->pulse : NULL, &attr, flags, NULL, NULL);
    if (result < 0) return result;
    uint64_t deadline = stream_native_now() + 1200000;
    while (STREAM_PA(out, pa_stream_get_state)(out->pulse) == MA_PA_STREAM_CREATING) {
        if (stream_native_now() >= deadline) return -ETIMEDOUT;
        stream_audio_device_wait(out, 25, 1);
    }
    if (STREAM_PA(out, pa_stream_get_state)(out->pulse) != MA_PA_STREAM_READY) return -EIO;
    const ma_pa_buffer_attr* actual = STREAM_PA(out, pa_stream_get_buffer_attr)(out->pulse);
    if (!actual || actual->tlength < 4 || actual->minreq < 4 || actual->prebuf < 4 || actual->prebuf > actual->tlength) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio prebuffer negotiation failed target_frames=%u "
                    "tlength_bytes=%u prebuf_bytes=%u minreq_bytes=%u", target, actual ? actual->tlength : 0,
                    actual ? actual->prebuf : 0, actual ? actual->minreq : 0);
        return -EINVAL;
    }
    out->capacity = actual->tlength / 4;
    out->period = actual->minreq / 4;
    return 0;
}

/* Не считать клиентский запрос на запись замером очереди. Снимки read приходят независимо от writable. */
static struct stream_audio_device_state stream_pulse_state(struct stream_audio_device* out) {
    struct stream_audio_device_state s = {.played = -1, .underrun_frame = -1};
    if (out->pulse_error || STREAM_PA(out, pa_stream_get_state)(out->pulse) != MA_PA_STREAM_READY) {
        s.error = out->pulse_error ? out->pulse_error : -EIO;
        return s;
    }
    s.route = STREAM_PA(out, pa_stream_get_device_name)(out->pulse);
    size_t writable = STREAM_PA(out, pa_stream_writable_size)(out->pulse);
    const ma_pa_buffer_attr* actual = STREAM_PA(out, pa_stream_get_buffer_attr)(out->pulse);
    if (writable == (size_t)-1 || !actual || actual->minreq < 4 || actual->prebuf < 4 || actual->prebuf > actual->tlength) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio invalid buffer state route=%s writable_bytes=%zu "
                    "tlength_bytes=%u prebuf_bytes=%u minreq_bytes=%u", s.route ? s.route : "?", writable,
                    actual ? actual->tlength : 0, actual ? actual->prebuf : 0, actual ? actual->minreq : 0);
        s.error = -EIO;
        return s;
    }
    s.writable = (unsigned)(writable / 4); s.capacity = actual->tlength / 4; s.period = actual->minreq / 4;
    s.prebuffer = actual->prebuf / 4;
    s.playing = out->pulse_playing && STREAM_PA(out, pa_stream_is_suspended)(out->pulse) == 0;
    s.underrun = out->underrun; out->underrun = 0;
    s.underrun_at = (int64_t)out->pulse_underrun_at; s.underrun_frame = out->pulse_underrun_frame;
    s.resumed_at = (int64_t)out->pulse_resumed_at;
    s.consumed = out->pulse_consumed; s.consumed_at = (int64_t)out->pulse_consumed_at;
    uint64_t now = stream_native_now();
    uint64_t interval = ma_max(2000, ma_min(10000, (uint64_t)s.period * 1000 / 96));
    const stream_pulse_timing* timing = out->pulse_get_timing(out->pulse);
    if (!out->started) {
        s.queue_known = 1;
        s.queued = (unsigned)out->pulse_written;
    } else if (timing && out->pulse_timing_at && now - out->pulse_timing_at <= interval * 3
               && !timing->read_index_corrupt && !timing->write_index_corrupt && timing->read_index >= 0 && timing->write_index >= 0) {
        if (timing->read_index > timing->write_index && !out->pulse_drain_at) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio read crossed write route=%s read_bytes=%lld write_bytes=%lld",
                        s.route ? s.route : "?", (long long)timing->read_index, (long long)timing->write_index);
            s.error = -EIO;
            return s;
        }
        s.queue_known = 1;
        s.queued = timing->write_index > timing->read_index ? (unsigned)((timing->write_index - timing->read_index) / 4) : 0;
    }
    if (out->started && !out->pulse_drained && !out->pulse_timing_pending
        && (now - out->pulse_requested_at >= interval || s.underrun)) {
        out->pulse_requested_at = now;
        ma_pa_operation* op = out->pulse_update_timing(out->pulse, stream_pulse_timed, out);
        if (op) {
            out->pulse_timing_pending = 1;
            STREAM_PA(out, pa_operation_unref)(op);
        } else {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio cannot request timing pa_error=%d",
                       STREAM_PA(out, pa_context_errno)(out->ctx.pulse.pPulseContext));
        }
    }
    return s;
}
#endif

#if defined(MA_SUPPORT_ALSA)
#define STREAM_ALSA(out, fn) ((ma_ ## fn ## _proc)(out)->ctx.alsa.fn)
static int stream_alsa_open(struct stream_audio_device* out, const ma_device_id* id, unsigned target) {
    ma_strcpy_s(out->alsa_name, sizeof(out->alsa_name), id ? id->alsa : "default");
    int flags = MA_SND_PCM_NONBLOCK;
    if (out->deadline) flags |= MA_SND_PCM_NO_AUTO_RESAMPLE | MA_SND_PCM_NO_AUTO_CHANNELS | MA_SND_PCM_NO_AUTO_FORMAT;
    int result = STREAM_ALSA(out, snd_pcm_open)(&out->alsa, out->alsa_name, MA_SND_PCM_STREAM_PLAYBACK, flags);
    if (result < 0) return result;
#define ALSA_LOAD(symbol, type) ((type)dlsym(out->ctx.alsa.asoundSO, symbol))
    stream_alsa_set_params set_params = ALSA_LOAD("snd_pcm_set_params", stream_alsa_set_params);
    stream_alsa_get_params get_params = ALSA_LOAD("snd_pcm_get_params", stream_alsa_get_params);
    stream_alsa_poll_count poll_count = ALSA_LOAD("snd_pcm_poll_descriptors_count", stream_alsa_poll_count);
    stream_alsa_poll_fill poll_fill = ALSA_LOAD("snd_pcm_poll_descriptors", stream_alsa_poll_fill);
    out->alsa_avail_delay = ALSA_LOAD("snd_pcm_avail_delay", stream_alsa_avail_delay);
#undef ALSA_LOAD
    if (!set_params || !get_params || !poll_count || !poll_fill || !out->alsa_avail_delay) return -ENOSYS;
    const unsigned latency = target * 1000 / 48;
    if (out->deadline) {
        result = -ENOSYS;
        if (out->ctx.alsa.snd_pcm_avail_update && out->ctx.alsa.snd_pcm_mmap_begin && out->ctx.alsa.snd_pcm_mmap_commit) {
            result = set_params(out->alsa, MA_SND_PCM_FORMAT_S16_LE, MA_SND_PCM_ACCESS_MMAP_INTERLEAVED, 2, 48000, 0, latency);
        }
        out->alsa_mmap = result >= 0;
        if (!out->alsa_mmap)
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "ALSA mmap unavailable route=%s error=%d, trying writei", out->alsa_name, result);
    }
    if (!out->alsa_mmap)
        result = set_params(out->alsa, MA_SND_PCM_FORMAT_S16_LE, MA_SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, !out->deadline, latency);
    if (result < 0) return result;
    ma_snd_pcm_uframes_t capacity, period;
    result = get_params(out->alsa, &capacity, &period);
    if (result < 0 || !capacity || !period) return result < 0 ? result : -EIO;
    out->capacity = (unsigned)capacity; out->period = (unsigned)period;
    if (out->deadline)
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "ALSA playback route=%s access=%s ring_frames=%u period_frames=%u quantum_frames=%u",
                   out->alsa_name, out->alsa_mmap ? "MMAP_INTERLEAVED" : "RW_INTERLEAVED", out->capacity, out->period,
                   STREAM_ALSA_DEADLINE_QUANTUM);
    if (out->deadline && out->capacity < STREAM_ALSA_DEADLINE_TARGET) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct ALSA ring too small route=%s capacity_frames=%u period_frames=%u",
                   out->alsa_name, out->capacity, out->period);
        return -EINVAL;
    }
    size_t sw_bytes = STREAM_ALSA(out, snd_pcm_sw_params_sizeof)();
    ma_snd_pcm_sw_params_t* sw = u_malloc(sw_bytes);
    if (!sw) return -ENOMEM;
    result = STREAM_ALSA(out, snd_pcm_sw_params_current)(out->alsa, sw);
    if (result >= 0) result = STREAM_ALSA(out, snd_pcm_sw_params_set_start_threshold)(out->alsa, sw, capacity + 1);
    if (result >= 0) result = STREAM_ALSA(out, snd_pcm_sw_params_set_avail_min)(out->alsa, sw, period);
    if (result >= 0) result = STREAM_ALSA(out, snd_pcm_sw_params)(out->alsa, sw);
    u_free(sw);
    if (result < 0) return result;
    result = poll_count(out->alsa);
    if (result < 0) return result;
    out->pollcount = (unsigned)result;
    out->pollfds = u_calloc(out->pollcount + 1, sizeof(*out->pollfds));
    if (!out->pollfds) return -ENOMEM;
    out->pollfds[0] = (struct pollfd){out->wake, POLLIN, 0};
    return poll_fill(out->alsa, out->pollfds + 1, out->pollcount);
}

/* Публикуем только непрерывную часть. Остаток кванта остаётся у микшера для следующего
 * вызова, в том числе при переходе через конец кольца. AEC получает только принятый PCM. */
static int stream_alsa_mmap_write(struct stream_audio_device* out, const int16_t* pcm, unsigned frames) {
    const ma_snd_pcm_channel_area_t* areas = NULL;
    ma_snd_pcm_uframes_t offset = 0, count = ma_min(frames, STREAM_ALSA_DEADLINE_QUANTUM);
    const ma_snd_pcm_sframes_t available = STREAM_ALSA(out, snd_pcm_avail_update)(out->alsa);
    if (available <= 0) return (int)available;
    count = ma_min(count, (ma_snd_pcm_uframes_t)available);
    const int result = STREAM_ALSA(out, snd_pcm_mmap_begin)(out->alsa, &areas, &offset, &count);
    if (result < 0) return result;
    if (count && (!areas || !areas[0].addr || areas[0].addr != areas[1].addr ||
                  areas[0].first != 0 || areas[1].first != 16 || areas[0].step != 32 || areas[1].step != 32 ||
                  offset >= out->capacity || count > out->capacity - offset || count > frames || count > STREAM_ALSA_DEADLINE_QUANTUM)) {
        const int cancel = (int)STREAM_ALSA(out, snd_pcm_mmap_commit)(out->alsa, offset, 0);
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA invalid mmap stereo area route=%s offset=%lu count=%lu ring=%u cancel=%d",
                    out->alsa_name, (unsigned long)offset, (unsigned long)count, out->capacity, cancel);
        return -EINVAL;
    }
    if (count) memcpy((int16_t*)areas[0].addr + offset * 2, pcm, count * 2 * sizeof(*pcm));
    const ma_snd_pcm_sframes_t accepted = STREAM_ALSA(out, snd_pcm_mmap_commit)(out->alsa, offset, count);
    if (accepted > (ma_snd_pcm_sframes_t)count) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA invalid mmap commit route=%s requested=%lu accepted=%ld",
                    out->alsa_name, (unsigned long)count, (long)accepted);
        return -EIO;
    }
    return (int)accepted;
}
#endif

static struct stream_audio_device* stream_audio_device_open_linux(ma_backend backend, const ma_device_id* id, unsigned target,
                                                                 intptr_t wake, int deadline, int* error) {
    if (error) *error = 0;
    struct stream_audio_device* out = u_calloc(1, sizeof(*out));
    if (!out) { if (error) *error = -ENOMEM; DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio Linux allocation failed"); return NULL; }
    out->wake = (int)wake; out->deadline = deadline;
    ma_result init = ma_context_init(&backend, 1, NULL, &out->ctx);
    if (init != MA_SUCCESS || out->ctx.backend != backend) {
        if (error) *error = init == MA_ACCESS_DENIED ? -EACCES : -ENODEV;
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio Linux context backend=%d result=%d", backend, init);
        if (init == MA_SUCCESS) ma_context_uninit(&out->ctx);
        u_free(out); return NULL;
    }
    int result = -ENOSYS;
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (backend == ma_backend_pulseaudio) result = stream_pulse_open(out, id, target);
#endif
#if defined(MA_SUPPORT_ALSA)
    if (backend == ma_backend_alsa) result = stream_alsa_open(out, id, target);
#endif
    if (backend == ma_backend_null) { out->capacity = target; out->period = 480; result = 0; }
    if (result >= 0) return out;
    if (error) *error = result;
    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio Linux open backend=%d route=%s selected=%d deadline=%d error=%d",
               backend, out->alsa_name[0] ? out->alsa_name : "default", id != NULL, deadline, result);
    stream_audio_device_close(out); return NULL;
}

struct stream_audio_device* stream_audio_device_open(ma_backend backend, const ma_device_id* id, unsigned target, intptr_t wake) {
    return stream_audio_device_open_linux(backend, id, target, wake, 0, NULL);
}

void stream_audio_device_close(struct stream_audio_device* out) {
    if (!out) return;
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (out->pulse) { STREAM_PA(out, pa_stream_disconnect)(out->pulse); STREAM_PA(out, pa_stream_unref)(out->pulse); }
#endif
#if defined(MA_SUPPORT_ALSA)
    if (out->alsa) STREAM_ALSA(out, snd_pcm_close)(out->alsa);
#endif
    ma_context_uninit(&out->ctx); u_free(out->pollfds); u_free(out);
}

struct stream_audio_device_state stream_audio_device_state(struct stream_audio_device* out) {
    struct stream_audio_device_state s = {.capacity = out->capacity, .period = out->period, .queue_known = 1, .deadline = out->deadline, .played = -1};
    if (out->wait_error) { s.error = out->wait_error; return s; }
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (out->pulse) return stream_pulse_state(out);
#endif
#if defined(MA_SUPPORT_ALSA)
    if (out->alsa) {
        s.route = out->alsa_name;
        ma_snd_pcm_sframes_t available = 0, delay = 0;
        const int64_t before = stream_native_now();
        int result = out->alsa_avail_delay(out->alsa, &available, &delay);
        s.output_at = before + ((int64_t)stream_native_now() - before) / 2;
        if (result == -EPIPE || (result >= 0 && out->underrun)) {
            out->underrun = 0;
            s.underrun = 1; out->started = 0;
            result = STREAM_ALSA(out, snd_pcm_prepare)(out->alsa);
            available = out->capacity;
        }
        if (result < 0) s.error = result;
        s.writable = available > 0 ? (unsigned)available : 0;
        s.output_delay = !s.underrun && delay > 0 ? (unsigned)delay : 0;
        s.queued = s.deadline ? out->capacity - ma_min(s.writable, out->capacity) : s.output_delay;
        return s;
    }
#endif
    uint64_t now = stream_native_now();
    s.route = "null";
    if (out->started) {
        uint64_t elapsed = (now - out->null_at) * 48 / 1000;
        uint64_t step = elapsed - out->null_elapsed_frames;
        out->null_elapsed_frames = elapsed;
        out->null_played = ma_min(out->null_played + step, out->null_written);
    }
    s.played = out->null_played;
    s.queued = (unsigned)(out->null_written - out->null_played);
    // У виртуального выхода нет дополнительной задержки между очередью и ЦАП.
    s.output_at = (int64_t)now;
    s.output_delay = s.queued;
    s.writable = out->capacity - s.queued;
    return s;
}

int stream_audio_device_start(struct stream_audio_device* out) {
    if (out->started) return 0;
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (out->pulse) {
        ma_pa_operation* operation = STREAM_PA(out, pa_stream_cork)(out->pulse, 0, stream_pulse_uncorked, out);
        if (!operation) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio cannot uncork pa_error=%d",
                        STREAM_PA(out, pa_context_errno)(out->ctx.pulse.pPulseContext));
            return -EIO;
        }
        STREAM_PA(out, pa_operation_unref)(operation);
    }
#endif
#if defined(MA_SUPPORT_ALSA)
    if (out->alsa) {
        int result = STREAM_ALSA(out, snd_pcm_start)(out->alsa);
        if (result < 0 && (out->deadline || result != -EBADFD)) return result; /* В обычном режиме мог уже стартовать. */
    }
#endif
    out->started = 1; out->null_at = stream_native_now();
    return 0;
}

int stream_audio_device_write(struct stream_audio_device* out, const int16_t* pcm, unsigned frames) {
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (out->pulse) {
        int rc = STREAM_PA(out, pa_stream_write)(out->pulse, pcm, (size_t)frames * 4, NULL, 0, MA_PA_SEEK_RELATIVE);
        if (rc < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio write failed frames=%u written_frames=%llu pa_error=%d",
                        frames, (unsigned long long)out->pulse_written, STREAM_PA(out, pa_context_errno)(out->ctx.pulse.pPulseContext));
            return -EIO;
        }
        out->pulse_written += frames;
        return (int)frames;
    }
#endif
#if defined(MA_SUPPORT_ALSA)
    if (out->alsa) {
        int result = out->alsa_mmap ? stream_alsa_mmap_write(out, pcm, frames) : (int)STREAM_ALSA(out, snd_pcm_writei)(out->alsa, pcm, frames);
        if (result == -EPIPE) { out->underrun = 1; return 0; }
        return result == -EAGAIN || result == -EINTR ? 0 : result;
    }
#endif
    out->null_written += frames; return (int)frames;
}

int stream_audio_device_drain(struct stream_audio_device* out) {
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (out->pulse && out->pulse_written) {
        if (out->pulse_error) return out->pulse_error;
        if (out->pulse_drained) return 1;
        uint64_t now = stream_native_now();
        if (!out->pulse_drain_at) {
            ma_pa_operation* op = STREAM_PA(out, pa_stream_drain)(out->pulse, stream_pulse_drained, out);
            if (!op) {
                DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio cannot drain pa_error=%d",
                            STREAM_PA(out, pa_context_errno)(out->ctx.pulse.pPulseContext));
                return -EIO;
            }
            out->pulse_drain_at = now;
            STREAM_PA(out, pa_operation_unref)(op);
        } else if (now - out->pulse_drain_at > 2000000 + (uint64_t)out->capacity * 1000 / 48) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio drain timed out written_frames=%llu consumed_frames=%llu",
                        (unsigned long long)out->pulse_written, (unsigned long long)out->pulse_consumed);
            return -ETIMEDOUT;
        }
        return 0;
    }
#else
    (void)out;
#endif
    return 1;
}

void stream_audio_device_wait(struct stream_audio_device* out, unsigned ms, int watch_device) {
    int result;
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (out->pulse) {
        ma_pa_mainloop* loop = out->ctx.pulse.pMainLoop;
        result = out->pulse_prepare(loop, (int)ms * 1000);
        if (result >= 0) result = out->pulse_poll(loop);
        if (result >= 0) result = out->pulse_dispatch(loop);
    } else
#endif
    if (out->pollfds) result = poll(out->pollfds, watch_device ? out->pollcount + 1 : 1, (int)ms);
    else {
        struct pollfd fd = {out->wake, POLLIN, 0};
        result = poll(&fd, 1, (int)ms);
    }
    if (result < 0 && errno != EINTR) out->wait_error = errno ? -errno : -EIO;
    uint64_t discarded;
    if (read(out->wake, &discarded, sizeof(discarded)) < 0 && errno != EAGAIN && errno != EINTR)
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio eventfd read failed errno=%d", errno);
}

/* Реальные ветки miniaudio на null backend: аппаратный звук и сеть не нужны. */
#include "../transport/audio_diagnostics.h"
#include "../../../lib/speex_aec.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t observed_unfilled, observed_no_progress, observed_holes;
static uint32_t callback_count;
static void test_event(const void* device, int kind, int stage, int64_t value, int64_t detail) {
    if (kind == AUDIO_DIAG_UNFILLED) observed_unfilled += (uint64_t)value;
    if (kind == AUDIO_DIAG_NO_PROGRESS) observed_no_progress += (uint64_t)value;
    if (kind == AUDIO_DIAG_HOLE) observed_holes += (uint64_t)value;
    audio_diag_event(device, kind, stage, value, detail);
}
#define MA_DIAGNOSTIC_EVENT(device, kind, stage, value, detail) test_event(device, kind, stage, value, detail)
#define MA_DIAGNOSTIC_LOG(log, level, message) audio_diag_log(log, level, message)
#define MA_PULSE_WAIT_TIMEOUT_MS 20
#define MINIAUDIO_IMPLEMENTATION
#include "../../../lib/miniaudio.h"
#include "../transport/stream_audio_device_linux.inc"

#ifdef MA_SUPPORT_ALSA
/* Разрыв кванта на границе кольца и короткий commit не должны повторять уже принятый PCM. */
static int16_t ring[40 * 2];
static ma_snd_pcm_channel_area_t channels[] = {{ring, 0, 32}, {ring, 16, 32}};
static unsigned cursor, commits, begins, updates;
static int available, begin_error, commit_limit;

static ma_snd_pcm_sframes_t mmap_available(ma_snd_pcm_t* pcm) {
    (void)pcm;
    ++updates;
    return available;
}

static int mmap_begin(ma_snd_pcm_t* pcm, const ma_snd_pcm_channel_area_t** areas,
                      ma_snd_pcm_uframes_t* offset, ma_snd_pcm_uframes_t* count) {
    (void)pcm;
    assert(updates > begins && *count <= 30);
    if (begin_error) return begin_error;
    ++begins;
    *areas = channels;
    *offset = cursor;
    *count = ma_min(*count, 40 - cursor);
    return 0;
}

static ma_snd_pcm_sframes_t mmap_commit(ma_snd_pcm_t* pcm, ma_snd_pcm_uframes_t offset, ma_snd_pcm_uframes_t count) {
    (void)pcm;
    ++commits;
    assert(commits == begins && offset == cursor && count <= 40 - cursor);
    if (commit_limit < 0) return commit_limit;
    const unsigned accepted = ma_min(count, (unsigned)commit_limit);
    cursor = (cursor + accepted) % 40;
    return accepted;
}

static void mapped_playback(void) {
    struct stream_audio_device output = {0};
    output.alsa = (ma_snd_pcm_t*)&output;
    output.capacity = 40;
    output.alsa_mmap = output.deadline = 1;
    output.ctx.alsa.snd_pcm_avail_update = (ma_proc)mmap_available;
    output.ctx.alsa.snd_pcm_mmap_begin = (ma_proc)mmap_begin;
    output.ctx.alsa.snd_pcm_mmap_commit = (ma_proc)mmap_commit;
    int16_t data[40 * 2];
    for (unsigned i = 0; i < 80; ++i) data[i] = (int16_t)(i + 1);
    cursor = 33;
    available = commit_limit = 40;
    assert(stream_audio_device_write(&output, data, 40) == 7 && cursor == 0);
    commit_limit = 3;
    assert(stream_audio_device_write(&output, data + 14, 33) == 3 && cursor == 3);
    commit_limit = 40;
    assert(stream_audio_device_write(&output, data + 20, 30) == 30 && cursor == 33);
    for (unsigned i = 0; i < 80; ++i) assert(ring[(66 + i) % 80] == data[i]);
    available = -EAGAIN;
    assert(!stream_audio_device_write(&output, data, 30) && begins == 3);
    available = 30;
    begin_error = -EINTR;
    assert(!stream_audio_device_write(&output, data, 30) && begins == 3);
    begin_error = 0;
    channels[1].step = 16;
    assert(stream_audio_device_write(&output, data, 30) == -EINVAL && cursor == 33);
    channels[1].step = 32;
    commit_limit = -EPIPE;
    assert(!stream_audio_device_write(&output, data, 30) && output.underrun && cursor == 33);
    assert(commits == begins && updates == 7);
    printf("ALSA mmap: wrap, short commit, retry, invalid layout and XRUN passed\n");
}
#endif

static void callback(ma_device* device, void* out, const void* in, ma_uint32 count) {
    (void)device; (void)in;
    callback_count++;
    if (out) for (ma_uint32 i = 0; i < count; i++) ((int16_t*)out)[i] = 12000;
}

static void starvation(int duplex) {
    ma_backend backend = ma_backend_null;
    ma_context context;
    ma_device device;
    ma_device_config config = ma_device_config_init(duplex ? ma_device_type_duplex : ma_device_type_playback);
    config.capture.format = config.playback.format = ma_format_s16;
    config.capture.channels = config.playback.channels = 1;
    config.sampleRate = 48000; config.periodSizeInFrames = 480; config.dataCallback = callback;
    assert(ma_context_init(&backend, 1, NULL, &context) == MA_SUCCESS);
    assert(ma_device_init(&context, &config, &device) == MA_SUCCESS);
    if (duplex) assert(ma_duplex_rb_init(ma_format_s16, 1, 48000, 48000, 480, NULL, &device.duplexRB) == MA_SUCCESS);
    /* Worker не запускаем: стенд синхронно вызывает backend-обработчик. */
    ma_device__set_state(&device, ma_device_state_started);
    audio_diag_label(&device, duplex ? 1 : 2, duplex ? "test-duplex" : "test-playback");
    int16_t input[480] = {0}, output[480];
    observed_unfilled = 0; callback_count = 0;
    uint64_t untouched = 0;
    for (int tick = 0; tick < 20; tick++) {
        if (duplex && tick < 3) assert(ma_device_handle_backend_data_callback(&device, NULL, input, 480) == MA_SUCCESS);
        for (int i = 0; i < 480; i++) output[i] = 2345;
        assert(ma_device_handle_backend_data_callback(&device, output, NULL, 480) == MA_SUCCESS);
        for (int i = 0; i < 480; i++) untouched += output[i] == 2345;
    }
    assert(untouched == observed_unfilled);
    assert(untouched == 0 && callback_count >= 20);
    printf("starvation duplex=%d unfilled=%llu callback_count=%u PASS\n", duplex,
           (unsigned long long)untouched, callback_count);
    ma_device__set_state(&device, ma_device_state_stopped);
    if (duplex) ma_duplex_rb_uninit(&device.duplexRB);
    ma_device_uninit(&device); ma_context_uninit(&context);
}

#ifdef MA_SUPPORT_PULSEAUDIO
static stream_pulse_timing playback_timing;
static unsigned playback_timing_requests, playback_drain_requests;

static ma_pa_stream_state_t playback_ready(const ma_pa_stream* stream) { (void)stream; return MA_PA_STREAM_READY; }
static const char* playback_route(const ma_pa_stream* stream) { (void)stream; return "test-pulse"; }
static int playback_suspended(const ma_pa_stream* stream) { (void)stream; return 0; }
static size_t playback_writable(const ma_pa_stream* stream) { (void)stream; return 1000 * 4; }
static const ma_pa_buffer_attr* playback_attr(const ma_pa_stream* stream) {
    (void)stream;
    static const ma_pa_buffer_attr attr = {8192, 1216 * 4, 240 * 4, 256 * 4, 0};
    return &attr;
}
static const stream_pulse_timing* playback_get_timing(ma_pa_stream* stream) { (void)stream; return &playback_timing; }
static int64_t playback_underrun_index(const ma_pa_stream* stream) { (void)stream; return 100 * 4; }
static ma_pa_operation* playback_update(ma_pa_stream* stream, ma_pa_stream_success_cb_t cb, void* arg) {
    (void)cb; (void)arg;
    ++playback_timing_requests;
    return (ma_pa_operation*)stream;
}
static ma_pa_operation* playback_drain(ma_pa_stream* stream, ma_pa_stream_success_cb_t cb, void* arg) {
    (void)cb; (void)arg;
    ++playback_drain_requests;
    return (ma_pa_operation*)stream;
}
static void playback_unref(ma_pa_operation* op) { assert(op); }
static int playback_write(ma_pa_stream* stream, const void* pcm, size_t bytes, ma_pa_free_cb_t release,
                          ma_int64 offset, ma_pa_seek_mode_t seek) {
    (void)stream; (void)pcm; (void)release;
    assert(offset == 0 && seek == MA_PA_SEEK_RELATIVE);
    playback_timing.write_index += bytes;
    return 0;
}

static void playback_recovery(void) {
    struct stream_audio_device output = {0};
    output.started = 1;
    output.pulse = (ma_pa_stream*)&output;
    output.pulse_written = 100;
    output.pulse_get_timing = playback_get_timing;
    output.pulse_get_underrun = playback_underrun_index;
    output.pulse_update_timing = playback_update;
    output.ctx.pulse.pa_stream_get_state = (ma_proc)playback_ready;
    output.ctx.pulse.pa_stream_get_device_name = (ma_proc)playback_route;
    output.ctx.pulse.pa_stream_is_suspended = (ma_proc)playback_suspended;
    output.ctx.pulse.pa_stream_writable_size = (ma_proc)playback_writable;
    output.ctx.pulse.pa_stream_get_buffer_attr = (ma_proc)playback_attr;
    output.ctx.pulse.pa_stream_write = (ma_proc)playback_write;
    output.ctx.pulse.pa_stream_drain = (ma_proc)playback_drain;
    output.ctx.pulse.pa_operation_unref = (ma_proc)playback_unref;

    struct stream_audio_device_state state = stream_audio_device_state(&output);
    assert(!state.queue_known && state.writable == 1000 && playback_timing_requests == 1);
    stream_audio_device_state(&output);
    assert(playback_timing_requests == 1);
    playback_timing.read_index = playback_timing.write_index = 100 * 4;
    playback_timing.sink_usec = 10000;
    stream_pulse_timed(output.pulse, 1, &output);
    state = stream_audio_device_state(&output);
    assert(state.queue_known && !state.queued && state.consumed == 100 && state.consumed_at);
    int64_t first_anchor = state.consumed_at;

    stream_pulse_started(output.pulse, &output);
    int16_t pcm[120] = {0};
    assert(stream_audio_device_write(&output, pcm, 60) == 60);
    stream_pulse_underflow(output.pulse, &output);
    stream_pulse_underflow(output.pulse, &output);
    stream_pulse_timed(output.pulse, 1, &output);
    state = stream_audio_device_state(&output);
    assert(state.underrun && !state.playing && state.queued == 60 && state.underrun_frame == 100);
    assert(state.consumed == 100 && state.consumed_at == first_anchor);
    assert(stream_audio_device_write(&output, pcm, 60) == 60);
    state = stream_audio_device_state(&output);
    assert(!state.underrun && !state.playing && state.queued == 120);
    playback_timing.read_index += 120 * 4;
    stream_pulse_timed(output.pulse, 1, &output);
    stream_pulse_started(output.pulse, &output);
    state = stream_audio_device_state(&output);
    assert(state.playing && state.resumed_at >= state.underrun_at && state.consumed == 220 && !state.queued);

    assert(stream_audio_device_write(&output, pcm, 11) == 11);
    assert(stream_audio_device_drain(&output) == 0);
    assert(stream_audio_device_drain(&output) == 0 && playback_drain_requests == 1);
    playback_timing.read_index += 256 * 4; /* Для EOF PipeWire может дочитать весь квант. */
    stream_pulse_timed(output.pulse, 1, &output);
    state = stream_audio_device_state(&output);
    assert(!state.error && !state.queued && state.consumed == 231);
    stream_pulse_drained(output.pulse, 1, &output);
    assert(stream_audio_device_drain(&output) == 1 && playback_drain_requests == 1);
    puts("PulseAudio sequential recovery, timing and short drain PASS");
}

static size_t zero_writable(const ma_pa_stream* stream) {
    (void)stream;
    /* Без внешнего stop callback обязан вернуть управление сам. */
    return 0;
}
static void no_progress(void) {
    ma_context context;
    ma_device device;
    memset(&context, 0, sizeof(context)); memset(&device, 0, sizeof(device));
    device.pContext = &context;
    device.playback.internalFormat = ma_format_s16; device.playback.internalChannels = 1;
    context.pulse.pa_stream_writable_size = (ma_proc)zero_writable;
    ma_device__set_state(&device, ma_device_state_started);
    observed_no_progress = 0;
    ma_device_on_write__pulse((ma_pa_stream*)&device, 960, &device);
    assert(observed_no_progress == 1);
    audio_diag_event(&device, AUDIO_DIAG_CLOSE, -1, 0, 0);
    puts("PulseAudio zero-progress detection PASS");
}
static unsigned int wait_cancelled, wait_unrefed;
static ma_pa_operation_state_t wait_state(const ma_pa_operation* operation) { (void)operation; return MA_PA_OPERATION_RUNNING; }
static void wait_cancel(ma_pa_operation* operation) { (void)operation; ++wait_cancelled; }
static void wait_unref(ma_pa_operation* operation) { (void)operation; ++wait_unrefed; }
static int wait_iterate(ma_pa_mainloop* loop, int block, int* result) {
    (void)loop; (void)result;
    assert(block == 0);
    return 0;
}
static void bounded_wait(void) {
    ma_context context;
    ma_timer timer;
    memset(&context, 0, sizeof(context));
    context.pulse.pa_operation_get_state = (ma_proc)wait_state;
    context.pulse.pa_operation_cancel = (ma_proc)wait_cancel;
    context.pulse.pa_operation_unref = (ma_proc)wait_unref;
    context.pulse.pa_mainloop_iterate = (ma_proc)wait_iterate;
    wait_cancelled = wait_unrefed = 0;
    ma_timer_init(&timer);
    assert(ma_wait_for_operation_and_unref__pulse(&context, NULL, (ma_pa_operation*)&context) == MA_TIMEOUT);
    assert(wait_cancelled == 1 && wait_unrefed == 1);
    assert(ma_timer_get_time_in_seconds(&timer) < 0.5);
    puts("PulseAudio deadline and callback cancellation PASS");
}

static unsigned int hole_frames, hole_drops;
static int hole_peek(ma_pa_stream* stream, const void** data, size_t* bytes) {
    (void)stream; *data = NULL; *bytes = 9600; return 0;
}
static int hole_drop(ma_pa_stream* stream) { (void)stream; ++hole_drops; return 0; }
static void hole_capture(ma_device* device, void* out, const void* in, ma_uint32 frames) {
    (void)device; (void)out;
    assert(in);
    for (ma_uint32 i = 0; i < frames; ++i) assert(((const int16_t*)in)[i] == 0);
    hole_frames += frames;
}
static void capture_hole(void) {
    ma_backend backend = ma_backend_null;
    ma_context context;
    ma_device device;
    ma_device_config config = ma_device_config_init(ma_device_type_capture);
    config.capture.format = ma_format_s16; config.capture.channels = 1; config.sampleRate = 48000;
    config.noFixedSizedCallback = MA_TRUE; config.dataCallback = hole_capture;
    assert(ma_context_init(&backend, 1, NULL, &context) == MA_SUCCESS);
    assert(ma_device_init(&context, &config, &device) == MA_SUCCESS);
    context.pulse.pa_stream_peek = (ma_proc)hole_peek;
    context.pulse.pa_stream_drop = (ma_proc)hole_drop;
    observed_holes = hole_frames = hole_drops = 0;
    ma_device__set_state(&device, ma_device_state_started);
    ma_device_on_read__pulse((ma_pa_stream*)&device, 9600, &device);
    assert(observed_holes == 4800 && hole_frames == 4800 && hole_drops == 1);
    ma_device__set_state(&device, ma_device_state_stopped);
    ma_device_uninit(&device); ma_context_uninit(&context);
    puts("PulseAudio capture hole preserves duration and silence PASS");
}

#endif

/* Характеризация найденной потери хвоста; после исправления ожидаем два кадра. */
static void aec_variable_chunks(void) {
    speex_aec_t* aec = speex_aec_create(48000, 960, 14400, 8);
    int16_t pcm[1920] = {0};
    assert(aec != NULL);
    speex_aec_feed_playback(aec, pcm, 1200);
    speex_aec_feed_playback(aec, pcm + 1200, 720);
    const int frames = speex_aec_delay_fill(aec);
    assert(frames == 2);
    printf("AEC characterization: input=1920 queued=%d*960; all samples preserved\n", frames);
    speex_aec_destroy(aec);
}

int main(void) {
#ifdef MA_SUPPORT_ALSA
    mapped_playback();
#endif
#ifdef MA_HAS_ALSA
    assert(ma_capture_wait_ns__alsa(60, 0, 48000) == 1205000);
    assert(ma_capture_wait_ns__alsa(60, 1, 48000) == 1184167);
    assert(ma_capture_wait_ns__alsa(60, 59, 48000) == 70000);
    assert(ma_capture_wait_ns__alsa(60, 61, 48000) == 70000);
    assert(ma_capture_wait_ns__alsa(60, -EAGAIN, 48000) == 1205000);
#endif
    audio_diag_start();
    starvation(1); starvation(0);
#ifdef MA_SUPPORT_PULSEAUDIO
    playback_recovery();
    no_progress();
    bounded_wait();
    capture_hole();
#endif
    aec_variable_chunks();
    audio_diag_stop();
    return 0;
}

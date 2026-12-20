/* PA snapshot без сервера: несколько converter callbacks принадлежат одному physical PCM-блоку. */
#define MA_DATA_CONVERTER_STACK_BUFFER_SIZE 128
#include "../transport/miniaudio_impl.c"
#include <assert.h>
#include <stdio.h>
static int64_t times[64];
static int64_t estimates[64];
static unsigned counts[64], seen;
static int capture_missing, alsa_timing;
static unsigned overruns, underruns;
static void notification(const ma_device_notification* event) {
    if (event->type == ma_device_notification_type_capture_overrun) overruns++;
    if (event->type == ma_device_notification_type_playback_underrun) underruns++;
}
static int fake_hole(const void* stream, const void** data, size_t* bytes) {
    (void)stream; *data = NULL; *bytes = 64 * 2 * sizeof(float); return 0;
}
static int fake_drop(void* stream) { (void)stream; return 0; }
static int fake_latency(const void* stream, uint64_t* latency, int* negative) {
    (void)stream; *latency = 100000; *negative = 0; return 0;
}
static void observe(ma_device* device, void* output, const void* input, ma_uint32 frames) {
    (void)output; (void)input;
    int measured = 0;
    assert(seen < 64);
    times[seen] = audio_stream_frame_time(device, frames, &measured);
    estimates[seen] = audio_stream_capture_estimate(device, frames);
    counts[seen++] = frames;
    assert(measured == !alsa_timing && seen < 64);
    assert(audio_stream_capture_missing(device) == capture_missing);
}
static int64_t time_us(void) {
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * INT64_C(1000000) + now.tv_nsec / 1000;
}
/* Подмена источника по умолчанию или monitor недопустима даже при совпавшем имени. */
static const char* fake_property(const struct pa_proplist* props, const char* key) {
    if (!strcmp(key, "node.name")) return (const char*)props;
    return !strcmp(key, "object.serial") ? "42" : NULL;
}
static void check_pipewire_source(void) {
    ma_pa_source_info info = {0};
    ma_device_id id = {0};
    unsigned channels = 0;
    struct audio_pulse_route route = {fake_property, &id, &channels};
    info.name = "input";
    info.proplist = (void*)"input";
    info.sample_spec.channels = 2;
    audio_pulse_capture_hardware(NULL, &info, 0, &route);
    assert(!channels && !id.pulse[0]);
    info.monitor_of_sink = (ma_uint32)-1;
    info.name = "another";
    audio_pulse_capture_hardware(NULL, &info, 0, &route);
    assert(!channels && !id.pulse[0]);
    info.name = "input";
    audio_pulse_capture_hardware(NULL, &info, 0, &route);
    assert(channels == 2 && !strcmp(id.pulse, "input"));
}
#ifdef MA_SUPPORT_ALSA
static ma_snd_pcm_sframes_t fake_alsa_avail(ma_snd_pcm_t* pcm) {
    (void)pcm;
    return 120;
}
static ma_snd_pcm_sframes_t fake_alsa_read(ma_snd_pcm_t* pcm, void* buffer, ma_snd_pcm_uframes_t frames) {
    (void)pcm; (void)buffer;
    return frames;
}

/* Выдача с позиции 12 через границу кольца. Первый commit подтверждает только половину участка. */
static float dma_ring[1920 * 2];
static unsigned dma_size = 16;
static ma_snd_pcm_channel_area_t dma_channels[] = {{dma_ring, 0, 64}, {dma_ring, 32, 64}};
static unsigned dma_at = 12, dma_ready = 12, dma_updates, dma_begins, dma_commits;
static ma_snd_pcm_sframes_t dma_avail(ma_snd_pcm_t* pcm) {
    (void)pcm;
    return dma_ready;
}
static ma_snd_pcm_sframes_t dma_update(ma_snd_pcm_t* pcm) {
    ++dma_updates;
    return dma_avail(pcm);
}
static int dma_begin(ma_snd_pcm_t* pcm, const ma_snd_pcm_channel_area_t** areas,
                     ma_snd_pcm_uframes_t* offset, ma_snd_pcm_uframes_t* frames) {
    (void)pcm;
    ++dma_begins;
    assert(dma_updates == dma_begins && *frames <= dma_ready);
    *areas = dma_channels;
    *offset = dma_at;
    *frames = ma_min(*frames, dma_size - dma_at);
    return 0;
}
static ma_snd_pcm_sframes_t dma_commit(ma_snd_pcm_t* pcm, ma_snd_pcm_uframes_t offset, ma_snd_pcm_uframes_t frames) {
    (void)pcm;
    ++dma_commits;
    assert(dma_commits == dma_begins && dma_at == offset && frames <= dma_size - dma_at && frames <= dma_ready);
    if (dma_commits == 1) frames /= 2;
    dma_at = (dma_at + frames) % dma_size;
    dma_ready -= frames;
    return frames;
}
static void check_dma_input(ma_device* device) {
    ma_context* context = device->pContext;
    context->alsa.snd_pcm_avail = (ma_proc)dma_avail;
    context->alsa.snd_pcm_avail_update = (ma_proc)dma_update;
    context->alsa.snd_pcm_mmap_begin = (ma_proc)dma_begin;
    context->alsa.snd_pcm_mmap_commit = (ma_proc)dma_commit;
    device->alsa.isUsingMMapCapture = MA_TRUE;
    device->alsa.captureFrameQuantum = 4; /* Последняя порция больше интервала проверки. */
    device->alsa.captureRingFrames = 16;
    device->alsa.captureDeadlineFrames = device->alsa.captureDeadlineNs = 0;
    for (unsigned i = 0; i < 32; ++i) dma_ring[(24 + i) % 32] = (float)(i + 1);
    float data[30];
    unsigned seen_frames = 0;
    const unsigned portions[] = {2, 2, 3, 5};
    for (unsigned i = 0; i < 4; ++i) {
        ma_uint32 read = 0;
        assert(ma_device_read_deadline__alsa(device, data, i == 2 ? 3 : 15, &read) == MA_SUCCESS);
        assert(read == portions[i]);
        assert(device->alsa.captureQueuedFrames == (i == 0 ? 12 : 0));
        for (unsigned j = 0; j < read * 2; ++j) assert(data[j] == (float)(2 * seen_frames + j + 1));
        seen_frames += read;
        assert(device->alsa.captureDeadlineFrames == seen_frames);
        assert((device->alsa.captureDeadlineNs == 0) == (dma_ready > 0));
    }
    assert(!dma_ready && dma_commits == 4 && seen_frames == 12);
    dma_ready = 1;
    dma_channels[1].step = 16;
    assert(ma_capture_mapped__alsa(device, data, 15) == -EINVAL && dma_ready == 1 && dma_commits == 5);
    /* Пауза 30 мс в кольце на 40 мс, хвост до границы короче порции callback.
     * До полного чтения всех 1440 кадров проверять остаток немедленно, без сна. */
    dma_channels[1].step = 64;
    device->alsa.captureFrameQuantum = 16;
    device->alsa.captureRingFrames = dma_size = 1920;
    device->alsa.captureDeadlineFrames = device->alsa.captureDeadlineNs = 0;
    dma_at = dma_size - 13;
    dma_ready = 1440;
    for (unsigned i = 0; i < dma_ready; ++i) dma_ring[((dma_at + i) % dma_size) * 2] = (float)i;
    seen_frames = 0;
    while (dma_ready) {
        float block[120 * 2];
        ma_uint32 read = 0;
        assert(ma_device_read_deadline__alsa(device, block, 120, &read) == MA_SUCCESS);
        assert(read && read <= 120);
        assert(device->alsa.captureQueuedFrames == (seen_frames == 0 ? 1440 : 0));
        for (unsigned i = 0; i < read; ++i) assert(block[2 * i] == (float)(seen_frames + i));
        seen_frames += read;
        assert((device->alsa.captureDeadlineNs == 0) == (dma_ready > 0));
    }
    assert(seen_frames == 1440 && device->alsa.captureDeadlineFrames == seen_frames);
    dma_ready = 17;
    ma_uint32 read = 0;
    assert(ma_device_read_deadline__alsa(device, data, 15, &read) == MA_SUCCESS);
    assert(device->alsa.captureQueuedFrames == 17 && read == 15);
    puts("ALSA DMA capture: one queue measurement per drain, 40ms ring, drain 30ms backlog without sleep PASS");
    puts("ALSA DMA capture: partial commit, wrap, drain without waiting and invalid layout PASS");
}
#endif
int main(void) {
    check_pipewire_source();
    /* Только dispatch/converter: backend union не подменяется у живого null-device. */
    ma_context context = {0}; ma_device device = {0};
    device.pContext = &context; device.type = ma_device_type_capture;
    device.sampleRate = 48000; device.noFixedSizedCallback = MA_TRUE; device.onData = observe;
    device.capture.format = ma_format_s16; device.capture.channels = 1;
    device.capture.internalFormat = ma_format_f32; device.capture.internalChannels = 2;
    assert(ma_device_set_master_volume(&device, 1) == MA_SUCCESS);
    ma_data_converter_config converter = ma_data_converter_config_init(ma_format_f32, ma_format_s16, 2, 1, 48000, 48000);
    assert(ma_data_converter_init(&converter, NULL, &device.capture.converter) == MA_SUCCESS);
    device.capture.internalSampleRate = 48000;
    context.backend = ma_backend_pulseaudio;
    context.pulse.pa_stream_get_latency = (ma_proc)fake_latency;
    device.pulse.pStreamCapture = (void*)1;
    float input[180 * 2] = {0};
    int64_t now = time_us();
    assert(ma_device_handle_backend_data_callback(&device, NULL, input, 180) == MA_SUCCESS);
    int64_t after = time_us();
    assert(seen == 3 && counts[0] == 64 && counts[1] == 64 && counts[2] == 52);
    assert(times[0] >= now - 100000 && times[0] <= after - 100000);
    assert(estimates[0] == times[0] && estimates[2] == times[2]);
    for (unsigned i = 1; i < seen; ++i) {
        int64_t difference = times[i] - times[0] - (int64_t)i * 64 * 1000000 / 48000;
        assert(difference >= -1 && difference <= 1);
    }
    capture_missing = 1; seen = 0; audio_capture_hole(120);
    now = time_us();
    assert(ma_device_handle_backend_data_callback(&device, NULL, input, 64) == MA_SUCCESS);
    after = time_us();
    assert(seen == 1 && times[0] >= now - 100000 + 2500 && times[0] <= after - 100000 + 2500);
    assert(!estimates[0]);
    assert(!audio_stream_capture_missing(&device)); // Hint действует только внутри dispatch.
    device.onNotification = notification;
    ma_device__set_state(&device, ma_device_state_started);
    context.pulse.pa_stream_peek = (ma_proc)fake_hole; context.pulse.pa_stream_drop = (ma_proc)fake_drop;
    seen = 0;
    ma_device_on_read__pulse(device.pulse.pStreamCapture, 64 * 2 * sizeof(float), &device);
    assert(overruns == 1 && underruns == 0 && seen == 4); // Один hole, четыре converter callbacks.
    audio_diag_pulse_overflow(device.pulse.pStreamCapture, &device);
    assert(overruns == 2 && underruns == 0);
    audio_diag_pulse_underflow(NULL, &device);
    assert(overruns == 2 && underruns == 1);
#ifdef MA_SUPPORT_ALSA
    // В кольце 120 кадров при read на 60. Диагностика видит возраст головы, а часы PTS сохраняют прежний fallback.
    context.backend = ma_backend_alsa; capture_missing = 0; alsa_timing = 1; seen = 0;
    memset(&device.alsa, 0, sizeof(device.alsa)); device.alsa.captureFrameQuantum = 60;
    context.alsa.snd_pcm_avail = (ma_proc)fake_alsa_avail; context.alsa.snd_pcm_readi = (ma_proc)fake_alsa_read;
    ma_uint32 read = 0;
    now = time_us();
    assert(ma_device_read_deadline__alsa(&device, input, 180, &read) == MA_SUCCESS && read == 60);
    after = time_us();
    assert(ma_device_handle_backend_data_callback(&device, NULL, input, read) == MA_SUCCESS);
    assert(seen == 1 && estimates[0] >= now - 2480 && estimates[0] <= after - 2479);
    // ALSA оставляет PTS нулевым. AudioDevice::data вычисляет его от размера полученного блока.
    assert(times[0] == 0 && !audio_stream_capture_estimate(&device, read));
    assert(time_us() - (int64_t)read * 1000000 / device.sampleRate > estimates[0]);
    check_dma_input(&device);
#endif
    ma_data_converter_uninit(&device.capture.converter, NULL);
    puts("audio timing: capture read index, converter offsets, hole/overrun/underrun notifications PASS");
}

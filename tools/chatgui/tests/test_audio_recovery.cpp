/* Настоящие null/PulseAudio devices и Qt timers; wrappers инъецируют сбои либо параметры ручного замера. */
#include "../src/audio_device.h"
#include "../src/acoustic_latency_test.h"
#include "../src/call_audio_engine.h"
#include "../src/radio_audio_engine.h"
#include "../src/audiorecorder.h"
#include "../src/sound_manager.h"
#include "../src/mix_pcm_queue.h"
#include "../src/alsa_mix_source.h"
#include "../transport/stream_audio_device.h"
#include <QCoreApplication>
#include <QApplication>
#include <QMessageBox>
#include <QPushButton>
#include <QThread>
#include <QFile>
#include <cerrno>
#include <cstring>
#include <algorithm>
#include <map>
#include <vector>
#include <mutex>
extern "C" {
#include "utun_instance.h"
#include "call/call_audio.h"
#include "radio/radio_audio.h"
#include "radio/radio.h"
#include "media_async/attachment_send.h"
#include "opus_codec.h"
#include "u_async.h"
#include "debug_config.h"
}

#define REQUIRE(condition) do { if (!(condition)) qFatal("audio recovery line %d: %s", __LINE__, #condition); } while (0)
static UTUN_INSTANCE instance{};
static const QString radioGroup(64, QLatin1Char('7'));
static const QString faultRadioGroup(64, QLatin1Char('8'));
static const QString firstBufferGroup(64, QLatin1Char('a'));
static const QString secondBufferGroup(64, QLatin1Char('b'));
static std::map<ma_context*, int> live;
static std::vector<ma_device*> devices;
static int starts, captureStarts, playbackStarts, contextStarts, failContexts;
static bool failStart, failContext, failDevice;
static bool pulseIntegration;
static bool hardwareCapture;
static bool latencyProbe;
static bool alsaHandoffTest;
static int alsaInputAttempts, alsaOutputAttempts, alsaOutputResult;
static ma_result alsaInputResult = MA_SUCCESS;
static unsigned probeCaptureFrames, probePlaybackFrames;
static std::mutex deviceMutex;
static std::map<ma_device*, ma_device_data_proc> captureCallbacks;
static std::atomic<int> microphoneFault{0}, captureCloses{0}; // 1: нет callback, 2: nullptr, 3: frames=0.
static std::atomic<bool> slowCaptureClose{false};
static std::atomic<unsigned> idleReferences{0}, missingReferences{0};

static void referenceDiagnostic(int, const char*, const char* message) {
    if (std::strstr(message, "mic-capture: idle reference session=")) ++idleReferences;
    if (std::strstr(message, "mic-capture: reference gap session=")) ++missingReferences;
}

static void microphoneData(ma_device* device, void* out, const void* in, ma_uint32 frames) {
    ma_device_data_proc callback;
    { std::lock_guard guard(deviceMutex); callback = captureCallbacks.at(device); }
    int fault = microphoneFault.load();
    if (fault == 1) return;
    callback(device, out, fault == 2 ? nullptr : in, fault == 3 ? 0 : frames);
}

extern "C" UTUN_INSTANCE* gui_bridge_get_inst() { return &instance; }
extern "C" int gui_bridge_is_uasync_ready() { return instance.ua != nullptr; }
extern "C" uint64_t gui_bridge_radio_route(const char* channel) {
    const QString group = QString::fromLatin1(channel);
    if (group == radioGroup) return 7;
    if (group == faultRadioGroup) return 8;
    if (group == firstBufferGroup) return 71;
    if (group == secondBufferGroup) return 73;
    return 0;
}
extern "C" void gui_bridge_post_uasync_fn(void (*fn)(void*), void* arg) { uasync_post(instance.ua, fn, arg); }
extern "C" int gui_bridge_post_bound_fn(void (*fn)(void*), void* arg, UTUN_INSTANCE** binding) {
    if (!instance.ua || !fn || !arg || !binding) {
        DEBUG_WARN(DEBUG_CATEGORY_RADIO, "audio recovery bridge: rejected bound command ua=%p callback=%p arg=%p binding=%p",
            static_cast<void*>(instance.ua), reinterpret_cast<void*>(fn), arg, static_cast<void*>(binding));
        return -1;
    }
    *binding = &instance;
    gui_bridge_post_uasync_fn(fn, arg);
    return 0;
}
extern "C" ma_result __real_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config*, ma_context*);
extern "C" void __real_ma_context_uninit(ma_context*);
extern "C" ma_result __real_ma_device_init(ma_context*, const ma_device_config*, ma_device*);
extern "C" ma_result __real_ma_device_start(ma_device*);
extern "C" void __real_ma_device_uninit(ma_device*);
extern "C" int __real_audio_context_failed(ma_context*);
extern "C" ma_result audio_alsa_capture_id(ma_context*, const ma_device_id*, ma_device_id*);
extern "C" ma_result __real_audio_alsa_capture_id(ma_context*, const ma_device_id*, ma_device_id*);
extern "C" ma_result __wrap_audio_alsa_capture_id(ma_context* context, const ma_device_id* selected, ma_device_id* raw) {
    if (!alsaHandoffTest) return __real_audio_alsa_capture_id(context, selected, raw);
    std::strcpy(raw->alsa, "hw:0,0,0");
    return MA_SUCCESS;
}
extern "C" stream_audio_device* __real_stream_audio_device_open_alsa_deadline(ma_backend, const ma_device_id*, intptr_t, int*);
extern "C" stream_audio_device* __wrap_stream_audio_device_open_alsa_deadline(ma_backend backend, const ma_device_id* id,
                                                                               intptr_t wake, int* error) {
    if (!alsaHandoffTest) return __real_stream_audio_device_open_alsa_deadline(backend, id, wake, error);
    REQUIRE(std::none_of(devices.begin(), devices.end(), [](const auto* d) { return d->type == ma_device_type_playback; }));
    ++alsaOutputAttempts; *error = alsaOutputResult;
    return *error ? nullptr : stream_audio_device_open(ma_backend_null, nullptr, 480, wake);
}
extern "C" int __real_audio_linux_system_capture_available(const ma_context*);
extern "C" int __wrap_audio_linux_system_capture_available(const ma_context* context) {
    return pulseIntegration ? __real_audio_linux_system_capture_available(context) : context && context->backend == ma_backend_null;
}
extern "C" int __real_call_send_media(UTUN_INSTANCE*, uint64_t, const uint8_t*, int, const call_capture_time*);
extern "C" int __wrap_call_send_media(UTUN_INSTANCE* inst, uint64_t id, const uint8_t* data, int size, const call_capture_time* timing) {
    return latencyProbe ? 0 : __real_call_send_media(inst, id, data, size, timing);
}

extern "C" ma_result __wrap_ma_context_init(const ma_backend* wanted, ma_uint32 count, const ma_context_config*, ma_context* context) {
    ++contextStarts;
    if (failContexts > 0) { --failContexts; return MA_ERROR; }
    ma_backend backend = hardwareCapture && count && wanted[0] == ma_backend_alsa ? ma_backend_alsa :
        pulseIntegration ? ma_backend_pulseaudio : ma_backend_null;
    const ma_result result = __real_ma_context_init(&backend, 1, nullptr, context);
    if (result == MA_SUCCESS && alsaHandoffTest && count && wanted[0] == ma_backend_alsa) context->backend = ma_backend_alsa;
    return result;
}
extern "C" void __wrap_ma_context_uninit(ma_context* context) {
    REQUIRE(live[context] == 0);
    if (alsaHandoffTest && context->backend == ma_backend_alsa) context->backend = ma_backend_null;
    __real_ma_context_uninit(context);
}
extern "C" ma_result __wrap_ma_device_init(ma_context* context, const ma_device_config* config, ma_device* device) {
    if (failDevice) { failDevice = false; return MA_ERROR; }
    ma_device_config requested = *config;
    if (alsaHandoffTest && context->backend == ma_backend_alsa) {
        REQUIRE(std::none_of(devices.begin(), devices.end(), [](const auto* d) { return d->type == ma_device_type_capture; }));
        ++alsaInputAttempts;
        if (alsaInputResult) return alsaInputResult;
        context = SoundManager::instance()->context(); // PCM из null, без физического микрофона.
        requested.capture.pDeviceID = nullptr;
        requested.capture.shareMode = ma_share_mode_shared;
    }
    if (config->deviceType == ma_device_type_capture && !hardwareCapture) {
        { std::lock_guard guard(deviceMutex); captureCallbacks[device] = config->dataCallback; }
        requested.dataCallback = microphoneData;
    }
    // Второй виртуальный вход: отдельный null device с тем же аппаратным драйвером.
    if (context->backend == ma_backend_null && config->deviceType == ma_device_type_capture &&
        config->capture.pDeviceID && config->capture.pDeviceID->nullbackend == 1) requested.capture.pDeviceID = nullptr;
    if (latencyProbe) {
        requested.periodSizeInMilliseconds = 0;
        requested.periodSizeInFrames = config->deviceType == ma_device_type_capture ? probeCaptureFrames : probePlaybackFrames;
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "latency-probe: override type=%d period_frames=%u rate=%u",
                   config->deviceType, requested.periodSizeInFrames, requested.sampleRate);
    }
    ma_result result = __real_ma_device_init(context, &requested, device);
    { std::lock_guard guard(deviceMutex);
      if (result == MA_SUCCESS) { ++live[context]; devices.push_back(device); }
      else captureCallbacks.erase(device); }
    return result;
}
extern "C" ma_result __wrap_ma_device_start(ma_device* device) {
    ++starts;
    if (device->type == ma_device_type_capture) {
        ++captureStarts;
        // Некоторые backends вызывают data callback ещё до возврата start.
        std::vector<int16_t> input(1200 * device->capture.channels, 1000);
        if (!pulseIntegration) device->onData(device, nullptr, input.data(), 1200);
    } else ++playbackStarts;
    if (failStart) { failStart = false; return MA_ERROR; }
    return __real_ma_device_start(device);
}
extern "C" void __wrap_ma_device_uninit(ma_device* device) {
    auto context = device->pContext;
    bool capture = device->type == ma_device_type_capture;
    if (capture && slowCaptureClose) QThread::msleep(700);
    __real_ma_device_uninit(device);
    std::lock_guard guard(deviceMutex);
    REQUIRE(live[context] > 0);
    --live[context];
    devices.erase(std::find(devices.begin(), devices.end(), device));
    captureCallbacks.erase(device);
    if (capture) captureCloses++;
}
extern "C" int __wrap_audio_context_failed(ma_context* context) {
    if (failContext) { failContext = false; return 1; }
    return __real_audio_context_failed(context);
}

static void pump(int milliseconds) {
    QElapsedTimer timer; timer.start();
    while (timer.elapsed() < milliseconds) {
        QCoreApplication::processEvents();
        if (latencyProbe && instance.ua) uasync_poll(instance.ua, 0);
        QThread::msleep(1);
    }
}

static void require_output_idle(SoundManager* manager) {
    QElapsedTimer wait; wait.start();
    while (manager->outputAvailable() && wait.elapsed() < 2000) pump(20);
    REQUIRE(!manager->outputAvailable());
    qInfo("output idle: closed after wait=%lldms", (long long)wait.elapsed());
}

/* Общий playback засыпает без источников и не теряет позицию приостановленного PCM. */
static void output_idle(SoundManager* manager) {
    REQUIRE(!manager->outputAvailable());
    std::vector<int16_t> first(48000 * 2, 1000), second(48000 * 2, -1000);
    auto firstId = manager->playRawPcm(first.data(), (int)first.size(), 48000, 1);
    REQUIRE(firstId && manager->outputAvailable());
    pump(100);
    auto secondId = manager->playRawPcm(second.data(), (int)second.size(), 48000, 1);
    REQUIRE(secondId && secondId != firstId);
    manager->stopPcm(firstId); pump(700);
    REQUIRE(manager->outputAvailable() && manager->isPcmPlaying(secondId));

    manager->pausePcm(secondId);
    uint64_t paused = manager->pcmCursor(secondId);
    require_output_idle(manager);
    REQUIRE(manager->pcmCursor(secondId) == paused);
    manager->resumePcm(secondId);
    REQUIRE(manager->outputAvailable());
    pump(100);
    REQUIRE(manager->pcmCursor(secondId) > paused);
    manager->stopPcm(secondId); require_output_idle(manager);

    std::vector<int16_t> shortPcm(4800, 500);
    auto shortId = manager->playRawPcm(shortPcm.data(), (int)shortPcm.size(), 48000, 1);
    REQUIRE(shortId && manager->outputAvailable());
    require_output_idle(manager);
    REQUIRE(!manager->isPcmPlaying(shortId));
    manager->stopPcm(shortId);
    int previousStarts = playbackStarts;
    pump(500);
    REQUIRE(playbackStarts == previousStarts && !manager->outputAvailable());
    qInfo("output idle: startup, multiple PCM, pause/resume, natural end and no spontaneous reopen PASS");
}

/* Включённая рация без RX не держит output; входящая серия будит его без сброса jitter. */
static void radio_output_idle(SoundManager* manager, RadioAudioEngine* radio) {
    debug_level_t previous = g_debug_config.category_levels[DEBUG_CATEGORY_AEC];
    debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_INFO);
    debug_set_log_hook(referenceDiagnostic);
    idleReferences = missingReferences = 0;
    REQUIRE(radio->start(radioGroup) == 0);
    require_output_idle(manager);
    pump(100); REQUIRE(idleReferences > 0);
    unsigned missing = missingReferences.load();
    radio->talkBegin(); pump(150);
    REQUIRE(!manager->outputAvailable() && radio->captureAvailable() && missingReferences == missing);
    radio->talkEnd();

    auto* encoder = opus_codec_encoder_create(48000, 1); REQUIRE(encoder);
    int16_t speech[960]; std::fill_n(speech, 960, 1200);
    uint8_t opus[256]; int len = opus_codec_encode(encoder, speech, 960, opus, sizeof(opus)); REQUIRE(len > 0);
    opus_codec_encoder_destroy(encoder);
    const uint8_t source_ed[32] = {0xd2, 4};
    for (uint16_t seq = 0; seq < 8; ++seq)
        radio_audio_on_frame(&instance, 7, source_ed, 1, seq, 0, opus, len, nullptr);
    REQUIRE(radio_audio_output_needed());
    for (int i = 0; i < 100 && !manager->outputAvailable(); ++i) pump(20);
    REQUIRE(manager->outputAvailable());
    radio_audio_on_frame(&instance, 7, source_ed, 1, 8, 1, nullptr, 0, nullptr);
    for (int i = 0; i < 200 && manager->outputAvailable(); ++i) pump(20);
    REQUIRE(!manager->outputAvailable());
    pump(100); REQUIRE(idleReferences >= 2);
    radio->stop();
    debug_set_log_hook(nullptr);
    debug_set_category_level(DEBUG_CATEGORY_AEC, previous);
    qInfo("radio output: idle AEC, local PTT without missing reference, incoming wake and FIN drain PASS");
}

static void shared_capture(SoundManager* manager) {
    auto inputs = manager->enumerateCaptureDevices();
    REQUIRE(!inputs.empty());
    QString selected;
    for (const auto& input : inputs) if (input.isDefault) selected = input.id;
    REQUIRE(!selected.isEmpty());
    AudioCapture stream, radio;
    std::atomic<unsigned> streamFrames{0}, radioFrames{0};
    std::atomic<int64_t> streamTime{0};
    std::atomic<bool> compareTime{false};
    int streamReady = 0, radioReady = 0, streamStopped = 0, radioStopped = 0, radioChannels = 0;
    auto startStream = [&] {
        return stream.open(selected, AudioCapture::Role::Stream, 2, 1, [&](int channels, int) {
            REQUIRE(channels == 2); ++streamReady; return true;
        }, [&] { ++streamStopped; }, [&](const AudioCapture::Frame& frame) {
            REQUIRE(frame.channels == 2 && frame.timeUs > 0 && frame.pcm);
            streamTime = frame.timeUs; streamFrames += frame.frames;
        });
    };
    auto startRadio = [&] {
        return radio.open({}, AudioCapture::Role::Radio, 1, 2, [&](int channels, int) {
            radioChannels = channels; ++radioReady; return true;
        }, [&] { ++radioStopped; }, [&](const AudioCapture::Frame& frame) {
            REQUIRE(frame.channels == radioChannels && frame.pcm);
            if (compareTime) {
                const auto offset = frame.timeUs - streamTime.load();
                REQUIRE(offset == 0 || offset == 20000); // Mono-буфер разбивает инъекцию из 1200 кадров.
            }
            radioFrames += frame.frames;
        });
    };
    int before = captureStarts;
    REQUIRE(startStream()); REQUIRE(startRadio()); compareTime = true; pump(80);
    REQUIRE(captureStarts == before + 1 && radioChannels == 1 && streamReady == 1 && radioReady == 1);
    REQUIRE(streamFrames > 0 && radioFrames > 0);
    radio.close(); auto captured = streamFrames.load(); pump(60);
    REQUIRE(streamFrames > captured && captureStarts == before + 1 && streamStopped == 0);
    REQUIRE(startRadio()); REQUIRE(captureStarts == before + 1);
    // Detach stream не закрывает устройство и не меняет формат оставшейся рации.
    compareTime = false; stream.close(); streamTime = 0; captured = radioFrames.load(); pump(60);
    REQUIRE(radio.running() && radioFrames > captured && radioChannels == 1 && captureStarts == before + 1);
    radio.close(); REQUIRE(streamStopped == 1 && radioStopped == 2);
    // Обратный порядок: новый stream заменяет mono-профиль рации на свой stereo.
    before = captureStarts;
    REQUIRE(startRadio()); REQUIRE(radioChannels == 1);
    REQUIRE(startStream()); compareTime = true; pump(60);
    REQUIRE(captureStarts == before + 2 && radioChannels == 1 && stream.running() && radio.running());
    // Потеря устройства: обе подписки восстанавливаются одним открытием.
    for (auto* device : devices) if (device->type == ma_device_type_capture) REQUIRE(ma_device_stop(device) == MA_SUCCESS);
    stream.recover(); REQUIRE(!stream.running() && !radio.running());
    pump(300); radio.recover();
    REQUIRE(stream.running() && radio.running() && captureStarts == before + 3);
    radio.close(); stream.close();
    compareTime = false;
    // Разные выбранные устройства сохраняют независимые форматы и жизненные циклы.
    ma_device_id secondId{}; secondId.nullbackend = 1;
    QString second = QString::fromLatin1(ma_get_backend_name(manager->context()->backend)) + '/' +
        QByteArray(reinterpret_cast<const char*>(&secondId), sizeof(secondId)).toBase64();
    before = captureStarts;
    REQUIRE(startStream());
    REQUIRE(radio.open(second, AudioCapture::Role::Radio, 1, 2, [](int channels, int) { REQUIRE(channels == 1); return true; },
        [] {}, [](const AudioCapture::Frame& frame) { REQUIRE(frame.channels == 1); }));
    REQUIRE(captureStarts == before + 2);
    captured = streamFrames.load(); radio.close(); pump(60);
    REQUIRE(streamFrames > captured && captureStarts == before + 2);
    // Неверный явный выбор не заменяется default и не отбирает захват трансляции.
    REQUIRE(!radio.open(QStringLiteral("invalid-input"), AudioCapture::Role::Radio, 1, 2, [](int, int) { return true; },
        [] {}, [](const AudioCapture::Frame&) {}));
    REQUIRE(stream.running() && captureStarts == before + 2);
    radio.close(); stream.close();
    qInfo("shared capture: default/explicit alias, stream priority, attach/detach without restart, recovery PASS");
}

// Фоновый ma_device_init опрашивает PulseAudio, пока GUI проверяет собственный mainloop и список устройств.
static void pulse_stream_preview(SoundManager* manager) {
    auto* gui = manager->context();
    std::atomic<unsigned> frames{0};
    AudioCapture preview, stream;
    auto ready = [](int channels, int) { return channels == 1; };
    auto receive = [&](const AudioCapture::Frame& frame) { if (frame.pcm) frames += frame.frames; };
    REQUIRE(!preview.open({}, AudioCapture::Role::StreamPreview, 1, 0, ready, [] {}, receive));
    REQUIRE(preview.awaitingDecision());
    for (int i = 0; i < 200 && !preview.running(); ++i) pump(10);
    REQUIRE(preview.running() && manager->context() == gui && !devices.empty());
    // Вход открывается первым, затем DSP может запустить отдельный монитор для AEC.
    const int opened = captureStarts;
    auto* input = devices.front()->pContext;
    REQUIRE(input->backend == ma_backend_pulseaudio);
    qInfo("PulseAudio preview: gui_loop=%p capture_loop=%p", gui->pulse.pMainLoop, input->pulse.pMainLoop);
    REQUIRE(input->pulse.pMainLoop != gui->pulse.pMainLoop && input->pulse.pPulseContext != gui->pulse.pPulseContext);
    REQUIRE(!manager->enumeratePlaybackDevices().isEmpty() && !__real_audio_context_failed(gui));
    REQUIRE(stream.open({}, AudioCapture::Role::Stream, 1, 1, ready, [] {}, receive, false, {}, {}, &preview));
    REQUIRE(!preview.subscribed() && captureStarts == opened && devices.front()->pContext == input);
    const auto atHandoff = frames.load();
    for (int i = 0; i < 100 && frames == atHandoff; ++i) pump(10);
    REQUIRE(frames > atHandoff);
    stream.closeAsync();
    stream.close();
    REQUIRE(devices.empty() && !__real_audio_context_failed(gui));
    qInfo("PulseAudio stream preview: independent context, capture handoff and async close PASS");
}

static void pulse_recovery(SoundManager* manager, const QString& control) {
    REQUIRE(manager->context()->backend == ma_backend_pulseaudio && !manager->outputAvailable());
    pulse_stream_preview(manager);
    instance.ua = uasync_create(); REQUIRE(instance.ua);
    REQUIRE(radio_init_instance(&instance) == 0);
    REQUIRE(call_audio_init(&instance) == 0 && radio_audio_init(&instance) == 0);
    auto* call = CallAudioEngine::instance(); auto* radio = RadioAudioEngine::instance();
    REQUIRE(radio->start(radioGroup) == 0);
    require_output_idle(manager); // Радио включено, входящей речи нет: sink-input отсутствует.
    QFile idleReady(control + "/idle_ready"); REQUIRE(idleReady.open(QIODevice::WriteOnly)); idleReady.close();
    REQUIRE(call->start(42) == 0);
    QString separate;
    for (const auto& output : manager->enumeratePlaybackDevices()) {
        ma_device_id id{};
        if (manager->deviceId(output.id, &id) && !strcmp(id.pulse, "utun_test_voice")) separate = output.id;
    }
    REQUIRE(!separate.isEmpty()); call->setPlaybackDevice(separate);
    AudioRecorder recorder; recorder.init(); recorder.startRecording();
    std::vector<int16_t> pcm(48000 * 20, 1000);
    auto pcmId = manager->playRawPcm(pcm.data(), (int)pcm.size(), 48000, 1);
    for (int i = 0; i < 100 && recorder.durationMs() < 300; ++i) pump(50);
    REQUIRE(recorder.durationMs() >= 300 && manager->pcmCursor(pcmId) > 0);
    QFile routesReady(control + "/routes_ready"); REQUIRE(routesReady.open(QIODevice::WriteOnly)); routesReady.close();
    for (int i = 0; i < 100 && !QFile::exists(control + "/moved"); ++i) pump(50);
    REQUIRE(QFile::exists(control + "/moved"));
    pump(500);
    int outputs = 0;
    for (auto* device : devices) if (device->type == ma_device_type_playback) ++outputs;
    REQUIRE(outputs == 1); // Сервер переместил default stream на voice sink: получился один микшер.
    qInfo("PulseAudio route move: call/radio/media merged into one output PASS");
    for (auto* device : devices) if (device->type == ma_device_type_playback) REQUIRE(ma_device_stop(device) == MA_SUCCESS);
    pump(1000); outputs = 0;
    uint64_t wantedRoute = UINT64_C(14695981039346656037);
    for (const char* name = "utun_test_voice"; *name; ++name) { wantedRoute ^= (unsigned char)*name; wantedRoute *= UINT64_C(1099511628211); }
    bool foundWanted = false;
    for (auto* device : devices) if (device->type == ma_device_type_playback) {
        ++outputs;
        if (static_cast<AudioDevice*>(device->pUserData)->route() == wantedRoute) foundWanted = true;
    }
    REQUIRE(foundWanted && outputs >= 1 && outputs <= 2); // Сервер может восстановить прежний move для default stream.
    qInfo("PulseAudio output recovery: desired call route preserved outputs=%d PASS", outputs);
    int duration = recorder.durationMs();
    auto cursor = manager->pcmCursor(pcmId);
    QFile ready(control + "/ready"); REQUIRE(ready.open(QIODevice::WriteOnly)); ready.close();
    for (int i = 0; i < 100 && manager->context(); ++i) pump(50);
    REQUIRE(!manager->context());
    QFile closed(control + "/closed"); REQUIRE(closed.open(QIODevice::WriteOnly)); closed.close();
    for (int i = 0; i < 150 && (!manager->context() || recorder.durationMs() <= duration + 200); ++i) pump(50);
    REQUIRE(manager->context() && recorder.durationMs() > duration + 200 && manager->pcmCursor(pcmId) > cursor);
    REQUIRE(call->isActive() && call->callId() == 42 && radio->isActive() && radio->groupId() == radioGroup);
    qInfo("PulseAudio progress: capture=%d -> %dms playback=%llu -> %llu frames", duration, recorder.durationMs(),
          (unsigned long long)cursor, (unsigned long long)manager->pcmCursor(pcmId));
    call->stop(); radio->stop(); recorder.stopRecording(); manager->stopPcm(pcmId);
    pump(900);
    REQUIRE(!manager->outputAvailable());
    QFile idleClosed(control + "/idle_closed"); REQUIRE(idleClosed.open(QIODevice::WriteOnly)); idleClosed.close();
    call_audio_destroy(&instance); radio_audio_destroy(&instance); radio_destroy_instance(&instance);
    uasync_destroy(instance.ua, 0); instance.ua = nullptr;
    manager->shutdown();
    REQUIRE(devices.empty());
    qInfo("real PulseAudio: idle stream removal and capture/playback recovery after server restart PASS");
}

/* Ручной стенд: настоящий I/O и voice workers, без сети и сохранения микрофонного PCM.
 * --latency capture_frames playback_frames seconds [call|radio|output] [log]; 0 означает backend default. */
static void measure_latency(SoundManager* manager, int seconds, const QString& kind) {
    REQUIRE(manager->context()->backend == ma_backend_pulseaudio);
    instance.ua = uasync_create(); REQUIRE(instance.ua);
    REQUIRE(radio_init_instance(&instance) == 0);
    REQUIRE(call_audio_init(&instance) == 0 && radio_audio_init(&instance) == 0);
    auto* call = CallAudioEngine::instance(); auto* radio = RadioAudioEngine::instance();
    if (kind == "call") REQUIRE(call->start(42) == 0);
    if (kind == "radio") REQUIRE(radio->start(radioGroup) == 0);
    if (kind == "output") REQUIRE(manager->attachStream(90004, [](float*, unsigned, int64_t, uint64_t) {}));
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "latency-probe: begin kind=%s seconds=%d capture_frames=%u playback_frames=%u",
               qPrintable(kind), seconds, probeCaptureFrames, probePlaybackFrames);
    pump(seconds * 1000);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "latency-probe: end kind=%s", qPrintable(kind));
    call->stop(); radio->stop();
    if (kind == "output") manager->detachStream(90004);
    call_audio_destroy(&instance); radio_audio_destroy(&instance); radio_destroy_instance(&instance);
    uasync_destroy(instance.ua, 0); instance.ua = nullptr;
    manager->shutdown(); REQUIRE(devices.empty());
}

/* Null backend выдаёт цифровую тишину; отсутствие PCM инъецируется независимо от уровня сигнала. */
static void microphone_watchdog(SoundManager* manager) {
    instance.ua = uasync_create(); REQUIRE(instance.ua);
    REQUIRE(radio_init_instance(&instance) == 0);
    REQUIRE(call_audio_init(&instance) == 0 && radio_audio_init(&instance) == 0);
    auto* call = CallAudioEngine::instance(); auto* radio = RadioAudioEngine::instance();
    int callErrors = 0, beats = 0;
    QObject::connect(call, &CallAudioEngine::captureErrorChanged, [&] { if (!call->captureError().isEmpty()) callErrors++; });
    QTimer heartbeat; heartbeat.setInterval(10); QObject::connect(&heartbeat, &QTimer::timeout, [&] { beats++; }); heartbeat.start();
    for (int fault : {1, 2, 3}) {
        microphoneFault = 0;
        REQUIRE(call->start(42) == 0 && radio->start(radioGroup) == 0);
        pump(1300); // Более секунды корректной тишины не вызывает ошибку и не усыпляет активный voice output.
        REQUIRE(call->captureError().isEmpty() && radio->captureError().isEmpty() && manager->outputAvailable());
        REQUIRE(radio->captureAvailable()); radio->talkBegin();
        int before = captureStarts, closed = captureCloses, previousBeats = beats;
        slowCaptureClose = true; microphoneFault = fault;
        pump(1400);
        REQUIRE(!call->captureError().isEmpty() && !radio->captureError().isEmpty());
        REQUIRE(call->isActive() && radio->isActive() && !radio->captureAvailable() && !radio->isTalking());
        REQUIRE(beats - previousBeats >= 80); // uninit 700мс выполняется вне GUI.
        radio->talkBegin(); radio->setHotkeyTalking(true); REQUIRE(!radio->isTalking());
        if (fault == 3) {
            QElapsedTimer elapsed; elapsed.start(); call->stop(); radio->stop();
            REQUIRE(elapsed.elapsed() < 300); // Stop не ждёт уже закрывающийся неисправный backend.
            REQUIRE(!call->released() || !radio->released());
        }
        pump(800); REQUIRE(captureCloses == closed + 1);
        slowCaptureClose = false; microphoneFault = 0; pump(1200);
        REQUIRE(captureStarts == before); // Самопроизвольный возврат PCM не перезапускает отключённый вход.
        call->stop(); radio->stop(); pump(50);
        REQUIRE(callErrors == fault);
    }
    // Первого callback нет вообще: те же ошибка и остановка, без повторных открытий.
    microphoneFault = 1;
    REQUIRE(call->start(43) == 0 && radio->start(faultRadioGroup) == 0);
    int before = captureStarts, closed = captureCloses;
    pump(1500);
    REQUIRE(!call->captureError().isEmpty() && !radio->captureError().isEmpty());
    REQUIRE(captureStarts == before && captureCloses == closed + 1);
    call->stop(); radio->stop(); pump(50);
    call_audio_destroy(&instance); radio_audio_destroy(&instance); radio_destroy_instance(&instance);
    uasync_destroy(instance.ua, 0); instance.ua = nullptr;
    manager->shutdown(); REQUIRE(devices.empty());
    qInfo("microphone watchdog: silence, no callbacks, null PCM, zero frames, no retry, nonblocking close, RX retained PASS");
}

/* Управляемое время проверяет длительные интервалы и предел без минут ожидания. */
static void buffer_tuning_policy() {
    AudioBufferTuning tuning;
    tuning.begin(0, 10, 3);
    REQUIRE(tuning.observe(500, 100) == AudioBufferTuning::Unchanged && !tuning.requestedMs);
    REQUIRE(tuning.observe(1500, 100) == AudioBufferTuning::Unchanged); // Одна пачка — один сбой.
    REQUIRE(tuning.observe(7000, 1) == AudioBufferTuning::Unchanged); // Старый единичный сбой уже забыт.
    REQUIRE(tuning.observe(7200, 1) == AudioBufferTuning::Increase && tuning.requestedMs == 15);
    tuning.begin(7300, 15, 3);
    REQUIRE(tuning.observe(7500, 100) == AudioBufferTuning::Unchanged);
    REQUIRE(tuning.observe(8500, 1) == AudioBufferTuning::Unchanged);
    REQUIRE(tuning.observe(8700, 1) == AudioBufferTuning::Unchanged && tuning.requestedMs == 15);
    REQUIRE(tuning.observe(12200, 0) == AudioBufferTuning::Unchanged); // Один лишь таймер не запускает reopen.
    REQUIRE(tuning.observe(12200, 1) == AudioBufferTuning::Increase && tuning.requestedMs == 20);
    int64_t now = 12200;
    for (unsigned expected : {25u, 30u, 33u}) {
        tuning.begin(now + 100, tuning.requestedMs, 3); now += 5000;
        REQUIRE(tuning.observe(now, 1) == AudioBufferTuning::Unchanged);
        REQUIRE(tuning.observe(now + 200, 1) == AudioBufferTuning::Increase && tuning.requestedMs == expected);
        REQUIRE(tuning.requestedMs * tuning.periods <= 100); now += 200;
    }
    tuning.begin(now + 100, 33, 3); now += 5000;
    REQUIRE(tuning.observe(now, 1) == AudioBufferTuning::Unchanged);
    REQUIRE(tuning.observe(now + 200, 1) == AudioBufferTuning::Limit && tuning.requestedMs == 33);
    tuning = {}; tuning.baseMs = 20; tuning.begin(0, 10, 3); // Backend может округлить исходный запрос вниз.
    REQUIRE(tuning.observe(1100, 1) == AudioBufferTuning::Unchanged);
    REQUIRE(tuning.observe(1300, 1) == AudioBufferTuning::Increase && tuning.requestedMs == 25);
    ma_context context{}; context.backend = ma_backend_pulseaudio;
    auto config = ma_device_config_init(ma_device_type_capture); config.periodSizeInMilliseconds = 20;
    AudioDevice::requestLowLatency(&context, config);
    REQUIRE(config.periodSizeInMilliseconds == 10 && !config.periodSizeInFrames);
}

/* Та же notification, что у WASAPI/ALSA/PA; устройства и Qt recovery настоящие, backend виртуальный. */
static void inject_capture_glitch() {
    std::lock_guard guard(deviceMutex);
    for (auto* device : devices) if (device->type == ma_device_type_capture) {
        ma_device_notification event{}; event.pDevice = device; event.type = ma_device_notification_type_capture_overrun;
        device->onNotification(&event);
    }
}

static void adaptive_buffers(SoundManager* manager) {
    buffer_tuning_policy();
    instance.ua = uasync_create(); REQUIRE(instance.ua);
    REQUIRE(radio_init_instance(&instance) == 0);
    REQUIRE(call_audio_init(&instance) == 0 && radio_audio_init(&instance) == 0);
    auto* call = CallAudioEngine::instance(); auto* radio = RadioAudioEngine::instance();
    ma_device_id secondId{}; secondId.nullbackend = 1;
    call->setCaptureDevice(QStringLiteral("Null/") + QByteArray(reinterpret_cast<const char*>(&secondId), sizeof(secondId)).toBase64());
    REQUIRE(call->start(70) == 0 && radio->start(firstBufferGroup) == 0);
    pump(1300);
    std::vector<unsigned> initial;
    for (auto* device : devices) if (device->type == ma_device_type_capture) initial.push_back(device->capture.internalPeriodSizeInFrames);
    std::sort(initial.begin(), initial.end()); REQUIRE(initial.size() == 2);
    int before = captureStarts;
    inject_capture_glitch(); pump(250); REQUIRE(captureStarts == before);
    inject_capture_glitch(); pump(600); REQUIRE(captureStarts == before + 2);
    std::vector<unsigned> grown;
    for (auto* device : devices) if (device->type == ma_device_type_capture) grown.push_back(device->capture.internalPeriodSizeInFrames);
    std::sort(grown.begin(), grown.end()); REQUIRE(grown.size() == 2);
    REQUIRE(grown[0] == initial[0] + 240 && grown[1] == initial[1] + 240);
    REQUIRE(call->captureError().isEmpty() && radio->captureError().isEmpty() && radio->captureAvailable());
    pump(4500); slowCaptureClose = true;
    inject_capture_glitch(); pump(250); inject_capture_glitch(); pump(250);
    QElapsedTimer elapsed; elapsed.start();
    AudioCapture incoming;
    REQUIRE(!incoming.open({}, AudioCapture::Role::Stream, 2, 75, [](int, int) { return true; }, [] {}, [](const auto&) {}));
    REQUIRE(!incoming.subscribed() && elapsed.elapsed() < 300);
    elapsed.restart(); call->stop(); radio->stop();
    REQUIRE(elapsed.elapsed() < 300); // Stop не ждёт выполняющееся закрытие для изменения буфера.
    pump(900); slowCaptureClose = false;
    REQUIRE(call->start(72) == 0 && radio->start(secondBufferGroup) == 0); pump(100);
    std::vector<unsigned> reset;
    for (auto* device : devices) if (device->type == ma_device_type_capture) reset.push_back(device->capture.internalPeriodSizeInFrames);
    std::sort(reset.begin(), reset.end()); REQUIRE(reset == initial);
    call->stop(); radio->stop(); pump(50);
    call_audio_destroy(&instance); radio_audio_destroy(&instance); radio_destroy_instance(&instance);
    uasync_destroy(instance.ua, 0); instance.ua = nullptr;
    manager->shutdown(); REQUIRE(devices.empty());
    qInfo("adaptive buffers: startup, isolated faults, cooldown, limit, actual reopen, async stop, new session baseline PASS");
}

static QMessageBox* captureDialog() {
    QMessageBox* found = nullptr;
    for (auto* widget : QApplication::topLevelWidgets()) if (auto* box = qobject_cast<QMessageBox*>(widget); box && box->isVisible()) {
        REQUIRE(!found);
        found = box;
    }
    return found;
}

static void chooseSystemCapture(QMessageBox* box) {
    for (auto* button : box->buttons()) if (box->buttonRole(button) == QMessageBox::ActionRole) { button->click(); return; }
    REQUIRE(false);
}

static void capture_choice(SoundManager* manager) {
    REQUIRE(!manager->directAlsa());
    manager->setDirectAlsa(true);
    AudioCapture stream, radio;
    int completions = 0;
    bool ready = false;
    auto open = [&](AudioCapture& capture, AudioCapture::Role role) {
        return capture.open({}, role, 1, 0, [](int, int) { return true; }, [] {}, [](const auto&) {}, false,
                            [&](bool result) { ++completions; ready = result; });
    };
    const auto inputs = manager->enumerateCaptureDevices();
    REQUIRE(!inputs.empty() && inputs.front().isDefault);
    const auto input = inputs.front().id;
    const int before = captureStarts;
    REQUIRE(!open(stream, AudioCapture::Role::Stream) && stream.awaitingDecision());
    REQUIRE(!open(radio, AudioCapture::Role::Radio) && radio.awaitingDecision());
    REQUIRE(captureDialog() && captureStarts == before && !manager->captureWarning(input).isEmpty());
    for (int i = 0; i < 3; ++i) { stream.recover(); radio.recover(); pump(20); }
    captureDialog()->defaultButton()->click();
    pump(20);
    REQUIRE(captureDialog() && completions == 0 && captureStarts == before);
    chooseSystemCapture(captureDialog());
    pump(20);
    REQUIRE(!captureDialog() && completions == 2 && ready && stream.running() && radio.running() && captureStarts == before + 1);
    REQUIRE(manager->directAlsa() && manager->captureWarning(input).contains("active for this session"));
    AudioCapture::retrySelectedDirect();
    const int fallbackRestored = before + 2;
    REQUIRE(!captureDialog() && completions == 2 && stream.running() && radio.running() && captureStarts == fallbackRestored);
    REQUIRE(manager->directAlsa() && manager->captureWarning(input).contains("active for this session"));
    stream.close(); radio.close();
    REQUIRE(!manager->captureWarning(input).contains("active for this session"));
    AudioCapture::retrySelectedDirect();
    REQUIRE(!captureDialog() && !manager->captureWarning(input).isEmpty() && captureStarts == fallbackRestored);
    REQUIRE(!open(stream, AudioCapture::Role::Stream) && captureDialog());
    captureDialog()->reject(); pump(20);
    REQUIRE(!captureDialog() && completions == 3 && !ready && !stream.running());
    stream.recover(); REQUIRE(!captureDialog() && captureStarts == fallbackRestored);
    stream.close();
    REQUIRE(!open(stream, AudioCapture::Role::Stream) && captureDialog());
    stream.close(); pump(20);
    REQUIRE(!captureDialog() && completions == 3);

    // Активные подписчики переживают смену профиля одной общей сессией, без повторного open от владельцев.
    manager->setDirectAlsa(false);
    REQUIRE(open(stream, AudioCapture::Role::Stream) && open(radio, AudioCapture::Role::Radio));
    const auto started = captureStarts, contexts = contextStarts;
    manager->setDirectAlsa(false);
    REQUIRE(captureStarts == started);
    manager->setDirectAlsa(true);
    REQUIRE(captureDialog() && stream.subscribed() && radio.subscribed() && !stream.running() && !radio.running());
    REQUIRE(!manager->captureWarning(input).isEmpty() && captureStarts == started);
    manager->setDirectAlsa(false); pump(20);
    REQUIRE(!captureDialog() && stream.running() && radio.running() && captureStarts == started + 1);
    REQUIRE(contextStarts == contexts && manager->captureWarning(input).isEmpty() && completions == 3);
    stream.close(); radio.close();
    manager->shutdown(); REQUIRE(devices.empty());
    qInfo("Linux capture choice: no silent fallback, one prompt per input, retry, session-only switch, cancellation PASS");
}

static void checkMixClock() {
    // В начале ALSA может принять пять квантов, пока производитель ещё не получил процессор.
    std::atomic<bool> hold{true};
    AlsaMixSource source(42, StreamMixBuffer::DefaultReserve, [&](float*, unsigned, const StreamMixTiming&) { hold.wait(true); });
    float silence[60]{};
    for (int i = 0; i < 5; ++i) {
        source.mix(silence, 30, {StreamMixOutput::Alsa, 30, 1, 100000 + 625 * i, 0, 0});
        const auto status = source.status();
        REQUIRE(status.reserve == 144 && !status.position && !status.missing && status.nextUs == 103125);
    }
    source.mix(silence, 30, {StreamMixOutput::Alsa, 30, 1, 103125, 0, 0});
    REQUIRE(source.status().missing == 30 && source.status().position == 30);
    hold = false;
    hold.notify_one();
    MixPcmQueue live(30, MixPcmQueue::Clock::Live, 0), file(30, MixPcmQueue::Clock::Local, 0);
    float input[120], mix[60];
    for (unsigned i = 0; i < 60; ++i) { input[2*i] = float(i); input[2*i+1] = -float(i); }
    for (auto* queue : {&live, &file}) {
        std::fill_n(mix, 60, 100.f);
        REQUIRE(queue->write(input, 20) == 20 && queue->mix(mix, 30) == 10);
        for (int i = 0; i < 30; ++i) {
            REQUIRE(mix[2*i] == 100 + (i < 20 ? i : 0));
            REQUIRE(mix[2*i+1] == 100 - (i < 20 ? i : 0));
        }
        const unsigned base = queue == &live ? 30 : 20;
        REQUIRE(queue->position() == base && queue->next() == 20);
        REQUIRE(queue->write(input + 40, 40) == base + 10);
        REQUIRE(queue->buffered() == 30 && !queue->writable());
        std::fill_n(mix, 60, 0.f);
        REQUIRE(queue->mix(mix, 30) == 0);
        for (unsigned i = 0; i < 30; ++i) REQUIRE(mix[2*i] == base + i && mix[2*i+1] == -float(base + i));
    }
}

static void alsa_handoff(SoundManager* manager) {
    checkMixClock();
    AudioCapture microphone, listener;
    int completed = 0;
    auto subscribe = [&](AudioCapture& capture, AudioCapture::Role role) {
        return capture.open({}, role, 1, 0, [](int, int) { return true; }, [] {}, [](const auto&) {}, false,
                            [&](bool ready) { REQUIRE(ready); ++completed; });
    };
    auto waitFor = [](auto condition, int timeout) {
        QElapsedTimer timer; timer.start();
        while (!condition() && timer.elapsed() < timeout) pump(10);
        REQUIRE(condition());
    };
    REQUIRE(subscribe(microphone, AudioCapture::Role::Recorder));
    REQUIRE(manager->attachStream(1, [](float*, unsigned, int64_t, uint64_t) {}));
    REQUIRE(manager->outputAvailable());
    const QString key = manager->resolveCaptureDevice({});
    // Монопольный выход совместим с уже работающим общим микрофоном. Не перезапускаем вход.
    const int originalStarts = captureStarts;
    manager->setLinuxAudioRouting({}, {}, true, false);
    waitFor([&] { return manager->exclusiveOutput(); }, 1800);
    const auto initial = manager->streamBuffer(1);
    REQUIRE(initial && initial->reserve == 144);
    REQUIRE(microphone.running() && !manager->directCapture() && !alsaInputAttempts && captureStarts == originalStarts);
    // Устройство null принимает готовый микс. Удерживаем левый канал внутри производителя.
    std::atomic<bool> blocked{true}, entered{false};
    std::atomic<unsigned> right{0}, both{0}, local{0};
    manager->addHardwareReference(&blocked, {}, [&](const int16_t* pcm, unsigned frames, int64_t, uint64_t, bool direct, AudioReferenceGap) {
        if (!direct || !pcm) return;
        for (unsigned i = 0; i < frames; ++i) {
            if (pcm[2*i+1] != 8192) continue;
            if (!pcm[2*i] && entered && blocked) ++right;
            if (pcm[2*i] == 4096) ++both;
            if (pcm[2*i] == 6144) ++local;
        }
    });
    REQUIRE(manager->attachStream(2, [&](float* out, unsigned count, int64_t, uint64_t) {
        entered = true;
        for (int i = 0; blocked && i < 3000; ++i) QThread::msleep(1);
        for (unsigned i = 0; i < count; ++i) out[2*i] = .125f;
    }));
    REQUIRE(manager->attachStream(3, [](float* out, unsigned count, int64_t, uint64_t) {
        for (unsigned i = 0; i < count; ++i) out[2*i+1] = .25f;
    }));
    waitFor([&] { return right >= 2400; }, 1200);
    const auto slow = manager->streamBuffer(2);
    if (slow) qInfo("ALSA stalled source: position=%llu next=%llu missing=%llu next_us=%lld",
                    (unsigned long long)slow->position, (unsigned long long)slow->next,
                    (unsigned long long)slow->missing, (long long)slow->nextUs);
    REQUIRE(slow && slow->missing >= 960 && slow->position > slow->next && slow->nextUs > 0);
    REQUIRE(manager->setStreamReserve(3, 2400));
    waitFor([&] { return manager->streamBuffer(3)->buffered > 1200; }, 600);
    REQUIRE(manager->setStreamReserve(3, StreamMixBuffer::DefaultReserve));
    blocked = false;
    waitFor([&] { return both >= 960 && manager->streamBuffer(3)->buffered <= 144; }, 1200);
    constexpr unsigned toneFrames = 5 * 48000;
    std::vector<int16_t> tone(toneFrames * 2);
    for (unsigned i = 0; i < toneFrames; ++i) tone[2*i] = 2048;
    manager->setVolume(1.f);
    const auto track = manager->playRawPcm(tone.data(), toneFrames, 48000, 2);
    REQUIRE(track);
    waitFor([&] { return local > 480; }, 800);
    manager->pausePcm(track);
    REQUIRE(!manager->isPcmPlaying(track) && manager->seekPcm(track, 9600));
    const auto played = local.load();
    manager->resumePcm(track);
    waitFor([&] { return local > played + 480; }, 800);
    manager->removeHardwareReference(&blocked);
    manager->detachStream(2); manager->detachStream(3);
    REQUIRE(!manager->streamBuffer(2));
    qInfo("ALSA mixer: isolated_frames=%u resumed_frames=%u local_frames=%u", right.load(), both.load(), local.load());
    manager->setDirectAlsa(false);
    REQUIRE(microphone.running() && !manager->exclusiveOutput() && captureStarts == originalStarts);
    // Уже запущенный узел должен вернуться в системный граф, затем в свою очередь после EBUSY.
    const auto systemAt = manager->pcmCursor(track);
    waitFor([&] { return manager->pcmCursor(track) > systemAt; }, 800);
    const int initialSystemStarts = playbackStarts;
    alsaInputResult = MA_BUSY; alsaOutputResult = -EBUSY;
    manager->setDirectAlsa(true);
    REQUIRE(microphone.awaitingDecision() && !microphone.running() && !manager->outputAvailable());
    REQUIRE(!subscribe(listener, AudioCapture::Role::Meter) && listener.awaitingDecision());
    waitFor([&] { return alsaInputAttempts >= 2 && alsaOutputAttempts >= 2; }, 1800);
    REQUIRE(!captureDialog() && completed == 0 && playbackStarts == initialSystemStarts &&
            manager->captureWarning(key).isEmpty() && manager->outputWarning().isEmpty());
    alsaInputResult = MA_SUCCESS; alsaOutputResult = 0;
    waitFor([&] { return microphone.running() && listener.running() && manager->exclusiveOutput() && completed == 1; }, 1800);
    REQUIRE(!microphone.awaitingDecision() && !listener.awaitingDecision() && playbackStarts == initialSystemStarts);
    const auto directAt = manager->pcmCursor(track);
    REQUIRE(directAt > systemAt);
    waitFor([&] { return manager->pcmCursor(track) > directAt; }, 800);
    manager->stopPcm(track);

    // Возврат в системный режим отменяет ожидающий повтор и сохраняет подписки.
    manager->setDirectAlsa(false);
    alsaInputResult = MA_BUSY; alsaOutputResult = -EBUSY;
    manager->setDirectAlsa(true);
    REQUIRE(microphone.awaitingDecision() && !manager->outputAvailable());
    manager->setDirectAlsa(false);
    const int inputAttempts = alsaInputAttempts, outputAttempts = alsaOutputAttempts;
    pump(650);
    REQUIRE(alsaInputAttempts == inputAttempts && alsaOutputAttempts == outputAttempts && completed == 1 && !captureDialog() &&
            microphone.running() && listener.running() && !microphone.awaitingDecision() &&
            manager->outputAvailable() && !manager->exclusiveOutput());

    // При постоянном EBUSY выход возвращается к системному, вход ждёт выбора пользователя.
    manager->setDirectAlsa(true);
    waitFor([&] { return captureDialog() && manager->outputAvailable() && !manager->outputWarning().isEmpty(); },
            AlsaHandoff::TimeoutMs + 1600);
    REQUIRE(!microphone.running() && !manager->exclusiveOutput() && manager->directAlsa());
    REQUIRE(manager->captureWarning(key).contains("busy") && manager->outputWarning().contains("busy"));
    chooseSystemCapture(captureDialog());
    REQUIRE(microphone.running() && listener.running() && completed == 1);
    microphone.close(); listener.close(); manager->detachStream(1); manager->shutdown();
    REQUIRE(devices.empty());
    qInfo("Linux ALSA handoff: ordered close, busy retry, shared capture resume, cancellation, timeout fallback PASS");
}

/* --alsa-handoff-hardware pulse-source [with-output]: выбранный микрофон и, опционально, тихий выход по умолчанию. */
static void alsa_handoff_hardware(SoundManager* manager, const QString& source, bool withOutput) {
    QString key;
    for (const auto& entry : manager->enumerateCaptureDevices()) {
        ma_device_id id{};
        if (manager->deviceId(entry.id, &id) && source == QString::fromUtf8(id.pulse)) { key = entry.id; break; }
    }
    REQUIRE(!key.isEmpty());
    manager->setDevices({}, key);
    AudioCapture microphone;
    std::atomic<unsigned> systemFrames{0}, directFrames{0}, outputFrames{0};
    std::atomic<bool> direct{false};
    REQUIRE(microphone.open(key, AudioCapture::Role::Recorder, 1, 0,
        [&](int, int) { direct = manager->directCapture(); return true; }, [] {},
        [&](const AudioCapture::Frame& frame) {
            if (!frame.pcm || frame.missing) return;
            if (direct) { REQUIRE(frame.frames && frame.captureEstimateUs > 0); directFrames += frame.frames; }
            else systemFrames += frame.frames;
        }));
    if (withOutput) REQUIRE(manager->attachStream(1, [&](float*, unsigned frames, int64_t, uint64_t) { outputFrames += frames; }));
    pump(400); // Дать PipeWire открыть PCM перед сменой режима.
    REQUIRE(microphone.running() && (!withOutput || (manager->outputAvailable() && outputFrames > 0)));
    QElapsedTimer wait; wait.start();
    manager->setDirectAlsa(true);
    const auto ready = [&] { return microphone.running() && (!withOutput || manager->exclusiveOutput()); };
    while (!ready() && !captureDialog() && wait.elapsed() < AlsaHandoff::TimeoutMs + 1600) pump(10);
    REQUIRE(ready() && !microphone.awaitingDecision() && !captureDialog());
    const auto handoffMs = wait.elapsed();
    const auto outputBefore = outputFrames.load();
    pump(300);
    REQUIRE(manager->captureWarning(key).isEmpty() && (!withOutput || (manager->outputWarning().isEmpty() && outputFrames > outputBefore)));
    if (withOutput) manager->detachStream(1);
    microphone.close(); manager->shutdown();
    REQUIRE(devices.empty() && systemFrames && directFrames);
    qInfo("Linux ALSA handoff: system_capture_frames=%u direct_capture_frames=%u direct_output_frames=%u elapsed_ms=%lld",
          systemFrames.load(), directFrames.load(), outputFrames.load() - outputBefore, (long long)handoffMs);
}

/* --capture-hardware direct|system|retry|fallback seconds: проверяем I/O, PCM не сохраняем. */
static void capture_hardware(SoundManager* manager, const QString& mode, int seconds) {
    const bool retry = mode == "retry", fallback = mode == "fallback", direct = mode == "direct" || retry;
    REQUIRE((direct || fallback || mode == "system") && seconds > 0 && seconds <= 60);
    manager->setDirectAlsa(direct || fallback);
    AudioDevice occupied;
    ma_context alsa{};
    if (retry || fallback) {
        auto* context = manager->context();
        auto config = ma_device_config_init(ma_device_type_capture);
        config.capture.format = ma_format_s16; config.capture.channels = 2; config.sampleRate = 48000;
        const ma_backend backend = ma_backend_alsa;
        ma_device_id raw{};
        if (retry) {
            REQUIRE(audio_alsa_capture_id(context, nullptr, &raw) == MA_SUCCESS);
            REQUIRE(ma_context_init(&backend, 1, nullptr, &alsa) == MA_SUCCESS);
            context = &alsa; config.capture.pDeviceID = &raw;
            config.periodSizeInFrames = 120; config.periods = 3; config.alsa.captureFrameQuantum = 60;
        }
        REQUIRE(occupied.init(context, config, "test-occupied-input", 1, [](const void*, void*, unsigned) {}) && occupied.start());
        pump(200);
    }
    AudioCapture capture;
    std::atomic<uint64_t> callbacks{0}, frames{0}, gaps{0};
    unsigned smallest = 0, largest = 0;
    bool resumed = false;
    const bool ready = capture.open({}, AudioCapture::Role::Meter, 1, 0, [](int channels, int) {
        return channels == 1;
    }, [] {}, [&](const AudioCapture::Frame& frame) {
        REQUIRE(frame.channels == 1 && frame.pcm && frame.frames && !frame.missing);
        if (direct) REQUIRE(frame.captureEstimateUs > 0);
        if (!smallest || frame.frames < smallest) smallest = frame.frames;
        if (frame.frames > largest) largest = frame.frames;
        ++callbacks; frames += frame.frames;
        if (frame.gapBefore || frame.lostBefore) ++gaps;
    }, false, [&](bool result) { resumed = result; });
    if (retry || fallback) {
        REQUIRE(!ready && capture.awaitingDecision() && captureDialog());
        if (retry) {
            occupied.close();
            ma_context_uninit(&alsa);
            captureDialog()->defaultButton()->click();
        } else chooseSystemCapture(captureDialog());
        pump(20);
        REQUIRE(resumed && capture.running() && !captureDialog() && manager->directAlsa());
    } else REQUIRE(ready);
    QTimer recovery;
    QObject::connect(&recovery, &QTimer::timeout, [&] { capture.recover(); });
    recovery.start(200);
    pump(seconds * 1000);
    const auto path = AudioCapture::captureInfo();
    if (direct && path.pollFrames) {
        qInfo("ALSA DMA capture ring=%u period=%u poll=%u rate=%u last=%d pre_read_frames=%d..%d jitter_ms=%.3f",
              path.ring, path.period, path.pollFrames, path.rate, path.queued, path.jitter.low, path.jitter.high,
              path.jitter.spread()*1000./path.rate);
        REQUIRE(path.jitter.valid() && unsigned(path.jitter.high) <= path.ring && path.queued >= 0);
    } else REQUIRE(!path.jitter.valid());
    capture.close();
    occupied.close();
    qInfo("Linux capture hardware: mode=%s callbacks=%llu frames=%llu gaps=%llu seconds=%d smallest=%u largest=%u", qPrintable(mode),
          (unsigned long long)callbacks.load(), (unsigned long long)frames.load(), (unsigned long long)gaps.load(), seconds, smallest, largest);
    REQUIRE(frames >= uint64_t(seconds) * 47000 && !gaps);
    manager->shutdown(); REQUIRE(devices.empty());
}

#ifdef UTUN_PIPEWIRE_CAPTURE
int acousticEstimatorTest();
int acousticLatency(SoundManager* manager, const QString& source, double selectedMs, const QString& mode,
                    unsigned seconds, unsigned quantum, unsigned inputRate, int pauseUs);

/* --pipewire-queue source [with-output [seconds]]: общий вход превью и эфира. Задерживаем сырого подписчика на 10 мс.
 * Проверяем догоняющее чтение и метки исходных порций. Только по явному запуску, без записи PCM. */
static void pipewire_queue(SoundManager* manager, const QString& source, bool withOutput, unsigned seconds) {
    QString key;
    for (const auto& entry : manager->enumerateCaptureDevices()) {
        ma_device_id id{};
        if (manager->deviceId(entry.id, &id) && source == QString::fromUtf8(id.pulse)) { key = entry.id; break; }
    }
    REQUIRE(!key.isEmpty());
    manager->setDirectAlsa(false);
    manager->setDevices({}, key);
    AudioCapture preview, stream, meter;
    std::atomic<unsigned> previewFrames{0}, streamFrames{0};
    auto ready = [](int channels, int native) { return channels == 2 && native > 0; };
    preview.open(key, AudioCapture::Role::StreamPreview, 2, 0, ready, [] {},
                 [&](const AudioCapture::Frame& frame) { previewFrames += frame.frames; }, true);
    for (int i = 0; i < 150 && !previewFrames; ++i) pump(10);
    REQUIRE(preview.running() && previewFrames);
    REQUIRE(stream.open(key, AudioCapture::Role::Stream, 2, 1, ready, [] {},
                        [&](const AudioCapture::Frame& frame) { streamFrames += frame.frames; }, true, {}, {}, &preview));
    REQUIRE(!preview.subscribed());
    unsigned calls = 0, frames = 0, gaps = 0, delayed = 0;
    int64_t previous = 0, pauseAt = 0;
    REQUIRE(meter.open(key, AudioCapture::Role::Meter, 2, 2, ready, [] {}, [&](const AudioCapture::Frame& frame) {
        REQUIRE(frame.pcm && frame.frames && frame.measured && frame.timeUs > previous);
        previous = frame.timeUs;
        if (frame.gapBefore || frame.missing) ++gaps;
        frames += frame.frames;
        if (++calls == 100) {
            pauseAt = frame.timeUs;
            QThread::msleep(10);
        } else if (pauseAt && frame.timeUs < pauseAt + 10000) delayed += frame.frames;
    }));
    pump(400);
    QElapsedTimer handoff;
    handoff.start();
    manager->setLinuxAudioRouting({}, key, true, false);
    std::atomic<unsigned> playback{0}, accepted{0}, xruns{0};
    if (withOutput) manager->addHardwareReference(&accepted, {},
        [&](const int16_t*, unsigned n, int64_t, uint64_t, bool direct, AudioReferenceGap gap) {
            if (direct) accepted += n;
            if (gap == AudioReferenceGap::AlsaUnderrun) ++xruns;
        });
    if (withOutput) REQUIRE(manager->attachStream(1, [&](float* pcm, unsigned n, int64_t, uint64_t) {
        std::fill_n(pcm, n * 2, 0.f);
        playback += n;
    }));
    // Монитор AEC может удерживать PCM до истечения системного тайм-аута приостановки.
    while (withOutput && !accepted && handoff.elapsed() < AlsaHandoff::TimeoutMs + 1600) pump(10);
    const auto handoffMs = handoff.elapsed();
    pump(seconds * 1000);
    REQUIRE(stream.running() && meter.running() && streamFrames);
    uint64_t missing = 0;
    if (withOutput) {
        manager->removeHardwareReference(&accepted);
        const auto queue = manager->streamBuffer(1);
        REQUIRE(queue && queue->reserve == StreamMixBuffer::DefaultReserve);
        missing = queue->missing;
        qInfo("PipeWire shared input with ALSA output: handoff_ms=%lld generated=%u accepted=%u xruns=%u exclusive=%d reserve=%u missing=%llu",
              (long long)handoffMs, playback.load(), accepted.load(), xruns.load(), int(manager->exclusiveOutput()),
              queue->reserve, (unsigned long long)missing);
        REQUIRE(manager->exclusiveOutput() && playback && accepted >= seconds * 47000 && !manager->directCapture());
        manager->detachStream(1);
    }
    meter.close(); stream.close();
    qInfo("PipeWire shared input: calls=%u frames=%u received_after_pause=%u gaps=%u preview=%u stream=%u",
          calls, frames, delayed, gaps, previewFrames.load(), streamFrames.load());
    REQUIRE(frames >= 65000 && delayed && !gaps && !xruns && !missing);
    manager->shutdown();
    REQUIRE(devices.empty());
}
#endif

static void checkAcousticSession(SoundManager* manager) {
    REQUIRE(manager->context()->backend == ma_backend_null);
    {
        auto test = std::make_unique<AcousticLatencyTest>();
        REQUIRE(!test->start("missing-output", {}, 0).isEmpty());
    }
    // Отмена во время открытия и новый запуск. Виртуальный вход не слышит маркеры.
    alsaHandoffTest = true; // Прямые ALSA input/output тоже только через null.
    for (int mode : {-1, 0, 1, 2}) {
        auto test = std::make_unique<AcousticLatencyTest>();
        REQUIRE(test->start({}, {}, std::max(mode, 0)).isEmpty());
        if (mode < 0) continue;
        while (test->elapsed() < 4200 && test->stats().missed + test->stats().broken < 3) {
            pump(40);
            REQUIRE(test->updateMeasurements().isEmpty());
        }
        const auto& s = test->stats();
        qInfo("acoustic: null mode=%d in=%llu out=%llu missed=%llu broken=%llu", mode, qulonglong(s.captured), qulonglong(s.rendered),
              qulonglong(s.missed), qulonglong(s.broken));
        REQUIRE(test->running() && s.last < 0 && !s.detected && s.missed + s.broken >= 3);
        REQUIRE(alsaInputAttempts == int(mode == 2) && alsaOutputAttempts == mode);
        REQUIRE(!manager->directAlsa() && !manager->directCapture());
    }
    REQUIRE(!manager->outputAvailable() && devices.empty() && !AudioCapture::busyForLatencyTest());
    manager->shutdown();
}

int main(int argc, char** argv) {
    const bool acoustic = argc >= 2 && std::strcmp(argv[1], "--acoustic-latency") == 0;
    const bool stability = argc >= 2 && std::strcmp(argv[1], "--io-stability") == 0;
    const bool estimator = argc >= 2 && std::strcmp(argv[1], "--acoustic-selftest") == 0;
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (estimator) return acousticEstimatorTest();
    double reserveMs = 0;
    int pauseUs = -1;
    unsigned acousticSeconds = 0, inputQuantum = 0, inputRate = 48000;
    QString source, acousticMode;
    if (stability) {
        bool ok = false;
        if (argc == 5 || argc == 6) {
            source = QString::fromLocal8Bit(argv[2]);
            acousticMode = QString::fromLocal8Bit(argv[3]);
            acousticSeconds = QString::fromLocal8Bit(argv[4]).toUInt(&ok);
            if (ok) pauseUs = argc == 6 ? QString::fromLocal8Bit(argv[5]).toInt(&ok) : 0;
        }
        if (!ok || source.isEmpty() || (acousticMode != "io" && acousticMode != "io-dma") ||
            acousticSeconds < 5 || acousticSeconds > 3600 || pauseUs < 0 || pauseUs > 50000) {
            qCritical("usage: --io-stability <source> <io|io-dma> <seconds 5..3600> [pause_us 0..50000]");
            return 2;
        }
        reserveMs = StreamMixBuffer::DefaultReserve / 48.;
    } else if (acoustic) {
        bool ok = false;
        if (argc >= 5 && argc <= 8) {
            source = QString::fromLocal8Bit(argv[2]);
            acousticMode = QString::fromLocal8Bit(argv[4]);
            const QString reserve = QString::fromLocal8Bit(argv[3]);
            reserveMs = acousticMode.startsWith("io") ? reserve.toDouble(&ok) : reserve.toUInt(&ok);
            if (argc >= 6) {
                acousticSeconds = QString::fromLocal8Bit(argv[5]).toUInt();
                ok = ok && acousticSeconds >= 5 && acousticSeconds <= 120;
            }
            if (argc >= 7) {
                inputQuantum = QString::fromLocal8Bit(argv[6]).toUInt();
                ok = ok && acousticMode == "io-dma" && inputQuantum >= 4 && inputQuantum <= 120;
            }
            if (argc == 8) {
                inputRate = QString::fromLocal8Bit(argv[7]).toUInt();
                ok = ok && (inputRate == 48000 || inputRate == 96000 || inputRate == 192000);
            }
        }
        const bool validMode = acousticMode == "io" || acousticMode == "io-alsa" || acousticMode == "io-readi" || acousticMode == "io-dma" ||
                               acousticMode == "linear" || acousticMode == "postfilter" || acousticMode == "raw";
        if (!ok || !(reserveMs >= 0 && reserveMs <= 80) || source.isEmpty() || !validMode) {
            qCritical("usage: --acoustic-latency <source> <reserve ms 0..80> <io|io-alsa|io-readi|io-dma|linear|postfilter|raw> "
                      "[seconds 5..120 [io-dma quantum 4..120 [capture Hz 48000|96000|192000]]]");
            return 2;
        }
    }
#else
    if (acoustic || stability || estimator) { qCritical("Acoustic test requires PipeWire capture"); return 2; }
#endif
    const bool choice = argc == 2 && std::strcmp(argv[1], "--capture-choice") == 0;
    alsaHandoffTest = argc == 2 && std::strcmp(argv[1], "--alsa-handoff") == 0;
    const bool hardwareHandoff = (argc == 3 || argc == 4) && std::strcmp(argv[1], "--alsa-handoff-hardware") == 0;
    const bool pipeWire = argc >= 3 && argc <= 5 && std::strcmp(argv[1], "--pipewire-queue") == 0;
    hardwareCapture = acoustic || stability || pipeWire || hardwareHandoff || (argc == 4 && std::strcmp(argv[1], "--capture-hardware") == 0);
    std::unique_ptr<QCoreApplication> app(choice || hardwareCapture || alsaHandoffTest ?
        static_cast<QCoreApplication*>(new QApplication(argc, argv)) : new QCoreApplication(argc, argv));
    latencyProbe = argc >= 2 && std::strcmp(argv[1], "--latency") == 0;
    int seconds = 0;
    QString kind = argc >= 6 ? QString::fromLocal8Bit(argv[5]) : "call";
    if (latencyProbe) {
        REQUIRE(argc >= 5 && argc <= 7);
        bool captureOk, playbackOk, durationOk;
        probeCaptureFrames = QString::fromLocal8Bit(argv[2]).toUInt(&captureOk);
        probePlaybackFrames = QString::fromLocal8Bit(argv[3]).toUInt(&playbackOk);
        seconds = QString::fromLocal8Bit(argv[4]).toInt(&durationOk);
        REQUIRE(captureOk && playbackOk && durationOk && seconds > 0 && seconds <= 3600);
        REQUIRE(probeCaptureFrames <= 4800 && probePlaybackFrames <= 4800);
        REQUIRE(kind == "call" || kind == "radio" || kind == "output");
    }
    pulseIntegration = hardwareCapture || latencyProbe || (argc == 3 && std::strcmp(argv[1], "--pulse-integration") == 0);
    debug_config_init(); debug_set_level(pulseIntegration || alsaHandoffTest ? DEBUG_LEVEL_INFO : DEBUG_LEVEL_WARN);
    if (pipeWire || acoustic || stability) debug_set_category_level(DEBUG_CATEGORY_CALL, DEBUG_LEVEL_DEBUG);
    if (latencyProbe) {
        debug_set_category_level(DEBUG_CATEGORY_CALL, DEBUG_LEVEL_TRACE);
        debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_DEBUG);
        if (argc == 7) { debug_enable_file_output(argv[6], 1); REQUIRE(g_debug_config.file_output); }
    }
    auto* manager = SoundManager::instance();
    REQUIRE(manager->init() && manager->context() && !manager->outputAvailable());
    if (argc == 2 && std::strcmp(argv[1], "--acoustic-session") == 0) { checkAcousticSession(manager); return 0; }
    pump(700);
    REQUIRE(!manager->outputAvailable());
    if (choice) { capture_choice(manager); return 0; }
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (acoustic || stability) {
        const int result = acousticLatency(manager, source, reserveMs, acousticMode, acousticSeconds, inputQuantum, inputRate, pauseUs);
        manager->shutdown();
        REQUIRE(devices.empty());
        return result;
    }
#endif
    if (alsaHandoffTest) { alsa_handoff(manager); return 0; }
    if (pipeWire) {
#ifdef UTUN_PIPEWIRE_CAPTURE
        REQUIRE(argc == 3 || std::strcmp(argv[3], "with-output") == 0);
        const unsigned seconds = argc == 5 ? QString::fromLocal8Bit(argv[4]).toUInt() : 1;
        REQUIRE(seconds && seconds <= 120);
        pipewire_queue(manager, QString::fromLocal8Bit(argv[2]), argc >= 4, seconds);
        return 0;
#else
        qFatal("PipeWire capture is unavailable in this build");
#endif
    }
    if (hardwareHandoff) {
        REQUIRE(argc == 3 || std::strcmp(argv[3], "with-output") == 0);
        alsa_handoff_hardware(manager, QString::fromLocal8Bit(argv[2]), argc == 4);
        return 0;
    }
    if (hardwareCapture) { capture_hardware(manager, QString::fromLocal8Bit(argv[2]), std::atoi(argv[3])); return 0; }
    if (argc == 2 && std::strcmp(argv[1], "--microphone-watchdog") == 0) { microphone_watchdog(manager); return 0; }
    if (argc == 2 && std::strcmp(argv[1], "--buffer-tuning") == 0) { adaptive_buffers(manager); return 0; }
    if (latencyProbe) { measure_latency(manager, seconds, kind); return 0; }
    if (pulseIntegration) { pulse_recovery(manager, QString::fromLocal8Bit(argv[2])); return 0; }
    output_idle(manager);
    ma_device_id id{};
    auto outputs = manager->enumeratePlaybackDevices();
    REQUIRE(!outputs.empty() && SoundManager::deviceId(outputs.front().id, &id));
    REQUIRE(!SoundManager::deviceId(outputs.front().id + '!', &id));
    shared_capture(manager);
    {
        AudioDevice device;
        auto config = ma_device_config_init(ma_device_type_capture);
        config.capture.format = ma_format_s16; config.capture.channels = 1; config.sampleRate = 48000;
        REQUIRE(device.init(manager->context(), config, "test-partial-start", 0, [](const void*, void*, unsigned int) {}));
        int count = live[manager->context()];
        failStart = true;
        REQUIRE(!device.start() && !device.initialized());
        REQUIRE(live[manager->context()] == count - 1);
        failDevice = true;
        REQUIRE(!device.init(manager->context(), config, "test-init-failure", 0, [](const void*, void*, unsigned int) {}));
        REQUIRE(!device.initialized() && live[manager->context()] == count - 1);
    }
    {
        AudioRecorder first, second;
        first.init(); second.init();
        first.configureNoiseSuppression(false, -20); // Первый — прямой проход, второй — NS по умолчанию.
        auto inputs = manager->enumerateCaptureDevices();
        REQUIRE(!inputs.empty());
        first.setCaptureDevice(inputs.front().id);
        int previous = captureStarts;
        failStart = true;
        first.startRecording(); second.startRecording();
        REQUIRE(captureStarts == previous + 2); // После отказа оба рекордера получают PCM из одного нового входа.
        pump(60);
        first.stopRecording(); second.stopRecording();
        attachment_send_req a{}, b{};
        REQUIRE(first.takeRecording(&a) && second.takeRecording(&b));
        REQUIRE(a.pcm_count >= 1200 && b.pcm_count >= 1200);
        REQUIRE(a.pcm[0] == 1000 && b.pcm[0] > -100 && b.pcm[0] < 100);
        REQUIRE(int(a.pcm_count * 1000 / 48000) == first.durationMs());
        REQUIRE(b.pcm_count >= 2160 && int((b.pcm_count - 960) * 1000 / 48000) == second.durationMs());
        a.pcm_release(a.pcm_owner); b.pcm_release(b.pcm_owner);
        second.configureNoiseSuppression(false, -30);
        second.startRecording(); pump(60); second.stopRecording();
        attachment_send_req bypass{}; REQUIRE(second.takeRecording(&bypass));
        REQUIRE(bypass.pcm_count >= 1200 && bypass.pcm[0] == 1000);
        REQUIRE(int(bypass.pcm_count * 1000 / 48000) == second.durationMs());
        bypass.pcm_release(bypass.pcm_owner);
    }
    {
        AudioRecorder meter; meter.init(); meter.startRecording(true); pump(60); meter.stopRecording();
        attachment_send_req request{};
        REQUIRE(meter.durationMs() > 0 && !meter.takeRecording(&request));
        REQUIRE(!request.pcm && !request.pcm_owner && !request.compressor);
    }
    instance.ua = uasync_create(); REQUIRE(instance.ua);
    REQUIRE(radio_init_instance(&instance) == 0);
    REQUIRE(call_audio_init(&instance) == 0 && radio_audio_init(&instance) == 0);
    auto* call = CallAudioEngine::instance(); auto* radio = RadioAudioEngine::instance();
    radio_output_idle(manager, radio);
    REQUIRE(call->start(42) == 0);
    pump(60);
    ma_device* playback = nullptr;
    for (auto* device : devices)
        if (device->type == ma_device_type_playback && device->playback.format == ma_format_f32 && device->playback.channels == 2)
            playback = device;
    REQUIRE(playback);
    int previousCapture = captureStarts, previousPlayback = playbackStarts;
    REQUIRE(ma_device_stop(playback) == MA_SUCCESS);
    pump(800);
    REQUIRE(captureStarts == previousCapture && playbackStarts > previousPlayback);
    REQUIRE(call->callId() == 42 && call->isActive());
    REQUIRE(radio->start(radioGroup) == 0);
    AudioRecorder recorder; recorder.init(); recorder.startRecording();
    std::vector<int16_t> notification(48000 * 10, 1000);
    auto pcmId = manager->playRawPcm(notification.data(), (int)notification.size(), 48000, 1);
    pump(60);
    auto cursor = manager->pcmCursor(pcmId);
    REQUIRE(cursor > 0);
    int previousContext = contextStarts;
    failContext = true; failContexts = 2;
    pump(1800);
    REQUIRE(contextStarts >= previousContext + 3 && manager->context());
    REQUIRE(call->callId() == 42 && radio->groupId() == radioGroup && recorder.isRecording());
    REQUIRE(manager->pcmCursor(pcmId) > cursor && manager->isPcmPlaying(pcmId));
    call->stop(); radio->stop(); recorder.stopRecording();
    int previousStarts = starts;
    pump(600);
    REQUIRE(starts == previousStarts); // Отложенное recovery не воскрешает остановленную сессию.
    REQUIRE(call->start(43) == 0);
    call->beginEnd(43);
    REQUIRE(call->start(43) == 0);
    pump(600);
    REQUIRE(call->isActive() && call->callId() == 43); // Старый end timer не закрывает новое поколение того же call ID.
    call->stop();
    failContext = true; failContexts = 1;
    recorder.startRecording();
    pump(220);
    REQUIRE(!manager->context());
    recorder.stopRecording();
    previousCapture = captureStarts;
    pump(1000);
    REQUIRE(manager->context() && captureStarts == previousCapture);

    // Частота источника и управление сессией независимы от соседнего проигрывателя.
    std::vector<int16_t> pcm24(24000 * 2, 2000), pcm48(48000 * 2, -1000);
    auto player24 = manager->playRawPcm(pcm24.data(), 48000, 24000, 1);
    auto player48 = manager->playRawPcm(pcm48.data(), 96000, 48000, 1);
    REQUIRE(player24 && player48 && player24 != player48);
    pump(150);
    uint64_t cursor24 = manager->pcmCursor(player24), cursor48 = manager->pcmCursor(player48);
    REQUIRE(cursor24 > 1000 && cursor24 < 6000 && cursor48 > cursor24 * 1.8 && cursor48 < cursor24 * 2.2);
    manager->pausePcm(player24);
    cursor24 = manager->pcmCursor(player24);
    pump(80);
    uint64_t pausedAfter = manager->pcmCursor(player24), neighbourAfter = manager->pcmCursor(player48);
    qInfo("PCM pause: paused=%llu->%llu neighbour=%llu->%llu", (unsigned long long)cursor24, (unsigned long long)pausedAfter,
          (unsigned long long)cursor48, (unsigned long long)neighbourAfter);
    REQUIRE(pausedAfter == cursor24 && neighbourAfter > cursor48);
    REQUIRE(manager->seekPcm(player24, 12000));
    REQUIRE(manager->pcmCursor(player24) == 12000 && !manager->isPcmPlaying(player24));
    manager->resumePcm(player24);
    // Пауза синхронизируется с уже начатым чтением графа, сосед продолжает играть.
    for (int i = 0; i < 50; ++i) {
        pump(1);
        manager->pausePcm(player24);
        uint64_t paused = manager->pcmCursor(player24);
        pump(1);
        REQUIRE(manager->pcmCursor(player24) == paused);
        manager->resumePcm(player24);
    }
    manager->stopPcm(player48);
    pump(60);
    REQUIRE(manager->pcmCursor(player24) > 12000 && manager->pcmCursor(player48) == 0);
    manager->stopPcm(player24);

    // Предел TX действует до помещения задачи в uasync; старое поколение не отправляется после stop/start.
    uasync_poll(instance.ua, 0);
    REQUIRE(call_audio_start(99) == 0);
    int16_t silence[960]{};
    for (int i = 0; i < 100; ++i) call_audio_feed_pcm(99, silence, 960, INT64_MIN);
    int pending = 0;
    for (auto* task = instance.ua->posted_tasks_head; task; task = task->next) ++pending;
    REQUIRE(pending == 8);
    call_audio_stop();
    REQUIRE(call_audio_start(100) == 0);
    for (int i = 0; i < 100; ++i) call_audio_feed_pcm(100, silence, 960, INT64_MIN);
    pending = 0;
    for (auto* task = instance.ua->posted_tasks_head; task; task = task->next) ++pending;
    REQUIRE(pending == 8); // Новый звонок также учитывает ещё не освобождённые задачи старого.
    call_audio_stop();
    uasync_poll(instance.ua, 0);
    REQUIRE(!instance.ua->posted_tasks_head);
    REQUIRE(radio_audio_start(8, 1) == 0);
    radio_audio_talk_begin(8); radio_audio_talk_end(8); radio_audio_stop();
    REQUIRE(instance.ua->posted_tasks_head);
    // Завершение ядра освобождает ещё не выполненные PTT-задачи вместе с аргументами.
    call_audio_destroy(&instance); radio_audio_destroy(&instance); radio_destroy_instance(&instance);
    uasync_destroy(instance.ua, 0); instance.ua = nullptr;
    manager->shutdown();
    REQUIRE(devices.empty());
    qInfo("audio recovery: partial start, independent streams, two recorders, context restart, cancellation, bounded TX PASS");
    return 0;
}

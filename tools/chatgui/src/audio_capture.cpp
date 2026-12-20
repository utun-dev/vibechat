#include "audio_capture.h"
#include "audio_device.h"
#include "mic_capture_dsp.h"
#include "voice_dsp/mic_processor.h"
#include "sound_manager.h"
#include "debug_config.h"
#include "audio_compressor.h"
#include "stream/stream_media.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <QTimer>
#include <utility>
#include <vector>
#ifdef __linux__
#include <cerrno>
#include <sched.h>
#include "audio_realtime_linux.h"
#include <QApplication>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
// Только GUI: выбранный источник ALSA либо системный PulseAudio/PipeWire.
extern "C" uint64_t audio_pulse_shared_capture_route(ma_context* context, const ma_device_id* input, const ma_device_id* output,
                                                    const ma_device_id* directInput);
extern "C" int audio_linux_system_capture_available(const ma_context* context);
#endif
#ifdef _WIN32
#include "platform_compat.h"
#include <objbase.h>
#include "../transport/wavert_audio.h"
#include "../transport/wavert_clock.h"
#endif

static bool processedRole(AudioCapture::Role role) {
    return role == AudioCapture::Role::Call || role == AudioCapture::Role::Radio || role == AudioCapture::Role::Stream ||
           role == AudioCapture::Role::StreamPreview || role == AudioCapture::Role::Compressor;
}

static const char* roleName(AudioCapture::Role role) {
    const char* const names[] = {"stream", "radio", "call", "recorder", "meter", "stream-preview", "latency", "compressor"};
    return names[static_cast<unsigned>(role)];
}

struct AudioCapture::Session : std::enable_shared_from_this<Session> {
    struct Slot {
        AudioCapture* client = nullptr; // Только GUI.
        std::atomic<AudioCapture*> active{nullptr};
        std::atomic<unsigned> readers{0};
        int64_t resumeAfter = 0; // При смене пути исключаем старый PCM, ещё находящийся в DSP.
        bool waitingDecision = false; // Подписчик, чей open ждёт результата отложенного захвата.
    };
    AudioDevice device;
    std::thread opening; // Только для первого открытия микрофона эфира. До join устройством владеет этот поток.
#ifdef MA_HAS_PULSEAUDIO
    std::unique_ptr<ma_context> pulse; // Контекст фонового открытия живёт до закрытия устройства, включая передачу превью в эфир.
#endif
    std::atomic<bool> acceptPcm{true}; // Драйвер может вызвать callback ещё до старта DSP в GUI.
    MicCaptureDsp microphone;
    MicLoopback loopback;
    bool micStarted = false, refSubscribed = false;
#ifdef _WIN32
    WaveRtCapturePeriod wavePeriod;
#endif
    bool referenceOutputAvailable = false, referenceExclusive = false;
    std::atomic<bool> useAppReference{false};
    QString refRoute;
    qint64 nextReferenceCheck = 0;
#if defined(__linux__) || defined(_WIN32)
    QMetaObject::Connection outputRetry, beforeModeChange, afterModeChange;
#endif
#ifdef __linux__
    ma_context alsa{};
    ma_device_id directInput{}; // Фактический hw PCM при открытом прямом захвате.
    bool alsaReady = false;
    bool direct = false;
    bool cancelled = false, opened = false;
    bool directRetryPending = false; // Ручная попытка ждёт окончания асинхронного закрытия.
    AlsaHandoff alsaHandoff;
    QString failure, inputLabel;
    QPointer<QMessageBox> dialog;
    bool modeChanging = false, finishModeDecision = false;
#endif
    QString key;
    static constexpr unsigned roleSlots = static_cast<unsigned>(Role::Count);
    std::array<Slot, roleSlots + 2> consumers; // Дополнительные слоты рекордеров и тестов того же входа.
    bool streamProfile = false, ultraProfile = false, reopen = false, retiring = false;
    int requestedChannels = 1, channels = 1;
    uint64_t tag = 0;
    QElapsedTimer clock;
    qint64 prepareAt = 0;

    static auto& registry() {
        static std::vector<std::weak_ptr<Session>> sessions; // Только GUI; владение у подписчиков.
        return sessions;
    }

    explicit Session(QString input, std::optional<bool> testDirect) : key(std::move(input)) {
#ifdef __linux__
        const auto* sound = SoundManager::instance();
        direct = testDirect.value_or(sound->directCapture());
        if (direct && !testDirect) alsaHandoff.begin(sound->linuxDirectSwitchAt());
#else
        (void)testDirect;
#endif
        clock.start();
    }
    ~Session() {
#if defined(__linux__) || defined(_WIN32)
        QObject::disconnect(outputRetry);
        QObject::disconnect(beforeModeChange); QObject::disconnect(afterModeChange);
#endif
        stop();
#ifdef __linux__
        if (alsaReady) ma_context_uninit(&alsa);
#endif
    }

    void deactivate(Slot& slot) {
        slot.active.store(nullptr);
        // seq_cst: callback либо увидит nullptr, либо завершится до освобождения клиента.
        while (slot.readers.load()) std::this_thread::yield();
    }

    void updateStreamPath(Callback* replacement = nullptr) {
        auto& slot = consumers[static_cast<unsigned>(Role::Stream)];
        auto* client = slot.client;
        if (!client) return;
        const bool chunks = ultraProfile && (replacement ? bool(*replacement) : bool(client->m_monitor)) && !MicCaptureDsp::stagesEnabled();
        const bool change = chunks != client->m_chunks;
        if (!change && !replacement) return;
        // Смена производителя только из GUI. Ни аппаратный поток, ни DSP не ждут друг друга.
        const bool active = slot.active.load() != nullptr;
        if (active) deactivate(slot);
        if (replacement) client->m_monitor = std::move(*replacement);
        client->m_chunks = chunks;
        if (change) {
            using namespace std::chrono;
            slot.resumeAfter = active ? duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() : 0;
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: stream delivery=%s filters=%d monitor=%d active=%d",
                       chunks ? "capture-chunks" : "dsp-480", MicCaptureDsp::stagesEnabled(), bool(client->m_monitor), active);
        }
        if (active) slot.active.store(client);
    }

    void detach(Slot& slot) {
        deactivate(slot);
        slot.resumeAfter = 0;
        slot.client->m_chunks = false;
        if (slot.client->m_prepared) {
            slot.client->m_prepared = false;
            refreshBandMeter();
            slot.client->m_stopped();
        }
    }
    void disconnectReference() {
        useAppReference = false;
        if (refSubscribed) { SoundManager::instance()->removeHardwareReference(this); refSubscribed = false; }
        loopback.close();
        nextReferenceCheck = 0;
    }
    void pauseReference() {
        if (micStarted) microphone.setExclusiveReference(referenceExclusive, MicCaptureDsp::ReferenceChange::Pause);
        microphone.setReferenceExpected(false);
        disconnectReference();
    }
    void stopProcessing(bool retainEcho = false) {
        disconnectReference();
        microphone.stop(retainEcho && !key.isEmpty() && !refRoute.isEmpty());
        micStarted = false;
    }
    void stop(bool retainEcho = false) {
        if (opening.joinable()) opening.join();
        device.close(); // join до stopped: workers больше не получат PCM старого формата.
#ifdef MA_HAS_PULSEAUDIO
        if (pulse) {
            ma_context_uninit(pulse.get());
            pulse.reset();
            DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "capture: private PulseAudio context closed");
        }
#endif
        acceptPcm = true;
        stopProcessing(retainEcho);
        for (auto& slot : consumers) if (slot.client) detach(slot);
    }
    void prepare() {
        if (clock.elapsed() < prepareAt) return;
        prepareAt = clock.elapsed() + 250;
        for (auto& slot : consumers) {
            auto* client = slot.client;
            if (!client || client->m_prepared) continue;
            if (processedRole(client->m_role) && !micStarted) {
                micStarted = microphone.start(channels, tag, [this](const Frame& frame) { dispatch(frame, true); });
                if (!micStarted) continue;
                refreshReference();
            }
            const int output = outputChannels(*client);
            if (!client->m_ready(output, device.captureChannels())) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: consumer start failed role=%s channels=%d",
                            roleName(client->m_role), output);
                continue;
            }
            client->m_prepared = true;
            if (client->m_role == Role::Stream) updateStreamPath();
            slot.active.store(client);
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: attached role=%s profile=%s channels=%d rate=48000",
                       roleName(client->m_role), profileName(), output);
        }
        refreshBandMeter();
    }
    void refreshBandMeter() {
        microphone.setBandMeterEnabled(std::any_of(consumers.begin(), consumers.end(), [](const Slot& slot) {
            return slot.client && slot.client->m_prepared && processedRole(slot.client->m_role) && slot.client->m_measurement == Measurement::AecBand;
        }));
    }
    int outputChannels(const AudioCapture& client) const {
#ifdef __linux__
        return std::min(channels, client.m_requestedChannels);
#else
        (void)client;
        return channels;
#endif
    }
    const char* profileName() const { return ultraProfile ? "stream-ultra" : streamProfile ? "stream" : "voice"; }

    void deliver(const void* in, unsigned frames) {
        const bool missing = device.captureMissing();
        Frame frame{static_cast<const int16_t*>(in), frames, channels, device.callbackTimeUs(), device.route(),
                    device.timingMeasured(), missing, in && frames && !missing && device.takeCaptureGap(), device.takeCaptureLost(),
                    device.captureEstimateUs(), device.captureAecClockMissing()};
        bool periodChanged = false;
#ifdef _WIN32
        if (device.usingWaveRt() && frames) periodChanged = wavePeriod.changed(device.nativePeriodFrames());
#endif
        microphone.capture(frame, periodChanged);
        dispatch(frame, false);
    }

    void dispatch(const Frame& captured, bool processed) {
        const auto frames = captured.frames;
        const auto missing = captured.missing;
        for (auto& slot : consumers) {
            slot.readers.fetch_add(1);
            auto* client = slot.active.load();
            if (client && client->m_chunks && processed) {
                client->m_monitor(captured); // Только индикатор. Публикацией PCM занимается аппаратный поток.
            } else if (client && (processedRole(client->m_role) && !client->m_chunks) == processed) {
                auto frame = captured;
                if (slot.resumeAfter) {
                    if (frame.timeUs > 0 && frame.timeUs < slot.resumeAfter) {
                        slot.readers.fetch_sub(1);
                        continue;
                    }
                    frame.gapBefore = true;
                    slot.resumeAfter = 0;
                }
#ifdef __linux__
                if (channels == 2 && outputChannels(*client) == 1) {
                    // Mono-потребитель получает тот же PCM и аппаратную шкалу времени.
                    Frame mono = frame;
                    mono.channels = 1;
                    if (!frame.pcm || !frames || missing) {
                        mono.pcm = nullptr;
                        client->m_callback(mono);
                    } else {
                        int16_t pcm[960];
                        mono.pcm = pcm;
                        for (unsigned offset = 0; offset < frames; offset += mono.frames) {
                            mono.frames = std::min(960u, frames - offset);
                            mono.timeUs = frame.timeUs + int64_t(offset) * 1000000 / 48000;
                            if (frame.captureEstimateUs) mono.captureEstimateUs = frame.captureEstimateUs + int64_t(offset) * 1000000 / 48000;
                            for (unsigned i = 0; i < mono.frames; ++i) {
                                const auto* stereo = frame.pcm + 2 * (offset + i);
                                pcm[i] = (int(stereo[0]) + stereo[1]) / 2;
                            }
                            client->m_callback(mono);
                            mono.gapBefore = false; mono.lostBefore = 0;
                        }
                    }
                } else
#endif
                    client->m_callback(frame);
            }
            slot.readers.fetch_sub(1);
        }
    }

    void refreshReference() {
        if (!micStarted) return;
        auto* sound = SoundManager::instance();
        const bool outputAvailable = sound->outputAvailable();
        const bool exclusive = sound->exclusiveOutput();
        const bool changedMode = exclusive != referenceExclusive;
        if (clock.elapsed() < nextReferenceCheck && outputAvailable == referenceOutputAvailable && !changedMode) return;
        referenceExclusive = exclusive;
        referenceOutputAvailable = outputAvailable;
        auto* context = sound->context();
        if (!context) { microphone.setReferenceExpected(false); return; }
        const auto route = sound->actualPlaybackRoute();
        bool hardware = false;
#ifdef __linux__
        hardware = direct;
#endif
        if (!refSubscribed || route != refRoute || changedMode) {
            disconnectReference();
            // key закреплён за сессией. Сверяем ID конечной точки до смены backend:
            // номера hw, WASAPI loopback и Pulse monitor между собой несопоставимы.
            const bool samePair = !key.isEmpty() && !route.isEmpty() && route == refRoute;
            microphone.setExclusiveReference(exclusive, samePair ? MicCaptureDsp::ReferenceChange::SameDevice
                                                                 : MicCaptureDsp::ReferenceChange::NewDevice);
            DEBUG_INFO(DEBUG_CATEGORY_AEC, "capture: reference attached session=%llu exclusive=%d same_pair=%d available=%d",
                       (unsigned long long)tag, exclusive, samePair, outputAvailable);
            refRoute = route;
            sound->addHardwareReference(this, refRoute, [this](const int16_t* pcm, unsigned frames, int64_t first, uint64_t actual,
                                                             bool direct, AudioReferenceGap gap) {
                if (!direct && !useAppReference.load(std::memory_order_relaxed)) return;
                if (frames) microphone.reference(pcm, frames, first, actual, gap,
                                                  direct ? MicCaptureDsp::ReferenceSource::Direct : MicCaptureDsp::ReferenceSource::App);
                else microphone.referenceSilence(first, direct ? MicCaptureDsp::ReferenceSource::Direct : MicCaptureDsp::ReferenceSource::App);
            });
            refSubscribed = true;
        }
        nextReferenceCheck = clock.elapsed() + 1000;
        bool useLoopback = !hardware && (context->backend == ma_backend_pulseaudio || context->backend == ma_backend_wasapi);
#ifdef __linux__
        // Прямой вход не исключает системное воспроизведение. Пока системный выход спит, monitor не удерживает ALSA.
        if (context->backend == ma_backend_pulseaudio) useLoopback = outputAvailable || (!hardware && !sound->useCommonOutputForDirectStream());
        if (!useLoopback) loopback.close();
#endif
#ifdef _WIN32
        useLoopback = context->backend == ma_backend_wasapi;
#endif
        if (exclusive) { useLoopback = false; loopback.close(); }
        if (useLoopback && !loopback.running()) {
            ma_device_id output{};
            if (SoundManager::deviceId(refRoute, &output)) {
                uint64_t sharedRoute = 0;
#ifdef __linux__
                ma_device_id input{};
                const bool explicitInput = SoundManager::deviceId(key, &input);
                if (hardware || explicitInput || key.isEmpty())
                    sharedRoute = audio_pulse_shared_capture_route(context, explicitInput ? &input : nullptr, &output,
                                                                  hardware && directInput.alsa[0] ? &directInput : nullptr);
#endif
                useAppReference = false;
                loopback.open(context->backend, output, microphone, sharedRoute);
            }
            else DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: no selected system reference endpoint output=%s", qPrintable(refRoute));
        }
        useAppReference = !exclusive && !loopback.running();
        microphone.setReferenceExpected(exclusive || hardware || loopback.running() || outputAvailable);
    }

    bool awaitingDecision() const {
#ifdef __linux__
        if (dialog || alsaHandoff.waiting()) return true;
#endif
        return opening.joinable();
    }

    void finishDecisions() {
        const bool started = device.started();
        for (auto& slot : consumers) {
            if (!std::exchange(slot.waitingDecision, false) || !slot.client || !slot.client->m_decision) continue;
            QTimer::singleShot(0, SoundManager::instance(), [weak = std::weak_ptr<Decision>(slot.client->m_decision),
                               ready = started && slot.client->m_prepared] {
                if (auto callback = weak.lock()) (*callback)(ready);
            });
        }
    }

#ifdef __linux__
    void directResult(ma_result result, const ma_device_id& raw, bool waiting, bool manualDirectRetry) {
        auto* sound = SoundManager::instance();
        const bool testing = consumers[static_cast<unsigned>(Role::Latency)].client;
        if (result == MA_SUCCESS) {
            const auto& state = device.device()->alsa;
            const char* access = state.captureRingFrames ? "mmap-drain" : state.isUsingMMapCapture ? "mmap-readi" : "readi";
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: direct ALSA active pcm=%s access=%s quantum=%u period=%u mapped_ring_frames=%llu capacity_ms=%.2f",
                       raw.alsa, access, state.captureFrameQuantum, device.nativePeriodFrames(),
                       (unsigned long long)state.captureRingFrames, state.captureRingFrames / 48.);
            if (waiting) DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: ALSA handoff complete pcm=%s elapsed_ms=%lld",
                                    raw.alsa, (long long)alsaHandoff.elapsedMs());
            alsaHandoff.begin(0);
            opened = true; failure.clear();
            if (!testing) sound->setCaptureWarning(key, {});
            if (waiting) finishDecisions();
            return;
        }
        if (result == MA_BUSY && alsaHandoff.deferBusy()) {
            if (!waiting) DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: ALSA busy after system close input=%s pcm=%s; retrying up to %dms",
                                     qPrintable(inputLabel), raw.alsa, AlsaHandoff::TimeoutMs);
            const int delay = alsaHandoff.delayMs();
            DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "capture: ALSA busy pcm=%s elapsed_ms=%lld retry_ms=%d",
                        raw.alsa, (long long)alsaHandoff.elapsedMs(), delay);
            device.retryNow(); // В переходе срок задаёт alsaHandoff, не общий backoff AudioDevice.
            QTimer::singleShot(delay, Qt::PreciseTimer, sound, [weak = weak_from_this()] {
                if (const auto session = weak.lock(); session && session->alsaHandoff.waiting()) session->recover();
            });
            return;
        }
        if (waiting) DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: ALSA handoff failed pcm=%s elapsed_ms=%lld result=%d",
                                raw.alsa, (long long)alsaHandoff.elapsedMs(), result);
        alsaHandoff.begin(0);
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: direct ALSA unavailable input=%s pcm=%s result=%d (%s) opened=%d",
                   qPrintable(inputLabel), raw.alsa, result, ma_result_description(result), opened);
        failure = directFailure(result);
        if (!testing) sound->setCaptureWarning(key, failure);
        const bool interactive = std::any_of(consumers.begin(), consumers.end(), [](const Slot& slot) {
            return slot.client && slot.client->m_role != Role::StreamPreview && slot.client->m_role != Role::Latency;
        });
        if (!manualDirectRetry && !opened && interactive) ask();
        else device.retryLater();
        if (waiting && !dialog) finishDecisions();
    }
#endif

    bool startDevice(ma_context* backend, const ma_device_id* input, int count, bool exclusive, bool background, const char* role) {
        auto callback = [this](const void* in, void*, unsigned frames) {
            if (acceptPcm.load(std::memory_order_acquire)) deliver(in, frames);
        };
        auto config = ma_device_config_init(ma_device_type_capture);
        config.capture.format = ma_format_s16; config.capture.channels = count; config.sampleRate = 48000;
        config.capture.pDeviceID = input;
        if (!streamProfile) AudioDevice::requestLowLatency(backend, config);
        if (ultraProfile) config.periodSizeInFrames = STREAM_MEDIA_LC3PLUS_SAMPLES;
#ifdef __linux__
        if (backend == &alsa) {
            configureAlsaCapture(config);
            directInput = *input; // Прямой вход открывается только с проверенным hw ID.
        }
#endif
        if (exclusive) {
            config.capture.shareMode = ma_share_mode_exclusive;
            config.wasapi.captureMinimumPeriod = MA_TRUE;
        }
        bool pipeWire = false;
#ifdef UTUN_PIPEWIRE_CAPTURE
        if (ultraProfile && backend->backend == ma_backend_pulseaudio)
            pipeWire = device.initPipeWireCapture(backend, input, count, role, callback);
#endif
        if (!pipeWire && !device.init(backend, config, role, tag, callback)) return false;
#ifdef _WIN32
        wavePeriod = {};
#endif
#ifdef __linux__
        if (backend == &alsa) requestAlsaRoundRobin(device.device()->alsa.captureThreadId, "capture");
#endif
        channels = count;
        if (!background) { prepareAt = 0; prepare(); }
        // При фоновом открытии граф PipeWire уже работает. Первую метку отсчитываем после подготовки подписчиков.
        if ((pipeWire && background) || device.start()) {
            if (pipeWire || device.usingWaveRt()) {
                DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: opened profile=%s backend=%s channels=%d period=%u",
                           profileName(), pipeWire ? "PipeWire" : "WaveRT", channels, device.nativePeriodFrames());
                return true;
            }
            const auto& capture = device.device()->capture;
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: opened profile=%s backend=%s exclusive=%d channels=%d requested=%d input=%s native_rate=%u period=%u periods=%u",
                       profileName(), ma_get_backend_name(backend->backend), config.capture.shareMode == ma_share_mode_exclusive,
                       channels, requestedChannels, capture.name,
                       capture.internalSampleRate, capture.internalPeriodSizeInFrames, capture.internalPeriods);
            return true;
        }
        if (!background) stop();
        return false;
    }

    // В фоне выполняются только init/start драйвера. Подписки и DSP принадлежат GUI.
    void openDevice(ma_context* context, const ma_device_id* input, bool exclusive, bool background, std::function<void(ma_result)> done) {
        const auto id = input ? std::optional(*input) : std::nullopt;
        auto work = [this, context, id, exclusive, background, role = deviceRole()] {
            auto* backend = context;
#ifdef MA_HAS_PULSEAUDIO
            // ma_device_init запрашивает имя через mainloop контекста. Общий mainloop уже обслуживает GUI.
            if (background && context->backend == ma_backend_pulseaudio) {
                constexpr ma_backend driver = ma_backend_pulseaudio;
                auto local = std::make_unique<ma_context>();
                const auto result = ma_context_init(&driver, 1, nullptr, local.get());
                if (result != MA_SUCCESS) {
                    DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: %s private PulseAudio context failed result=%d (%s)",
                                role, result, ma_result_description(result));
                    device.retryLater();
                    return result;
                }
                pulse = std::move(local);
                backend = pulse.get();
                DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: %s opened private PulseAudio context for background input", role);
            }
#endif
            for (int attempt = exclusive ? 1 : 0; attempt >= 0; --attempt) {
                for (int count = requestedChannels; count >= 1; --count) {
                    if (startDevice(backend, id ? &*id : nullptr, count, attempt, background, role)) return MA_SUCCESS;
#ifdef __linux__
                    if (backend == &alsa && (device.lastResult() == MA_BUSY || device.lastResult() == MA_ACCESS_DENIED)) break;
#endif
                }
                if (attempt) DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: ultra WASAPI exclusive failed; trying shared input=%s", qPrintable(key));
            }
            return device.lastResult() == MA_SUCCESS ? MA_ERROR : device.lastResult();
        };
        if (!background) { done(work()); return; }
        acceptPcm = false;
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: opening stream input asynchronously profile=%s", profileName());
        try {
            opening = std::thread([work, done, weak = weak_from_this(), gui = SoundManager::instance()] {
#ifdef _WIN32
                HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                if (FAILED(com)) DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: input worker COM init failed HRESULT=0x%08lx", (unsigned long)com);
#endif
                const auto result = work();
#ifdef _WIN32
                if (SUCCEEDED(com)) CoUninitialize();
#endif
                QMetaObject::invokeMethod(gui, [weak, done, result] {
                    const auto self = weak.lock();
                    if (!self || self->retiring || !self->opening.joinable()) return;
                    self->opening.join();
                    if (result == MA_SUCCESS) { self->prepareAt = 0; self->prepare(); }
                    self->acceptPcm = true;
#ifdef UTUN_PIPEWIRE_CAPTURE
                    if (result == MA_SUCCESS && self->device.usingPipeWireCapture()) self->device.start();
#endif
                    DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: asynchronous stream input completed result=%d", int(result));
                    done(result);
                    if (!self->awaitingDecision()) self->finishDecisions();
                }, Qt::QueuedConnection);
            });
        } catch (const std::system_error& error) {
            acceptPcm = true;
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: input worker unavailable: %s", error.what());
            done(MA_ERROR);
        }
    }

    void recover([[maybe_unused]] bool manualDirectRetry = false, bool background = false) {
        if (opening.joinable()) return;
#ifdef __linux__
        if (modeChanging || dialog || cancelled || retiring || !alsaHandoff.ready()) return;
        if (directRetryPending) {
            if (device.closing()) return;
            directRetryPending = false;
            auto* sound = SoundManager::instance();
            if (sound->directCapture() && key == sound->resolveCaptureDevice(sound->captureDevice())) { retryDirect(); return; }
        }
#endif
        if (reopen && !device.closing()) { reopen = false; stop(true); device.retryNow(); }
        if (device.needsRecovery()) {
            if (device.resizingBuffer()) {
                for (auto& slot : consumers) if (slot.client) detach(slot);
                device.closeAsync(); stopProcessing(true);
            } else stop(device.usingWaveRt()); // Внутренний fallback WaveRT на WASAPI у прежнего входа.
            device.retryLater();
        }
        if (device.initialized()) { prepare(); refreshReference(); return; }
        auto* context = SoundManager::instance()->context();
        if (!device.retryReady()) return;
#ifndef __linux__
        if (!context) return;
#endif
        ma_device_id id{};
        bool selected = SoundManager::deviceId(key, &id);
        const bool tryExclusive = ultraProfile && context && context->backend == ma_backend_wasapi;
#ifdef __linux__
        auto* sound = SoundManager::instance();
        if (direct) {
            const bool waiting = alsaHandoff.waiting();
            ma_device_id raw{};
            inputLabel = key.isEmpty() ? QStringLiteral("default") : QStringLiteral("selected input");
            if (selected && context->backend == ma_backend_pulseaudio) inputLabel = QString::fromUtf8(id.pulse);
            if (selected && context->backend == ma_backend_alsa) inputLabel = QString::fromUtf8(id.alsa);
            ma_result result = context && (selected || key.isEmpty()) ?
                audio_alsa_capture_id(context, selected ? &id : nullptr, &raw) : MA_NO_DEVICE;
            if (result == MA_SUCCESS && std::strncmp(raw.alsa, "hw:", 3) != 0) result = MA_NO_DEVICE;
            if (result == MA_SUCCESS) result = initAlsa();
            if (result != MA_SUCCESS) { directResult(result, raw, waiting, manualDirectRetry); return; }
            if (!waiting) DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: opening direct ALSA input=%s profile=%s", raw.alsa, profileName());
            openDevice(&alsa, &raw, false, background, [this, raw, waiting, manualDirectRetry](ma_result status) {
                directResult(status, raw, waiting, manualDirectRetry);
            });
            return;
        }
        if (!audio_linux_system_capture_available(context)) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: system input unavailable, PulseAudio/PipeWire backend required (current=%s)",
                       context ? ma_get_backend_name(context->backend) : "none");
            device.retryLater(); return;
        }
#endif
        if (!key.isEmpty() && !selected) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: selected input unavailable; retaining selection");
            device.retryLater(); return;
        }
        openDevice(context, selected ? &id : nullptr, tryExclusive, background, [this](ma_result result) {
            if (result != MA_SUCCESS) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: cannot open selected input profile=%s", profileName());
                return;
            }
#ifdef __linux__
            if (!failure.isEmpty()) SoundManager::instance()->setCaptureWarning(key, failure + QStringLiteral(" ") +
                captureText("System capture is active for this session."));
#endif
        });
    }

    const char* deviceRole() const {
        const char* const roles[] = {"stream-capture", "radio-capture", "call-capture", "voice-recorder", "mic-test",
                                     "stream-mic-preview", "latency-test", "compressor-preview"};
        for (const auto& slot : consumers) if (slot.client) return roles[static_cast<unsigned>(slot.client->m_role)];
        return "capture";
    }
#ifdef __linux__
    static QString captureText(const char* source) { return QCoreApplication::translate("ChatGui", source); }

    void retryDirect() {
        if (opening.joinable() || modeChanging || dialog || cancelled || (direct && device.started())) return;
        if (device.closing()) {
            if (!directRetryPending) DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: manual input retry deferred until device closes");
            directRetryPending = true; return;
        }
        if (!SoundManager::instance()->context()) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: manual input retry unavailable while context is recovering");
            return;
        }
        const bool wasSystem = !direct;
        stop(true); alsaHandoff.begin(0);
        direct = true; reopen = false;
        device.retryNow(); recover(true);
        if (!device.started() && wasSystem) {
            direct = false;
            device.retryNow(); recover();
            if (!device.started()) SoundManager::instance()->setCaptureWarning(key, failure + QStringLiteral(" ") +
                captureText("System capture could not be started."));
        }
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: manual input retry profile=%s mode=%s reason=%s",
                   profileName(), device.started() ? direct ? "alsa-hw" : "system" : "closed", qPrintable(failure));
    }

    static QString directFailure(ma_result result) {
        if (result == MA_BUSY) return captureText("The microphone is busy.");
        if (result == MA_NO_DEVICE || result == MA_NOT_IMPLEMENTED) return captureText("This input has no direct ALSA device.");
        if (result == MA_ACCESS_DENIED) return captureText("Access to the ALSA device was denied.");
        return captureText("Could not start direct ALSA capture (error %1).").arg(result);
    }

    void ask() {
        auto* box = new QMessageBox(QMessageBox::Warning, captureText("Direct microphone capture unavailable"), failure,
                                    QMessageBox::NoButton);
        box->setObjectName("linuxDirectCaptureUnavailable");
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setWindowModality(Qt::ApplicationModal);
        auto* retry = box->addButton(captureText("Try again"), QMessageBox::AcceptRole);
        auto* system = box->addButton(captureText("Switch to system capture"), QMessageBox::ActionRole);
        auto* cancel = box->addButton(QMessageBox::Cancel);
        box->setDefaultButton(retry);
        box->setEscapeButton(cancel);
        dialog = box;
        QObject::connect(box, &QMessageBox::finished, box, [weak = weak_from_this(), box, retry, system] {
            auto session = weak.lock();
            if (!session || session->dialog != box) return;
            session->dialog.clear();
            auto* button = box->clickedButton();
            session->answer(button == retry, button == system);
        });
        box->show();
    }

    void answer(bool retry, bool system) {
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: direct input decision=%s input=%s",
                   retry ? "retry" : system ? "system-for-session" : "cancel", qPrintable(inputLabel));
        if (retry || system) {
            direct = retry;
            device.retryNow(); recover();
            if (dialog) return;
        }
        const bool started = device.started();
        cancelled = !started;
        if (system && !started) {
            auto* sound = SoundManager::instance();
            sound->setCaptureWarning(key, failure + QStringLiteral(" ") + captureText("System capture could not be started."));
        }
        finishDecisions();
    }

    // Маршрут меняется один раз на Session, подписки остаются на своих местах.
    void watchLinuxMode(SoundManager* sound) {
        beforeModeChange = QObject::connect(sound, &SoundManager::linuxAudioModeAboutToChange, sound, [weak = weak_from_this(), sound](bool next) {
            auto self = weak.lock();
            if (!self || self->retiring) return;
            if (sound->directCapture() == next) {
                // Монитор PulseAudio может удерживать PCM выхода. Захват и историю микрофона сохраняем.
                self->pauseReference();
                DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: playback mode changed, retaining microphone direct=%d", self->direct);
                return;
            }
            self->modeChanging = true;
            self->finishModeDecision = self->awaitingDecision();
            if (auto* box = self->dialog.data()) { self->dialog.clear(); box->close(); }
            self->stop(true); self->direct = next; self->failure.clear();
            self->alsaHandoff.begin(0);
            self->opened = self->cancelled = self->reopen = self->directRetryPending = false;
            self->prepareAt = 0; self->device.retryNow();
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: previous route closed for Linux audio mode change direct=%d", next);
        });
        afterModeChange = QObject::connect(sound, &SoundManager::linuxAudioModeChanged, sound, [weak = weak_from_this(), sound] {
            auto self = weak.lock();
            if (!self || self->retiring) return;
            if (!self->modeChanging) { self->refreshReference(); return; }
            self->modeChanging = false;
            if (self->direct) self->alsaHandoff.begin(sound->linuxDirectSwitchAt());
            self->recover();
            if (std::exchange(self->finishModeDecision, false) && !self->awaitingDecision()) self->finishDecisions();
        });
    }

    ma_result initAlsa() {
        if (alsaReady) return MA_SUCCESS;
        const ma_backend backend = ma_backend_alsa;
        ma_result status = ma_context_init(&backend, 1, nullptr, &alsa);
        if (status == MA_SUCCESS && alsa.backend != backend) {
            ma_context_uninit(&alsa); status = MA_NO_BACKEND;
        }
        if (status != MA_SUCCESS) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: ALSA context unavailable result=%d", status);
            return status;
        }
        alsaReady = true;
        return MA_SUCCESS;
    }
#endif

#if defined(__linux__) || defined(_WIN32)
    void watchOutputRetry(SoundManager* sound) {
        outputRetry = QObject::connect(sound, &SoundManager::outputRetrying, sound, [weak = weak_from_this()](const QString& route, bool starting) {
            const auto self = weak.lock();
            if (!self || self->retiring || !self->micStarted || self->refRoute != route) return;
            if (starting) self->pauseReference();
            else self->refreshReference();
        });
#ifdef _WIN32
        beforeModeChange = QObject::connect(sound, &SoundManager::waveRtAboutToChange, sound, [weak = weak_from_this()] {
            const auto self = weak.lock();
            if (!self || self->retiring || !self->micStarted) return;
            self->reopen = true;
            self->stop(true);
        });
        afterModeChange = QObject::connect(sound, &SoundManager::waveRtChanged, sound, [weak = weak_from_this()] {
            if (const auto self = weak.lock(); self && !self->retiring && std::exchange(self->reopen, false)) {
                self->device.retryNow(); self->recover();
            }
        });
#endif
    }
#endif
};

void AudioCapture::setMicStages(const std::array<bool, 6>& enabled) {
    const auto [echo, noise, spikes, vadCompressor, vadGrowth, outputCompressor] = enabled;
    MicCaptureDsp::setStages((echo ? unsigned(voice_dsp::Echo) : 0u) | (noise ? unsigned(voice_dsp::Noise) : 0u)
                              | (spikes ? unsigned(voice_dsp::Spikes) : 0u));
    audio_compressor_set_live_mic_settings(outputCompressor, vadCompressor, vadGrowth);
    for (auto& entry : Session::registry()) {
        if (auto session = entry.lock(); session && !session->retiring) session->updateStreamPath();
    }
}

void AudioCapture::setStreamChunks(Callback monitor) {
    if (m_session && m_role == Role::Stream) m_session->updateStreamPath(&monitor);
    else m_monitor = std::move(monitor);
}

AudioCapture::~AudioCapture() { close(); }

audio_path::Device AudioCapture::captureInfo() {
    for (auto& weak : Session::registry()) {
        auto s = weak.lock();
        if (!s || s->retiring || s->opening.joinable() || s->device.closing() || !s->device.started()) continue;
        return s->device.pathInfo();
    }
    return {};
}

bool AudioCapture::busyForLatencyTest() {
    for (auto& entry : Session::registry()) {
        const auto session = entry.lock();
        if (!session || session->retiring) continue;
        for (const auto& slot : session->consumers) if (slot.client && slot.client->m_role != Role::Latency) return true;
    }
    return false;
}

#ifdef __linux__
void AudioCapture::retrySelectedDirect() {
    auto* sound = SoundManager::instance();
    if (!sound->directCapture()) return;
    const auto key = SoundManager::resolveCaptureDevice(sound->captureDevice());
    if (sound->captureWarning(key).isEmpty()) return;
    for (const auto& entry : Session::registry()) {
        const auto session = entry.lock();
        if (session && !session->retiring && !session->cancelled && session->key == key) {
            session->retryDirect();
            return;
        }
    }
    Session probe(key, true);
    probe.retryDirect(); // Без подписчиков проверяем запуск и закрываем устройство при выходе.
}
#endif

bool AudioCapture::open(const QString& input, Role role, int channels, uint64_t tag, Ready ready,
                        std::function<void()> stopped, Callback callback, bool ultraLowLatency, Decision decision,
                        std::optional<bool> testDirect, AudioCapture* preview) {
    if (!ready || !stopped || !callback) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: missing callbacks role=%d ready=%d stopped=%d pcm=%d",
                    int(role), bool(ready), bool(stopped), bool(callback));
        return false;
    }
    if (closing()) { DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: previous device is still closing"); return false; }
    close();
    auto& sessions = Session::registry();
#ifdef __linux__
    const QString key = SoundManager::resolveCaptureDevice(input);
#else
    QString key = input;
    if (key.isEmpty()) for (const auto& item : SoundManager::enumerateCaptureDevices()) {
        if (item.isDefault) { key = item.id; break; }
    }
#endif
    for (auto it = sessions.begin(); it != sessions.end();) {
        auto session = it->lock();
        if (!session) { it = sessions.erase(it); continue; }
        if (!session->retiring && session->key == key && role != Role::Latency
            && !session->consumers[static_cast<unsigned>(Role::Latency)].client
#ifdef __linux__
            && !session->cancelled
#endif
        ) m_session = session;
        ++it;
    }
    if (!m_session) {
        m_session = std::make_shared<Session>(key, testDirect); sessions.push_back(m_session);
#if defined(__linux__) || defined(_WIN32)
        m_session->watchOutputRetry(SoundManager::instance());
#endif
#ifdef __linux__
        if (role != Role::Latency) m_session->watchLinuxMode(SoundManager::instance());
#endif
    }
    auto& session = *m_session;
    // Измерители подключаются к имеющемуся формату. Смена числа каналов прервала бы звонок или эфир.
    const bool meter = role == Role::Compressor || role == Role::Meter;
    const bool passive = (meter || role == Role::StreamPreview) &&
        std::any_of(session.consumers.begin(), session.consumers.end(), [](const auto& slot) { return slot.client; });
    if (session.opening.joinable() || session.device.closing()) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "capture: shared input is opening or resizing its buffer; new subscription deferred");
        m_session.reset(); return false;
    }
    unsigned index = static_cast<unsigned>(role);
    if (session.consumers[index].client && (role == Role::Recorder || role == Role::Meter))
        for (unsigned i = Session::roleSlots; i < session.consumers.size(); ++i) {
            if (!session.consumers[i].client) { index = i; break; }
        }
    auto& slot = session.consumers[index];
    if (slot.client) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: duplicate consumer role=%s", roleName(role));
        m_session.reset(); return false;
    }
    if (role == Role::Latency) {
        session.streamProfile = session.ultraProfile = true;
#ifdef __linux__
        if (session.direct) session.alsaHandoff.begin(AlsaHandoff::nowMs());
#endif
    }
    if (role == Role::StreamPreview && !passive) {
        // Готовим вход с периодом будущего эфира. В превью не захватываем WASAPI монопольно.
        session.streamProfile = true;
#ifdef _WIN32
        session.ultraProfile = false;
#else
        session.ultraProfile = ultraLowLatency;
#endif
    }
    const bool takeover = role == Role::Stream && (!session.streamProfile || session.ultraProfile != ultraLowLatency);
    if (takeover) {
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: stream takes ownership of capture profile");
#ifdef __linux__
        if (!session.direct) session.stop(true);
#else
        session.stop(true);
#endif
        session.streamProfile = true; session.ultraProfile = ultraLowLatency; session.reopen = false;
    }
#ifdef __linux__
    if (!passive) {
        if (channels > session.requestedChannels && session.device.initialized()) session.stop();
        session.requestedChannels = std::max(channels, session.requestedChannels);
    }
#else
    if (!passive && (role == Role::Stream || !session.streamProfile)) session.requestedChannels = channels;
#endif
    m_role = role; m_slot = index; m_tag = tag; m_requestedChannels = channels;
    m_ready = std::move(ready); m_stopped = std::move(stopped); m_callback = std::move(callback);
    if (decision) m_decision = std::make_shared<Decision>(std::move(decision));
    slot.client = this;
    if (preview && preview->subscribed()) {
        const bool reused = preview->m_session == m_session && session.device.started();
        preview->closeAsync(); // Слот эфира уже удерживает Session, но его callback ещё не активен.
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: stream handoff from preview reused=%d profile=%s", reused, session.profileName());
    }
    if (!passive && (role == Role::Stream || !session.streamProfile)) session.tag = tag;
    const bool asyncOpen = role == Role::Latency || role == Role::StreamPreview || role == Role::Compressor ||
        (role == Role::Stream && preview && m_decision);
    const bool background = asyncOpen && !session.device.initialized()
        && std::none_of(session.consumers.begin(), session.consumers.end(), [this](const auto& s) { return s.client && s.client != this; });
    session.prepareAt = 0; session.device.retryNow(); session.recover(false, background);
    slot.waitingDecision = session.awaitingDecision() && !m_prepared;
    return running();
}

std::shared_ptr<AudioCapture::Session> AudioCapture::detach() {
    if (!m_session) return {};
    auto& slot = m_session->consumers[m_slot];
    m_session->detach(slot); slot.client = nullptr;
    slot.waitingDecision = false;
    const auto& consumers = m_session->consumers;
    const int remaining = std::count_if(consumers.begin(), consumers.end(), [](const auto& item) { return item.client; });
    m_session->retiring = !remaining;
    if (m_role == Role::Stream && m_session->ultraProfile && remaining) {
        m_session->streamProfile = m_session->ultraProfile = false;
#ifdef __linux__
        m_session->reopen = !m_session->direct;
#else
        m_session->reopen = true;
#endif
        if (m_session->reopen) m_session->requestedChannels = 1;
        for (const auto& item : consumers) if (item.client) {
            m_session->requestedChannels = std::max(m_session->requestedChannels, item.client->m_requestedChannels);
            m_session->tag = item.client->m_tag;
        }
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: restore voice profile after ultra stream");
    }
#ifdef __linux__
    if (!remaining) {
        if (auto* box = m_session->dialog.data()) { m_session->dialog.clear(); box->close(); }
        if (!m_session->direct && !m_session->failure.isEmpty())
            SoundManager::instance()->setCaptureWarning(m_session->key, m_session->failure);
    }
#endif
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: detached role=%s remaining=%d", roleName(m_role), remaining);
    m_callback = {}; m_ready = {}; m_stopped = {}; m_decision.reset();
    return std::move(m_session);
}

void AudioCapture::close() {
    if (m_closeThread.joinable()) m_closeThread.join();
    detach().reset();
}

/* Callback отсоединён в GUI; session и контекст должны жить до завершения ma_device_uninit. */
void AudioCapture::closeAsync() {
    if (!m_closeDone.load(std::memory_order_acquire)) return;
    if (m_closeThread.joinable()) m_closeThread.join();
    auto session = detach();
    if (!session || !session->retiring) return;
    m_closeDone.store(false, std::memory_order_release);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: asynchronous close of last subscriber started");
    try {
        m_closeThread = std::thread([this, session = std::move(session)]() mutable {
#ifdef _WIN32
            HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(com)) DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: close worker COM init failed HRESULT=0x%08lx", (unsigned long)com);
#endif
            session.reset();
#ifdef _WIN32
            if (SUCCEEDED(com)) CoUninitialize();
#endif
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "capture: asynchronous close completed");
            m_closeDone.store(true, std::memory_order_release);
        });
    } catch (const std::system_error& error) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "capture: close worker failed: %s", error.what());
        m_closeDone.store(true, std::memory_order_release);
    }
}

void AudioCapture::recover() { if (m_session) m_session->recover(); }
void AudioCapture::retryNow() { if (m_session && !m_session->opening.joinable()) m_session->device.retryNow(); }
bool AudioCapture::awaitingDecision() const { return m_session && m_session->awaitingDecision(); }
bool AudioCapture::closing() const {
    return !m_closeDone.load(std::memory_order_acquire) || (m_session && !m_session->opening.joinable() && m_session->device.closing());
}
bool AudioCapture::running() const {
    return m_session && m_prepared && m_session->device.started();
}
bool AudioCapture::captureTimedOut() const {
    return m_session && m_prepared && m_session->device.captureTimedOut();
}

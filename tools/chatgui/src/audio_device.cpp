#include "audio_device.h"
#include <cstdio>
#include "../transport/audio_diagnostics.h"
#include "debug_config.h"
#include <algorithm>
#include <array>
#include <utility>
#include <chrono>
#include <cstring>
#ifdef UTUN_PIPEWIRE_CAPTURE
#include "../transport/pipewire_capture.h"
extern "C" ma_result audio_pipewire_capture_id(ma_context*, const ma_device_id*, ma_device_id*, unsigned*);
#endif
#ifdef __linux__
#include "../transport/stream_audio_device.h"
#include "audio_event_queue.h"
#include "u_async.h"
#include <cerrno>
#include <cmath>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <vector>
#endif
#ifdef _WIN32
#include "platform_compat.h"
#include <avrt.h>
#include <objbase.h>
#endif
extern "C" int64_t audio_stream_frame_time(ma_device* device, unsigned int frames, int* valid);
#ifdef _WIN32
extern "C" int64_t audio_stream_wasapi_output_estimate(ma_device* device, int64_t* queueUs);
#endif
extern "C" int64_t audio_stream_capture_estimate(ma_device* device, unsigned int frames);
extern "C" uint64_t audio_stream_route(ma_device* device, int capture);
extern "C" uint64_t audio_route_key(const char* name);
extern "C" int audio_stream_capture_missing(ma_device* device);
extern "C" void audio_stream_log_route(ma_device* device, int capture);

static int64_t captureNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#ifdef __linux__
/* Критично для минимальной задержки. Один RT-поток смешивает готовый PCM и сразу пишет его
 * короткими порциями в mmap-кольцо ALSA. Пробуждение рассчитываем по заполнению, без ожидания
 * целого аппаратного периода. После короткой записи сохраняем хвост того же кванта.
 * Не добавлять между миксом и записью очередь, блокировки или синхронный вывод статистики.
 * Изменения проверять под нагрузкой через test_audio_recovery --acoustic-latency <source> 3 io 60
 * и test_alsa_mixer_deadline --hardware <hw:...> 4 --stall для восстановления после XRUN. */
struct AudioDevice::AlsaOutput {
    static constexpr unsigned Quantum = STREAM_ALSA_DEADLINE_QUANTUM;
    unsigned baseTarget = 0; // При открытии ограничиваем рабочий запас фактической ёмкостью кольца.
    static constexpr int64_t MinCheckUs = 125;
    AudioDevice& owner;
    Reference ref;
    stream_audio_device* device = nullptr;
    int wake = -1;
    std::atomic<bool> healthy{false};
    std::thread writer;
    std::array<int16_t, Quantum * 2> pcm{};
    std::vector<int16_t> preroll; // Выделен при открытии на фактическую ёмкость ALSA.
    struct Incident {
        debug_level_t level;
        const char* cause;
        unsigned queued, dacDelay, oldTarget, target;
        int64_t at, snapshotAge, peakMix, mix, wakeLate, peakWakeLate, write, reference, clockDelta, recovery, recoveryMix;
        uint64_t stateReads, writes, deadlineChecks, earlyWakes;
        unsigned pending;
        audio_path::QueueRange range;
    };
    AudioEventQueue<Incident, 64> incidents;
    std::atomic<unsigned> lostIncidents{0};
    void report() {
        Incident i{};
        while (incidents.pop(i)) {
            if (!debug_should_output(i.level, DEBUG_CATEGORY_CALL)) continue;
            debug_output(i.level, DEBUG_CATEGORY_CALL, __func__, __FILE__, __LINE__,
                       "ALSA mixer event=%s at_us=%lld last_queue_frames=%u last_dac_delay_frames=%u queue_age_us=%lld "
                       "target_frames=%u->%u pending_frames=%u peak_mix_us=%lld last_mix_us=%lld wake_late_us=%lld "
                       "peak_wake_late_us=%lld last_write_us=%lld last_reference_us=%lld clock_delta_us=%lld recovery_us=%lld recovery_mix_max_us=%lld "
                       "state_reads=%llu writes=%llu deadline_checks=%llu early_wakes=%llu "
                       "post_write_frames=%d..%d jitter_us=%lld", i.cause, (long long)i.at,
                       i.queued, i.dacDelay, (long long)i.snapshotAge, i.oldTarget, i.target, i.pending, (long long)i.peakMix,
                       (long long)i.mix, (long long)i.wakeLate, (long long)i.peakWakeLate, (long long)i.write, (long long)i.reference, (long long)i.clockDelta,
                       (long long)i.recovery, (long long)i.recoveryMix, (unsigned long long)i.stateReads, (unsigned long long)i.writes,
                       (unsigned long long)i.deadlineChecks, (unsigned long long)i.earlyWakes,
                       i.range.low, i.range.high, (long long)(i.range.valid() ? duration(i.range.spread()) : -1));
        }
        if (const auto lost = lostIncidents.exchange(0)) DEBUG_WARN(DEBUG_CATEGORY_CALL, "ALSA mixer diagnostic queue lost events=%u", lost);
    }
    static int64_t duration(uint64_t frames) { return int64_t(frames) * 1000000 / 48000; }
    AlsaOutput(AudioDevice& output, Reference callback) : owner(output), ref(std::move(callback)) {}
    ~AlsaOutput() { stop(); stream_audio_device_close(device); if (wake >= 0) ::close(wake); }
    void signal() {
        const uint64_t value = 1;
        ssize_t result;
        do { result = ::write(wake, &value, sizeof(value)); } while (result < 0 && errno == EINTR);
        if (result < 0 && errno != EAGAIN) DEBUG_WARN(DEBUG_CATEGORY_CALL, "ALSA mixer wake errno=%d", errno);
    }
    void waitUntil(int64_t at) {
        const auto us = at - captureNowUs();
        if (us <= 0) return;
        timespec timeout{time_t(us / 1000000), long(us % 1000000) * 1000};
        pollfd fd{wake, POLLIN, 0};
        const int result = ppoll(&fd, 1, &timeout, nullptr);
        if (result > 0) {
            uint64_t value;
            if (::read(wake, &value, sizeof(value)) < 0 && errno != EAGAIN && errno != EINTR) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer read wake errno=%d", errno); healthy = false;
            }
        } else if (result < 0 && errno != EINTR) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer wait errno=%d", errno); healthy = false;
        }
    }
    void stop() {
        healthy = false;
        if (writer.joinable()) { signal(); writer.join(); }
        report();
        owner.m_alsaJitter.reset();
    }
    void run() {
        uasync_request_realtime_worker("alsa-mix-write", 10);
        if (prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL) != 0)
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "ALSA mixer timerslack errno=%d", errno);
        bool started = false;
        auto gap = AudioReferenceGap::Start;
        unsigned pending = 0, primed = 0, target = baseTarget, queued = 0, dacDelay = 0;
        uint64_t committed = 0, stateReads = 0, writes = 0, deadlineChecks = 0, earlyWakes = 0;
        int64_t lastSample = 0, recoveryMixUs = 0;
        int64_t originUs = 0, stableSince = 0, snapshotAt = 0, peakMix = 0, wakeLate = 0, mix = 0, writeUs = 0, refUs = 0;
        double phaseUs = 0.;
        struct stream_audio_device_state state{};
        int64_t sampledAt = 0, peakWakeLate = 0;
        bool readState = true;
        auto snapshot = [&](const char* stage) {
            ++stateReads; state = stream_audio_device_state(device); sampledAt = captureNowUs();
            if (!state.error) return true;
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer state failed stage=%s error=%d", stage, state.error);
            return false;
        };
        auto await = [&](int64_t deadline) {
            waitUntil(deadline);
            const auto late = captureNowUs() - deadline;
            if (late < 0) { ++earlyWakes; return false; }
            ++deadlineChecks; wakeLate = late; peakWakeLate = std::max(peakWakeLate, late); return true;
        };
        auto note = [&](debug_level_t level, const char* reason, int64_t at, unsigned previous, int64_t delta = 0, int64_t recovery = 0) {
            if (!incidents.push({level, reason, queued, dacDelay, previous, target, at, snapshotAt ? at - snapshotAt : 0,
                                 peakMix, mix, wakeLate, peakWakeLate, writeUs, refUs, delta, recovery,
                                 recovery ? recoveryMixUs : 0, stateReads, writes, deadlineChecks, earlyWakes, pending,
                                 owner.m_alsaJitter.range()})) ++lostIncidents;
        };
        auto underrun = [&](int64_t at, const char* reason) {
            const auto previous = target;
            target = std::min(target + Quantum, unsigned(preroll.size() / 2));
            note(DEBUG_LEVEL_WARN, reason, at, previous);
            owner.m_alsaJitter.reset();
            stableSince = at; started = false; gap = AudioReferenceGap::AlsaUnderrun;
            primed = 0; originUs = 0; committed = 0; phaseUs = 0.; recoveryMixUs = 0;
            state.underrun = 0; // Снимок будет использован повторно, событие обрабатываем один раз.
            owner.m_playbackGap = true;
        };
        auto publish = [&](const int16_t* data, unsigned frames, int64_t first) {
            const auto begin = captureNowUs();
            if (ref) ref(data, frames, first, gap);
            refUs = captureNowUs() - begin;
            gap = AudioReferenceGap::None;
            owner.m_frames.fetch_add(frames, std::memory_order_relaxed);
        };
        while (healthy.load()) {
            uasync_realtime_checkpoint();
            if (readState && !snapshot("before_write")) break;
            readState = false;
            const auto now = captureNowUs();
            // Не уменьшать цель посреди предварительного заполнения. Сохраняем адаптивную прибавку после XRUN.
            const auto requested = std::min(state.capacity, unsigned(audio_path::dma.get()));
            if (started && requested != baseTarget) {
                const auto previous = target;
                target = std::min(state.capacity, requested + target - baseTarget);
                baseTarget = requested;
                note(DEBUG_LEVEL_INFO, "user_reserve", now, previous);
                owner.m_alsaJitter.reset();
            }
            if (state.underrun) underrun(now, "underrun_before_write");
            else if (started && target > baseTarget && now - stableSince >= 60000000) {
                const auto previous = target;
                target = std::max(baseTarget, target - Quantum); stableSince = now;
                note(DEBUG_LEVEL_INFO, "stable", now, previous);
                owner.m_alsaJitter.reset();
            }
            owner.m_dmaTarget.store(target, std::memory_order_relaxed);
            queued = state.queued; dacDelay = state.output_delay; snapshotAt = state.output_at;
            if (started && now - lastSample >= 5000000) {
                note(DEBUG_LEVEL_DEBUG, "running", now, target); lastSample = now; peakMix = peakWakeLate = 0;
            }
            const unsigned buffered = started ? state.queued : primed;
            const unsigned room = target - std::min(buffered, target);
            const unsigned available = pending ? pending : Quantum;
            const unsigned count = started ? available : std::min(available, room);
            if (!count || room < count || state.writable < count) {
                const unsigned queueLimit = target - count;
                const unsigned deficit = std::max(buffered - std::min(buffered, queueLimit), count - std::min(count, state.writable));
                const auto until = started ? std::max(MinCheckUs, duration(deficit)) : MinCheckUs;
                const auto anchor = started && state.output_at > 0 ? state.output_at : sampledAt;
                readState = await(anchor + until);
                continue;
            }
            if (!pending) {
                std::array<float, 2 * Quantum> rendered{};
                owner.m_callbackTime = started ? originUs + duration(committed) + std::llround(phaseUs) : now + duration(primed);
                owner.m_timingMeasured = false;
                owner.m_callback(nullptr, rendered.data(), Quantum);
                for (unsigned i = 0; i < pcm.size(); ++i)
                    pcm[i] = std::isfinite(rendered[i]) ? int16_t(std::clamp(std::lround(rendered[i] * 32768.f), -32768L, 32767L)) : 0;
                pending = Quantum;
                mix = captureNowUs() - now;
                peakMix = std::max(peakMix, mix);
            }
            const unsigned offset = Quantum - pending;
            const auto writeAt = captureNowUs();
            ++writes;
            const int accepted = stream_audio_device_write(device, pcm.data() + 2 * offset, count);
            writeUs = captureNowUs() - writeAt;
            if (accepted < 0 || unsigned(accepted) > count) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer write requested=%u accepted=%d", count, accepted); break;
            }
            if (!accepted) { await(captureNowUs() + MinCheckUs); readState = true; continue; }
            if (!started) {
                recoveryMixUs = std::max(recoveryMixUs, mix);
                std::copy_n(pcm.data() + 2 * offset, 2 * accepted, preroll.data() + 2 * primed);
                primed += unsigned(accepted);
                if (primed == target) {
                    const int rc = stream_audio_device_start(device);
                    if (rc < 0) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer start error=%d", rc); break; }
                    if (!snapshot("start")) break;
                    if (state.underrun) {
                        underrun(captureNowUs(), "underrun_at_start");
                    } else {
                        originUs = state.output_at + duration(state.output_delay) - duration(primed);
                        if (gap == AudioReferenceGap::AlsaUnderrun) {
                            queued = state.queued; dacDelay = state.output_delay; snapshotAt = state.output_at;
                            note(DEBUG_LEVEL_INFO, "restarted", state.output_at, target, 0, state.output_at - stableSince);
                        }
                        publish(preroll.data(), primed, originUs); committed = primed; started = true;
                    }
                    primed = 0;
                } else readState = true;
            } else {
                if (!snapshot("after_write")) break;
                if (state.underrun) {
                    underrun(captureNowUs(), "underrun_after_write");
                } else {
                    // Одна фаза на квант. Иначе нормальный расход 30 кадров выглядел бы как 0,625 мс джиттера.
                    if (state.queue_known && pending == unsigned(accepted)) {
                        owner.m_alsaJitter.sample(sampledAt, int(state.queued));
                    }
                    const auto observed = state.output_at + duration(state.output_delay) - duration(unsigned(accepted));
                    auto first = originUs + duration(committed) + std::llround(phaseUs);
                    if (std::abs(observed - first) > 5000) {
                        note(DEBUG_LEVEL_WARN, "clock_reanchor", captureNowUs(), target, observed - first);
                        gap = AudioReferenceGap::ClockReanchor; originUs = observed; committed = 0; phaseUs = 0.; first = observed;
                    } else {
                        // Не переносим джиттер снимка ALSA на каждый квант (поправка не быстрее 100 ppm).
                        const auto limit = duration(unsigned(accepted)) / 10000.;
                        phaseUs += std::clamp((observed - first) / 2048., -limit, limit);
                    }
                    publish(pcm.data() + 2 * offset, unsigned(accepted), first); committed += unsigned(accepted);
                }
            }
            pending -= unsigned(accepted);
        }
        healthy = false;
    }
    bool start() {
        if (healthy.load()) return true;
        stop();
        healthy = true;
        try {
            writer = std::thread([this] { run(); });
        }
        catch (const std::exception& e) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer worker: %s", e.what()); stop(); return false; }
        return true;
    }
};

bool AudioDevice::initExclusiveOutput(ma_context* system, const ma_device_id* selected, Callback callback, Reference ref, int& error) {
    close();
    if (!system) { error = -ENODEV; DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer context unavailable"); return false; }
    auto output = std::make_unique<AlsaOutput>(*this, std::move(ref));
    output->wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (output->wake < 0) { error = -errno; DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer eventfd errno=%d", -error); return false; }
    output->device = stream_audio_device_open_alsa_deadline(system->backend, selected, output->wake, &error);
    if (!output->device) return false; // Backend logs the exact ALSA failure.
    const auto state = stream_audio_device_state(output->device);
    if (state.error || !state.route) {
        error = state.error ? state.error : -EIO;
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA mixer invalid route error=%d", error); return false;
    }
    m_frames = 0; m_route = audio_route_key(state.route); m_timingMeasured = false;
    m_suspended = false; m_playbackGap = false;
    m_callback = std::move(callback);
    output->preroll.resize(size_t(state.capacity) * 2);
    m_dmaRing = state.capacity; m_dmaPeriod = state.period;
    output->baseTarget = std::min(state.capacity, unsigned(audio_path::dma.get()));
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "ALSA mixer exclusive opened route=%s period=%u capacity=%u target=%u quantum=%u",
               state.route, state.period, state.capacity, output->baseTarget, AlsaOutput::Quantum);
    m_alsaOutput = std::move(output); return true;
}
#endif

bool AudioDevice::exclusiveOutput() const {
#ifdef __linux__
    return bool(m_alsaOutput);
#elif defined(_WIN32)
    return m_waveRt && !m_waveRtCaptureChannels;
#else
    return false;
#endif
}

AudioDevice::AudioDevice() { m_clock.start(); }
AudioDevice::~AudioDevice() { close(); }

bool AudioDevice::usingWaveRt() const {
#ifdef _WIN32
    return bool(m_waveRt);
#else
    return false;
#endif
}

int64_t AudioDevice::wasapiOutputEstimateUs(int64_t& queueUs) const {
#ifdef _WIN32
    if (m_device) return audio_stream_wasapi_output_estimate(m_device, &queueUs);
#endif
    queueUs = -1;
    return -1;
}

bool AudioDevice::initialized() const {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) return true;
#endif
    return m_device || usingWaveRt() || exclusiveOutput();
}
bool AudioDevice::started() const {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) return m_pipeWireStarted && m_pipeWire->healthy();
#endif
#ifdef __linux__
    if (m_alsaOutput) return m_alsaOutput->healthy.load();
#endif
#ifdef _WIN32
    if (m_waveRt) return m_waveRtStarted;
#endif
    return m_device && ma_device_is_started(m_device);
}

bool AudioDevice::playbackReady() const {
    const bool progressed = m_frames.load(std::memory_order_relaxed) > m_framesAtStart;
#ifdef _WIN32
    if (m_waveRt) return m_waveRtStarted && m_feeding && progressed;
#endif
    return started() && !m_suspended.load(std::memory_order_relaxed) && progressed;
}

unsigned AudioDevice::captureChannels() const {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) return m_pipeWireChannels;
#endif
#ifdef _WIN32
    if (m_waveRt) return m_waveRtCaptureChannels ? 2 : 0;
#endif
    return m_device ? m_device->capture.internalChannels : 0;
}

audio_path::Device AudioDevice::pathInfo() const {
    audio_path::Device info;
    info.period = nativePeriodFrames();
    info.chunk = m_lastChunk.load(std::memory_order_relaxed);
#ifdef __linux__
    if (m_alsaOutput) {
        info = {"ALSA · DMA", m_dmaRing, m_dmaPeriod, AlsaOutput::Quantum, 48000, -1, m_dmaTarget.load()};
        if (m_alsaOutput->healthy.load()) m_alsaJitter.describe(info);
        return info;
    }
#endif
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) { info.name = "PipeWire"; return info; }
#endif
#ifdef _WIN32
    if (m_waveRt) {
        return {"WaveRT · DMA", m_waveRt->ringFrames(), info.period, m_waveRtCaptureChannels ? info.chunk : info.period, 48000,
                m_waveRt->dmaQueued(), waveRtTargetFrames()};
    }
#endif
    if (!m_device) return {};
    info.name = ma_get_backend_name(m_device->pContext->backend);
    const bool input = m_device->type == ma_device_type_capture;
    info.rate = input ? m_device->capture.internalSampleRate : m_device->playback.internalSampleRate;
    info.ring = info.period * (input ? m_device->capture.internalPeriods : m_device->playback.internalPeriods);
#ifdef __linux__
    if (input && m_device->pContext->backend == ma_backend_alsa && m_device->alsa.captureRingFrames) {
        info.name = "ALSA · DMA";
        info.ring = unsigned(m_device->alsa.captureRingFrames);
        info.pollFrames = m_device->alsa.captureFrameQuantum;
        if (started()) m_alsaJitter.describe(info);
    }
#endif
    return info;
}

unsigned AudioDevice::nativePeriodFrames() const {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) return m_pipeWire->period();
#endif
#ifdef __linux__
    if (m_alsaOutput) return AlsaOutput::Quantum;
#endif
#ifdef _WIN32
    if (m_waveRt) return m_waveRt->periodFrames();
#endif
    if (!m_device) return 0;
    return m_device->type == ma_device_type_capture ? m_device->capture.internalPeriodSizeInFrames : m_device->playback.internalPeriodSizeInFrames;
}

void AudioDevice::requestLowLatency(ma_context* context, ma_device_config& config) {
#ifdef __linux__
    if (context && context->backend == ma_backend_pulseaudio) {
        // Период I/O не зависит от размера кадра AEC/кодека; сервер согласует фактический буфер.
        config.periodSizeInFrames = 0;
        config.periodSizeInMilliseconds = 10;
    }
#else
    (void)context; (void)config;
#endif
}

bool AudioDevice::init(ma_context* context, ma_device_config config, const char* role, uint64_t session, Callback callback,
                       Reference reference, WaveRtMode waveRt) {
#ifdef _WIN32
    m_waveRtOpenFailure = WaveRtOpenFailure::None;
#endif
    if (closing()) { m_lastResult = MA_BUSY; DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s previous device is still closing", role); return false; }
    close();
    m_lastResult = MA_SUCCESS;
    const auto* selected = config.deviceType == ma_device_type_capture ? config.capture.pDeviceID : config.playback.pDeviceID;
    if (!context || !m_bufferKeyValid || context->backend != m_bufferBackend || session != m_bufferSession
        || config.deviceType != m_bufferType || std::strcmp(role, m_role) || bool(selected) != m_bufferSelected
        || (selected && std::memcmp(selected, &m_bufferDeviceId, sizeof(*selected)))) {
        m_bufferTuning = {}; m_resizePending = false;
    }
    m_role = role;
    m_lastChunk = 0;
#ifdef __linux__
    m_alsaJitter.reset();
#endif
    m_callback = std::move(callback);
    m_playbackGap = false;
    if (!context) { m_lastResult = MA_NO_BACKEND; retryLater(); return false; }
    m_bufferKeyValid = true; m_bufferBackend = context->backend; m_bufferType = config.deviceType;
    m_bufferSession = session; m_bufferSelected = selected != nullptr;
    if (selected) m_bufferDeviceId = *selected;
#ifdef _WIN32
    m_waveRtSettingAtOpen = wavert_enabled();
    const bool capture = config.deviceType == ma_device_type_capture;
    if (waveRt != WaveRtMode::Disabled && m_waveRtSettingAtOpen && context->backend == ma_backend_wasapi && config.sampleRate == 48000 &&
        (capture ? config.capture.format == ma_format_s16 && (config.capture.channels == 1 || config.capture.channels == 2)
                 : config.deviceType == ma_device_type_playback && config.playback.format == ma_format_f32 && config.playback.channels == 2)) {
        m_waveRtCaptureChannels = capture ? config.capture.channels : 0;
        WaveRtAudio::Capture receive;
        if (capture) receive = [this](const int16_t* stereo, unsigned frames, int64_t first, unsigned missing, bool measured) {
            std::array<int16_t, 256> mono;
            const int16_t* pcm = stereo;
            if (m_waveRtCaptureChannels == 1) {
                for (unsigned i = 0; i < frames; ++i) mono[i] = (int(stereo[2 * i]) + stereo[2 * i + 1]) / 2;
                pcm = mono.data();
            }
            m_callbackTime = first; m_timingMeasured = measured; m_captureMissing = false;
            m_captureEstimate = measured ? first : 0; m_captureAecClockMissing = false;
            m_frames.fetch_add(frames, std::memory_order_relaxed);
            m_captureProgress = captureNowUs();
            if (missing) { m_captureGap = true; m_captureLost.fetch_add(missing, std::memory_order_relaxed); }
            m_lastChunk.store(frames, std::memory_order_relaxed);
            if (m_callback) m_callback(pcm, nullptr, frames);
        };
        m_waveRt = WaveRtAudio::open(selected ? selected->wasapi : nullptr, std::move(receive), std::move(reference), &m_waveRtOpenFailure, !capture);
        if (m_waveRt) {
            m_frames = m_seenFrames = 0; m_route = m_waveRt->route();
            m_captureMissing = m_captureGap = false; m_captureLost = 0;
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s opened WaveRT direction=%s period=%u",
                       role, capture ? "capture" : "render", m_waveRt->periodFrames());
            return true;
        }
        if (waveRt == WaveRtMode::Preferred) DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s WaveRT unavailable, trying WASAPI", role);
    }
    if (waveRt == WaveRtMode::Required) {
        m_lastResult = MA_NO_DEVICE;
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s WaveRT probe failed reason=%d", role, int(m_waveRtOpenFailure));
        return false;
    }
#else
    (void)reference; (void)waveRt;
#endif
    m_bufferTuning.baseMs = config.periodSizeInFrames && config.sampleRate
        ? unsigned((uint64_t(config.periodSizeInFrames) * 1000 + config.sampleRate - 1) / config.sampleRate) : config.periodSizeInMilliseconds;
    if (m_bufferTuning.requestedMs) {
        config.periodSizeInFrames = 0; config.periodSizeInMilliseconds = m_bufferTuning.requestedMs;
        if (config.wasapi.captureMinimumPeriod) {
            config.wasapi.captureMinimumPeriod = MA_FALSE;
            config.periods = 1; // После XRUN запрашиваем увеличенный событийный период целиком.
        }
    }
    auto* device = new ma_device{};
    config.dataCallback = data;
    config.noFixedSizedCallback = MA_TRUE; // Аппаратные чанки не требуют скрытого накопителя miniaudio.
    config.notificationCallback = notification;
    config.pUserData = this;
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s requested backend=%s rate=%u period_frames=%u period_ms=%u",
               role, ma_get_backend_name(context->backend), config.sampleRate, config.periodSizeInFrames, config.periodSizeInMilliseconds);
    ma_result result = m_lastResult = ma_device_init(context, &config, device);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: %s init failed result=%d", role, result);
        delete device;
        retryLater();
        return false;
    }
    m_device = device;
    m_frames = 0; m_bufferGlitches = 0; m_pendingGlitches = 0; m_glitchReportAt = -5000; m_resizePending = false;
    m_route = 0; m_reportedRoute = 0;
#ifdef _WIN32
    // У выбранного WASAPI-входа MMDevice фиксирован до закрытия, включая уведомления overrun.
    if (context->backend == ma_backend_wasapi && config.deviceType == ma_device_type_capture && selected)
        m_route = WaveRtAudio::endpointRoute(selected->wasapi);
#endif
    m_timingMeasured = false; m_reportedTiming = -1;
    m_seenFrames = 0;
    m_suspended = false;
    audio_diag_label(device, session, role);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s initialized backend=%s rate=%u capture='%s' playback='%s' period=%u/%u",
               role, ma_get_backend_name(context->backend), device->sampleRate, device->capture.name, device->playback.name,
               device->capture.internalPeriodSizeInFrames, device->playback.internalPeriodSizeInFrames);
    const bool isInput = config.deviceType == ma_device_type_capture;
    unsigned frames = isInput ? device->capture.internalPeriodSizeInFrames : device->playback.internalPeriodSizeInFrames;
    unsigned rate = isInput ? device->capture.internalSampleRate : device->playback.internalSampleRate;
    unsigned periods = isInput ? device->capture.internalPeriods : device->playback.internalPeriods;
    m_bufferTuning.begin(m_clock.elapsed(), rate ? (unsigned)((uint64_t(frames) * 1000 + rate - 1) / rate) : 0, periods);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s buffer period=%ums periods=%u adaptive_request=%ums max_request=100ms",
               role, m_bufferTuning.actualMs, m_bufferTuning.periods, m_bufferTuning.requestedMs);
    return true;
}

#ifdef UTUN_PIPEWIRE_CAPTURE
bool AudioDevice::initPipeWireCapture(ma_context* context, const ma_device_id* selected, unsigned channels,
                                      const char* role, Callback callback) {
    if (closing() || !context || !callback) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s cannot probe shared input closing=%d", role, closing());
        return false;
    }
    close();
    ma_device_id node{};
    const auto rc = audio_pipewire_capture_id(context, selected, &node, &m_pipeWireChannels);
    if (rc != MA_SUCCESS) {
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s no matching local PipeWire source result=%d, using PulseAudio", role, rc);
        return false;
    }
    auto input = PipeWireCapture::open(node.pulse, channels,
        [this](const int16_t* pcm, unsigned frames, int64_t first, bool measured, bool gap) {
            m_captureProgress = captureNowUs();
            m_callbackTime = first;
            m_captureEstimate = measured ? first : 0;
            m_timingMeasured = measured;
            if (gap) m_captureGap = true;
            m_lastChunk.store(frames, std::memory_order_relaxed);
            m_callback(pcm, nullptr, frames);
            m_frames.fetch_add(frames, std::memory_order_relaxed);
        });
    if (!input) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s PipeWire capture unavailable, using PulseAudio source=%s", role, node.pulse);
        return false;
    }
    m_pipeWire = std::move(input);
    m_role = role;
    m_callback = std::move(callback);
    m_route = audio_route_key(node.pulse);
    m_frames = 0;
    m_captureAecClockMissing = m_captureMissing = m_captureGap = false;
    m_captureLost = 0;
    m_resizePending = false;
    m_lastResult = MA_SUCCESS;
    return true;
}
#endif

bool AudioDevice::start() {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) {
        m_captureProgress = captureNowUs();
        m_pipeWireStarted = true;
        m_pipeWire->start();
        return true;
    }
#endif
#ifdef __linux__
    if (m_alsaOutput) { m_framesAtStart = m_frames.load(); return m_alsaOutput->start(); }
#endif
#ifdef _WIN32
    if (m_waveRt) {
        if (!startWaveRt()) return false;
        m_framesAtStart = m_frames.load(std::memory_order_relaxed);
        return true;
    }
#endif
    if (!m_device) { m_lastResult = MA_DEVICE_NOT_INITIALIZED; return false; }
    m_progressAt = m_clock.elapsed();
    m_bufferTuning.begin(m_progressAt, m_bufferTuning.actualMs, m_bufferTuning.periods); m_bufferGlitches = 0;
    m_captureGap = false;
    m_captureProgress = captureNowUs();
    ma_result result = m_lastResult = ma_device_start(m_device);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: %s start failed result=%d", m_role, result);
        close();
        retryLater();
        return false;
    }
    // Некоторые backend вызывают data callback ещё внутри ma_device_start, заполняя стартовый буфер.
    m_framesAtStart = m_frames.load(std::memory_order_relaxed);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s started", m_role);
    return true;
}

void AudioDevice::close() {
#ifdef UTUN_PIPEWIRE_CAPTURE
    m_pipeWire.reset();
    m_pipeWireStarted = false;
#endif
#ifdef __linux__
    // До выхода из callback поток микшера может проверять exclusiveOutput().
    if (m_alsaOutput) m_alsaOutput->stop();
    m_alsaOutput.reset();
#endif
    if (m_closeThread.joinable()) m_closeThread.join();
#ifdef _WIN32
    if (m_waveRt) { stopWaveRt(); m_waveRt.reset(); }
#endif
    if (m_device) {
        ma_device_uninit(m_device); /* uninit включает stop/join, в том числе после неудачного start. */
        delete m_device;
        m_device = nullptr;
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s closed", m_role);
    }
    m_callback = {};
    m_route = 0;
}

/* Устройство отсоединено от GUI, но callback хранится до завершения аппаратного потока. */
void AudioDevice::closeAsync() {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) { close(); return; }
#endif
#ifdef __linux__
    if (m_alsaOutput) { close(); return; }
#endif
    if (closing()) return;
#ifdef _WIN32
    if (m_waveRt) { close(); return; }
#endif
    if (m_closeThread.joinable()) m_closeThread.join();
    auto* device = std::exchange(m_device, nullptr);
    if (!device) return;
    m_closeDone.store(false, std::memory_order_release);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s asynchronous close started", m_role);
    try {
        m_closeThread = std::thread([this, device] {
#ifdef _WIN32
            HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(com)) DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: close worker COM init failed HRESULT=0x%08lx", (unsigned long)com);
#endif
            ma_device_uninit(device); delete device; m_callback = {}; m_route = 0;
#ifdef _WIN32
            if (SUCCEEDED(com)) CoUninitialize();
#endif
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s asynchronous close completed", m_role);
            m_closeDone.store(true, std::memory_order_release);
        });
    } catch (const std::system_error& error) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: %s close worker failed: %s", m_role, error.what());
        m_device = device; close(); m_closeDone.store(true, std::memory_order_release);
    }
}

bool AudioDevice::captureTimedOut() const {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) return m_pipeWireStarted && captureNowUs() - m_captureProgress.load() >= 1000000;
#endif
#ifdef _WIN32
    if (m_waveRt) return m_waveRtCaptureChannels && captureNowUs() - m_captureProgress.load() >= 1000000;
#endif
    return m_device && m_device->type == ma_device_type_capture && captureNowUs() - m_captureProgress.load() >= 1000000;
}

void AudioDevice::pause() {
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) { close(); return; }
#endif
#ifdef __linux__
    if (m_alsaOutput) { close(); return; }
#endif
#ifdef _WIN32
    if (m_waveRt) { stopWaveRt(); return; }
#endif
    if (!m_device) return;
    ma_result result = ma_device_stop(m_device);
#ifdef __linux__
    if (result == MA_SUCCESS) m_alsaJitter.reset();
#endif
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: %s pause failed result=%d", m_role, result);
        close();
    }
}

void AudioDevice::data(ma_device* device, void* out, const void* in, ma_uint32 frames) {
    auto* self = static_cast<AudioDevice*>(device->pUserData);
    int valid = 0;
    bool capture = device->type == ma_device_type_capture;
    int64_t time = audio_stream_frame_time(device, frames, &valid);
    int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!time) time = capture ? now - (int64_t)frames * 1000000 / device->sampleRate : now;
    self->m_callbackTime.store(time, std::memory_order_relaxed);
    self->m_timingMeasured.store(valid, std::memory_order_relaxed);
    if (capture) {
#ifdef __linux__
        if (device->pContext->backend == ma_backend_alsa && device->alsa.captureRingFrames) {
            // Один аппаратный проход может породить несколько callback конвертера. Снимаем значение только один раз.
            const auto queued = std::exchange(device->alsa.captureQueuedFrames, 0u);
            if (queued) self->m_alsaJitter.sample(now, int(queued));
        }
#endif
        const auto estimate = audio_stream_capture_estimate(device, frames);
        self->m_captureEstimate.store(estimate, std::memory_order_relaxed);
        self->m_captureAecClockMissing.store(device->pContext->backend == ma_backend_wasapi && !estimate, std::memory_order_relaxed);
    }
#ifndef _WIN32
    uint64_t route = audio_stream_route(device, capture);
#ifdef __linux__
    if (!route && capture && device->pContext->backend == ma_backend_alsa && self->m_bufferSelected)
        route = audio_route_key(self->m_bufferDeviceId.alsa);
#endif
    if (route != self->m_route.exchange(route, std::memory_order_relaxed)) audio_stream_log_route(device, capture);
#endif
    self->m_captureMissing.store(audio_stream_capture_missing(device), std::memory_order_relaxed);
    if (capture && in && frames && !self->m_captureMissing.load(std::memory_order_relaxed)) self->m_captureProgress = now;
    self->m_lastChunk.store(frames, std::memory_order_relaxed);
    if (self->m_callback) self->m_callback(in, out, frames);
    self->m_frames.fetch_add(frames, std::memory_order_relaxed);
}

void AudioDevice::notification(const ma_device_notification* event) {
    auto* self = static_cast<AudioDevice*>(event->pDevice->pUserData);
    if (event->type == ma_device_notification_type_interruption_began) self->m_suspended = true;
    if (event->type == ma_device_notification_type_interruption_ended) self->m_suspended = false;
    if (event->type == ma_device_notification_type_capture_overrun) {
        self->m_captureGap.store(true, std::memory_order_relaxed);
#ifdef __linux__
        // ma_device_recover_capture__alsa уведомляет синхронно в потоке чтения.
        if (event->pDevice->pContext->backend == ma_backend_alsa) self->m_alsaJitter.reset();
#endif
    }
    if (event->type == ma_device_notification_type_playback_underrun) self->m_playbackGap.store(true, std::memory_order_relaxed);
    if (event->type == ma_device_notification_type_capture_overrun || event->type == ma_device_notification_type_playback_underrun)
        self->m_bufferGlitches.fetch_add(1, std::memory_order_relaxed);
}

bool AudioDevice::needsRecovery(bool* defaultChanged) {
    if (defaultChanged) *defaultChanged = false;
#ifdef UTUN_PIPEWIRE_CAPTURE
    if (m_pipeWire) {
        m_pipeWire->report();
        if (started() && !captureTimedOut()) { m_retryDelay = 250; return false; }
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s recovering PipeWire input healthy=%d idle_us=%lld", m_role,
                   m_pipeWire->healthy(), (long long)(captureNowUs() - m_captureProgress.load()));
        return true;
    }
#endif
#ifdef __linux__
    if (m_alsaOutput) { m_alsaOutput->report(); return !m_alsaOutput->healthy.load(); }
#endif
#ifdef _WIN32
    if (initialized() && m_bufferBackend == ma_backend_wasapi && m_waveRtSettingAtOpen != wavert_enabled()) {
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s reopening after WaveRT setting changed enabled=%d", m_role, wavert_enabled());
        return true;
    }
    if (m_waveRt) {
        const auto state = m_waveRt->state();
        if (!m_waveRtCaptureChannels && state.underrun) m_playbackGap.store(true, std::memory_order_relaxed);
        if (m_waveRt->defaultChanged()) {
            if (defaultChanged) *defaultChanged = true;
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: %s reopening WaveRT on the new default endpoint", m_role);
            return true;
        }
        return !m_waveRtStarted || !state.healthy || (!m_waveRtCaptureChannels && !m_feeding);
    }
#endif
    if (!m_device) return false;
    uint64_t frames = m_frames.load(std::memory_order_relaxed);
    uint64_t route = m_route.load();
    int measured = m_timingMeasured.load();
    if (frames && (route != m_reportedRoute || measured != m_reportedTiming)) {
        DEBUG_INFO(DEBUG_CATEGORY_AEC, "audio: %s timing=%s physical_route=%016llx", m_role,
                   measured ? "backend-snapshot" : "callback-estimate", (unsigned long long)route);
        m_reportedRoute = route; m_reportedTiming = measured;
    }
    qint64 now = m_clock.elapsed();
    if (frames != m_seenFrames || m_suspended.load()) {
        m_seenFrames = frames;
        m_progressAt = now;
        if (frames) m_retryDelay = 250;
    }
    bool stopped = ma_device_get_state(m_device) == ma_device_state_stopped;
    unsigned glitches = m_bufferGlitches.exchange(0, std::memory_order_relaxed);
    auto result = m_suspended.load() || stopped ? AudioBufferTuning::Unchanged : m_bufferTuning.observe(now, glitches);
    m_pendingGlitches += glitches;
    if (m_pendingGlitches && (result != AudioBufferTuning::Unchanged || now - m_glitchReportAt >= 5000)) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s backend glitches=%llu period=%ums periods=%u action=%s requested_period=%ums",
                   m_role, (unsigned long long)m_pendingGlitches, m_bufferTuning.actualMs, m_bufferTuning.periods,
                   result == AudioBufferTuning::Increase ? "increase-buffer" : result == AudioBufferTuning::Limit ? "buffer-limit" : "observe",
                   m_bufferTuning.requestedMs);
        m_pendingGlitches = 0; m_glitchReportAt = now;
    }
    if (result == AudioBufferTuning::Increase) { m_resizePending = true; return true; }
    if (!stopped && now - m_progressAt < 1000) return false;
    DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s recovery reason=%s idle=%lldms frames=%llu suspended=%d",
               m_role, stopped ? "stopped" : "no-progress", (long long)(now - m_progressAt),
               (unsigned long long)frames, m_suspended.load());
    return true;
}

bool AudioDevice::retryReady() const { return !initialized() && !closing() && m_clock.elapsed() >= m_retryAt; }
void AudioDevice::retryLater() {
    if (m_resizePending) { m_resizePending = false; m_retryAt = m_clock.elapsed(); m_retryDelay = 250; return; }
    m_retryAt = m_clock.elapsed() + m_retryDelay;
    DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s retry in %dms", m_role, m_retryDelay);
    m_retryDelay = std::min(m_retryDelay * 2, 2000);
}
void AudioDevice::retryNow() { m_retryAt = 0; m_retryDelay = 250; }

#ifdef _WIN32
bool AudioDevice::startWaveRt() {
    if (m_waveRtStarted) return true;
    m_captureLost = 0; m_captureGap = false; m_captureProgress = captureNowUs();
    m_waveRtStarted = m_waveRt->start();
    if (!m_waveRtStarted) { close(); retryLater(); return false; }
    if (m_waveRtCaptureChannels) return true;
    m_feederStop = reinterpret_cast<intptr_t>(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (m_feederStop) {
        m_feeding = true;
        try {
            m_waveRtFeeder = std::thread([this] {
                DWORD task = 0;
                HANDLE priority = AvSetMmThreadCharacteristicsW(L"Audio", &task);
                if (!priority) DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s WaveRT feeder MMCSS error=%lu", m_role, GetLastError());
                HANDLE events[] = {reinterpret_cast<HANDLE>(m_feederStop), reinterpret_cast<HANDLE>(m_waveRt->event())};
                std::array<float, 512> pcm{};
                unsigned length = 0, offset = 0;
                unsigned generation = 0;
                uint64_t blockFirst = 0;
                int64_t previousWake = 0, maxWakeGap = 0, maxMixUs = 0, reportAt = captureNowUs();
                while (m_feeding) {
                    const auto wake = captureNowUs();
                    if (previousWake) maxWakeGap = std::max(maxWakeGap, wake - previousWake);
                    previousWake = wake;
                    auto state = m_waveRt->state();
                    if (!state.healthy) break;
                    m_waveRtRingFrames.store(state.ringFrames, std::memory_order_relaxed);
                    m_waveRtTargetFrames.store(state.targetFrames, std::memory_order_relaxed);
                    if (generation != state.generation) {
                        offset = length = 0; generation = state.generation;
                        blockFirst = state.firstFrame;
                        m_waveRtGeneration.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (state.underrun) m_playbackGap.store(true, std::memory_order_relaxed);
                    const auto firstUs = state.nextUs ? state.nextUs : captureNowUs() + int64_t(state.queued + state.period) * 1000 / 48;
                    // Диспетчер мог пропустить часть блока, пока callback готовил его или ждал места в FIFO.
                    if (state.firstFrame > blockFirst + offset)
                        offset = unsigned(std::min<uint64_t>(length, state.firstFrame - blockFirst));
                    unsigned written = 0;
                    // Диспетчер может освободить два кванта одним событием.
                    for (unsigned block = 0; block < 2 && written < state.writable && m_feeding; ++block) {
                        if (offset == length) {
                            if (!m_callback) break;
                            m_callbackTime = firstUs + int64_t(written) * 1000 / 48;
                            const auto nextFrame = state.firstFrame + written;
                            m_callbackMissedFrames = nextFrame - (blockFirst + length);
                            blockFirst = nextFrame;
                            m_timingMeasured = false;
                            offset = 0; length = std::min(state.writable - written, state.period);
                            const auto begin = captureNowUs();
                            m_callback(nullptr, pcm.data(), length);
                            maxMixUs = std::max(maxMixUs, captureNowUs() - begin);
                        }
                        const auto available = std::min(length - offset, state.writable - written);
                        const auto accepted = m_waveRt->write(pcm.data() + 2 * offset, available, generation, blockFirst + offset);
                        m_frames.fetch_add(accepted, std::memory_order_relaxed);
                        offset += accepted; written += accepted;
                        if (accepted < available) break;
                    }
                    if (wake - reportAt >= 1000000) {
                        char message[160];
                        std::snprintf(message, sizeof(message), "WaveRT: feeder generation=%u wake_gap_max_us=%lld mix_max_us=%lld queued_frames=%u",
                                      generation, (long long)maxWakeGap, (long long)maxMixUs, state.queued);
                        audio_diag_log(this, 3, message);
                        reportAt = wake; maxWakeGap = maxMixUs = 0;
                    }
                    m_waveRt->drainReference();
                    if (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_FAILED) {
                        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: %s WaveRT feeder wait failed error=%lu", m_role, GetLastError());
                        break;
                    }
                }
                if (priority) AvRevertMmThreadCharacteristics(priority);
                m_feeding = false;
            });
            return true;
        } catch (const std::system_error& error) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: %s WaveRT feeder startup: %s", m_role, error.what());
        }
    } else DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: %s WaveRT feeder creation failed error=%lu", m_role, GetLastError());
    close(); retryLater(); return false;
}

void AudioDevice::stopWaveRt() {
    m_feeding = false;
    if (m_feederStop) SetEvent(reinterpret_cast<HANDLE>(m_feederStop));
    if (m_waveRtFeeder.joinable()) m_waveRtFeeder.join();
    if (m_feederStop) { CloseHandle(reinterpret_cast<HANDLE>(m_feederStop)); m_feederStop = 0; }
    if (m_waveRtStarted) m_waveRt->stop();
    m_waveRtStarted = false;
}
#endif

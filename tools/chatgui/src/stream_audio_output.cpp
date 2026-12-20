#ifdef _WIN32
#include "platform_compat.h"
#include <avrt.h>
#elif defined(__linux__)
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <cerrno>
#endif
#include "stream_audio_output.h"
#include "../../../lib/debug_config.h"
extern "C" {
#include "../../../src/stream/stream_playback_audio.h"
}
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <system_error>

namespace {
int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t micros(uint64_t frames) { return (int64_t)(frames * 1000 / 48); }
unsigned framesAt(int64_t us) { return (unsigned)(std::clamp<int64_t>(us, 0, 60000000) * 48 / 1000); }
}

StreamAudioOutput::~StreamAudioOutput() { stop(); closeWake(); }

int64_t StreamAudioOutput::startPts(int64_t key, int64_t livePts, unsigned reserve) {
    return livePts < 0 ? key : std::max(key, livePts - micros(reserve));
}

unsigned StreamAudioOutput::deviceLimit(const struct stream_audio_device_state& state) const {
    return state.prebuffer ? state.capacity : std::min(state.deadline ? m_deadlineDepth : m_target, state.capacity);
}

unsigned StreamAudioOutput::effectiveTargetFrames(unsigned selected) const {
    return std::max({selected, audio_path::reserve(), m_wasapiReserveFloor.load(std::memory_order_relaxed)});
}

unsigned StreamAudioOutput::initialFrames(const struct stream_audio_device_state& state) const {
    // Полный выход не должен останавливать декодер. Оставляем один период готового PCM
    // поверх очереди устройства, чтобы следующий callback не ждал декодирования.
    if (state.wasapi_shared) return deviceLimit(state) + std::max(1u, state.period);
    if (state.prebuffer) return std::max(state.prebuffer, state.period);
    // WaveRT готовит ещё одну порцию поверх DMA и своей очереди микширования.
    if (state.mixed) return state.capacity + state.period;
    if (state.deadline) return m_deadlinePcmReserve + deviceLimit(state);
    return std::max(1u, std::min(deviceLimit(state), state.period));
}

bool StreamAudioOutput::start(uint64_t id, ma_backend backend, const ma_device_id* device, Process process, Available available,
                              Reference reference, Timing timing, Diagnostic diagnostic, bool preferAlsa) {
    if (m_wake < 0) {
#ifdef _WIN32
        if (HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr)) m_wake = reinterpret_cast<intptr_t>(handle);
#elif defined(__linux__)
        m_wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#endif
    }
    if (m_wake < 0) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio wake initialization failed id=%llu", (unsigned long long)id); return false; }
    unsigned target = 40 * framesPerMs;
    // Диагностический прогон одинакового потока с несколькими лимитами до выбора рабочего значения.
    if (const char* env = std::getenv("UTUN_STREAM_OUTPUT_MS")) {
        char* end = nullptr;
        long ms = std::strtol(env, &end, 10);
        if (*env && !*end && ms >= 5 && ms <= 40) target = (unsigned)ms * framesPerMs;
        else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio invalid UTUN_STREAM_OUTPUT_MS='%s'", env);
    }
    {
        std::lock_guard guard(m_routeLock);
        m_pendingRoute = Route{id, backend, device ? std::optional<ma_device_id>(*device) : std::nullopt, target, preferAlsa,
            std::move(process), std::move(available), std::move(reference), std::move(timing), std::move(diagnostic)};
        m_suspended = false; m_reset = true; m_run = true;
    }
    if (m_thread.joinable()) { m_routeWake.notify_one(); wake(); return true; }
    try { m_thread = std::thread(&StreamAudioOutput::run, this); }
    catch (const std::system_error& error) {
        m_run = false;
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio worker start failed id=%llu: %s", (unsigned long long)id, error.what());
        return false;
    }
    return true;
}

void StreamAudioOutput::suspend() {
    {
        std::lock_guard guard(m_routeLock);
        m_suspended = true; m_pendingRoute.reset(); m_reset = true;
    }
    wake();
}

void StreamAudioOutput::stop() {
    {
        std::lock_guard guard(m_routeLock);
        m_run = false; m_pendingRoute.reset();
    }
    m_routeWake.notify_one(); wake();
    if (m_thread.joinable()) m_thread.join();
}

void StreamAudioOutput::closeWake() {
    intptr_t wake = m_wake.exchange(-1);
    if (wake < 0) return;
#ifdef _WIN32
    CloseHandle(reinterpret_cast<HANDLE>(wake));
#elif defined(__linux__)
    close((int)wake);
#endif
}

void StreamAudioOutput::wake() {
    intptr_t wake = m_wake.load(std::memory_order_relaxed);
    if (wake < 0) return;
#ifdef _WIN32
    if (!SetEvent(reinterpret_cast<HANDLE>(wake))) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio wake error=%lu", GetLastError());
#elif defined(__linux__)
    uint64_t ready = 1;
    ssize_t result;
    do { result = write((int)wake, &ready, sizeof(ready)); } while (result < 0 && errno == EINTR);
    if (result < 0 && errno != EAGAIN) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio wake errno=%d", errno);
#endif
}

void StreamAudioOutput::reset() { m_reset = true; wake(); }

void StreamAudioOutput::deferDeadline() {
    ++m_deadlineLockMisses;
    m_deadlineAt = nowUs() + 125;
}

void StreamAudioOutput::planDeadline(int64_t now, unsigned queued, unsigned target, bool ready) {
    if (!queued && !ready) { m_deadlineAt = 0; m_waitMs = 20; return; }
    const unsigned threshold = ready ? target - std::min(target, (unsigned)STREAM_ALSA_DEADLINE_QUANTUM) : 0;
    const auto until = queued > threshold ? micros(queued - threshold) : 0;
    m_deadlineAt = now + std::max<int64_t>(125, until - 80);
}

void StreamAudioOutput::deviceFailed() {
#ifdef __linux__
    if (m_deadlineDepth && m_preferAlsa) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct ALSA deadline failed id=%llu, switching to configured output", (unsigned long long)m_viewer);
        m_preferAlsa = false;
    }
#endif
    m_capacityFrames.store(0, std::memory_order_relaxed);
    m_available(false); reset();
}

void StreamAudioOutput::clear() {
    m_capacityFrames.store(0, std::memory_order_relaxed);
    m_wasapiReserveFloor = 0;
    if (m_emptyWithPcm) DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio empty device episode ended on close id=%llu observed_us=%lld",
                                 (unsigned long long)m_viewer, (long long)(nowUs() - m_emptyWithPcm));
    stream_audio_device_close(m_device); m_device = nullptr;
    m_position = {}; m_started = m_needStart = false; m_endAt = m_emptyWithPcm = m_lastWrite = 0; clearGap();
    m_lastWake = m_previousWake = 0; m_clockBase = -1; m_gain = 0;
    m_referenceEnd = m_statsAt = m_maxWakeGap = 0; m_writeNoProgress = 0;
    m_pulseReferenceRead = 0;
    for (unsigned i = 0; i < m_markerCount; ++i) m_timing(m_markers[i].timing);
    m_markerCount = 0; m_recovery = {};
    m_pulseTimingKnown = false;
    m_suspectAt = m_suspectUntil = 0;
    m_deadlineDepth = m_deadlineLockMisses = 0; m_deadlineAt = 0;
    m_deadlinePcmReserve = STREAM_ALSA_DEADLINE_RING;
    m_selectedFrames = m_effectiveFrames = 0; m_catchup = startup; m_floorHistory = {}; m_refilling = false;
    m_pcmHistory = {}; m_prepare = {}; m_gap.reset(true);
    m_deviceRefilledAt = 0;
    m_envelope = {}; m_eofFade = m_fadedTail = 0; m_resume = continuous; m_refillDrained = false;
    m_localEnd = 0; m_sourceGap = false;
}

void StreamAudioOutput::run() {
    unsigned retryMs = 250;
    while (m_run) {
        {
            std::unique_lock guard(m_routeLock);
            m_routeWake.wait(guard, [this] { return !m_run || !m_suspended; });
            if (!m_run) break;
            m_reset = false;
            if (m_pendingRoute) {
                auto route = std::move(*m_pendingRoute); m_pendingRoute.reset();
                m_viewer = route.viewer; m_backend = route.backend; m_target = route.target;
                m_selected = route.device.has_value();
                if (m_selected) m_id = *route.device;
#ifdef __linux__
                m_preferAlsa = route.preferAlsa;
#endif
                m_process = std::move(route.process); m_available = std::move(route.available); m_reference = std::move(route.reference);
                m_timing = std::move(route.timing); m_diagnostic = std::move(route.diagnostic);
                m_initialReserve = 0; retryMs = 250;
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio route applied id=%llu backend=%s selected=%d",
                    (unsigned long long)m_viewer, ma_get_backend_name(m_backend), m_selected);
            }
        }
        m_hasActual = m_selected;
        m_activeBackend = m_backend;
#ifdef __linux__
        if (m_preferAlsa) {
            m_device = stream_audio_device_open_alsa_deadline(m_backend, m_hasActual ? &m_id : nullptr, m_wake, nullptr);
            if (m_device) m_activeBackend = ma_backend_alsa;
            else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct ALSA deadline unavailable id=%llu, opening configured output",
                            (unsigned long long)m_viewer);
        }
#endif
        if (!m_device) m_device = stream_audio_device_open(m_backend, m_hasActual ? &m_id : nullptr, m_target, m_wake);
        if (!m_device && m_selected && m_run && !m_reset) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio selected output unavailable id=%llu, opening default", (unsigned long long)m_viewer);
            m_hasActual = false;
            m_device = stream_audio_device_open(m_backend, nullptr, m_target, m_wake);
        }
        if (!m_run || m_reset) { clear(); continue; }
        if (!m_device) {
            m_available(false);
            const int64_t retryAt = nowUs() + retryMs * 1000;
            while (m_run && !m_reset && nowUs() < retryAt) {
#ifdef _WIN32
                WaitForSingleObject(reinterpret_cast<HANDLE>(m_wake.load()), retryMs);
#elif defined(__linux__)
                struct pollfd fd = {(int)m_wake.load(), POLLIN, 0};
                poll(&fd, 1, std::max(0, (int)((retryAt - nowUs()) / 1000)));
                uint64_t events;
                if (read(fd.fd, &events, sizeof(events)) < 0 && errno != EAGAIN && errno != EINTR)
                    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio retry wake errno=%d", errno);
#else
                std::this_thread::sleep_for(std::chrono::milliseconds(retryMs));
#endif
            }
            retryMs = std::min(retryMs * 2, 2000u); continue;
        }
        retryMs = 250;
        auto state = stream_audio_device_state(m_device);
        m_deadlineDepth = state.deadline ? STREAM_ALSA_DEADLINE_TARGET : 0;
        if (state.deadline && state.error) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct ALSA deadline initial snapshot failed id=%llu error=%d",
                        (unsigned long long)m_viewer, state.error);
            deviceFailed(); clear(); continue;
        }
#ifdef __linux__
        const int slack = state.deadline ? prctl(PR_GET_TIMERSLACK, 0UL, 0UL, 0UL, 0UL) : 0;
        if (state.deadline && (slack < 0 || prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL) != 0))
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct ALSA deadline timerslack unavailable id=%llu errno=%d", (unsigned long long)m_viewer, errno);
#endif
#ifdef _WIN32
        DWORD task = 0;
        const bool audioThread = state.mixed || state.wasapi_shared;
        HANDLE priority = audioThread ? AvSetMmThreadCharacteristicsW(L"Audio", &task) : nullptr;
        if (audioThread && !priority) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio Windows output MMCSS error=%lu", GetLastError());
#endif
        m_initialReserve = initialFrames(state);
        m_wasapiReserveFloor = state.wasapi_shared ? m_initialReserve.load() : 0;
        m_capacityFrames.store(state.error ? 0 : state.capacity, std::memory_order_relaxed);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio opened id=%llu backend=%s route=%s selected=%d requested_frames=%u "
                   "capacity=%u period=%u prebuffer=%u initial_reserve=%u deadline_target_frames=%u",
                   (unsigned long long)m_viewer, ma_get_backend_name(m_activeBackend), state.route ? state.route : "?", m_hasActual,
                   state.deadline ? (unsigned)STREAM_ALSA_DEADLINE_RING : m_target, state.capacity, state.period, state.prebuffer,
                   m_initialReserve.load(), m_deadlineDepth);
        if (m_run && !m_reset) m_available(true);
        while (m_run && !m_reset) {
            m_previousWake = m_lastWake; m_lastWake = nowUs();
            m_watch = false; m_waitMs = 20; m_deadlineAt = 0;
            m_process(*this);
            if (m_reset || !m_run) break;
#ifdef __linux__
            if (m_deadlineAt) {
                const int64_t delay = std::max<int64_t>(0, m_deadlineAt - nowUs());
                const timespec timeout{delay / 1000000, delay % 1000000 * 1000};
                pollfd fd{(int)m_wake.load(), POLLIN, 0};
                const int result = ppoll(&fd, 1, &timeout, nullptr);
                if (result > 0) stream_audio_device_wait(m_device, 0, 0); // Забрать eventfd.
                else if (result < 0 && errno != EINTR) {
                    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct ALSA deadline wait failed id=%llu errno=%d",
                                (unsigned long long)m_viewer, errno);
                    deviceFailed();
                }
                continue;
            }
#endif
            stream_audio_device_wait(m_device, m_waitMs, m_watch);
        }
#ifdef __linux__
        if (slack > 0 && prctl(PR_SET_TIMERSLACK, (unsigned long)slack, 0UL, 0UL, 0UL) != 0)
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct ALSA deadline timerslack restore failed id=%llu errno=%d", (unsigned long long)m_viewer, errno);
#endif
#ifdef _WIN32
        if (priority) AvRevertMmThreadCharacteristics(priority);
#endif
        clear();
    }
    if (m_available) m_available(false);
}

void StreamAudioOutput::clearGap() {
    m_gapAt = m_gapReadyAt = m_gapFirstWrite = 0;
}

void StreamAudioOutput::setCatchup(Catchup reason) {
    m_position.catchup = reason == live;
    if (m_catchup == reason) return;
    m_catchup = reason;
    const char* names[] = {"startup", "end", "refill", "gap", "unknown_timing", "envelope", "live"};
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "direct audio catchup gate id=%llu allowed=%d reason=%s device_frames=%u input_limit_frames=%u",
                (unsigned long long)m_viewer, m_position.catchup, names[reason], m_position.deviceFrames, m_position.inputLimit);
}

void StreamAudioOutput::reportGap(stream_playback_audio* audio, int64_t now, bool confirmed) {
    const unsigned missing = framesAt(now - m_gapAt);
    const int64_t inputUs = std::max<int64_t>(0, m_gapReadyAt - m_gapAt);
    m_position.silence += missing; m_position.gaps++;
    stream_playback_audio_report_hole(audio, missing);
    if (m_diagnostic) {
        m_recovery = {STREAM_LATENCY_AUDIO_RECOVERED, (uint64_t)now, (uint64_t)(now - m_gapAt),
                      (uint64_t)m_gapReadyAt, (uint64_t)m_gapFirstWrite, missing, inputUs ? 1 : m_gapReadyAt ? 2 : 0};
        m_recoveryFrame = stream_playback_audio_written(audio);
        if (confirmed) { m_diagnostic(m_recovery); m_recovery = {}; }
    } else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio resumed id=%llu gap_us=%lld silence_frames=%u cause=%s faded_tail_frames=%u "
               "empty_at_us=%lld pcm_at_us=%lld first_write_at_us=%lld resumed_at_us=%lld input_gap_us=%lld "
               "after_pcm_us=%lld",
               (unsigned long long)m_viewer, (long long)(now - m_gapAt), missing,
               inputUs ? "source" : m_gapReadyAt ? "output" : "unknown", m_fadedTail,
               (long long)m_gapAt, (long long)m_gapReadyAt, (long long)m_gapFirstWrite, (long long)now, (long long)inputUs,
               (long long)(now - std::max(m_gapAt, m_gapReadyAt)));
    clearGap();
}

void StreamAudioOutput::publishTiming(const struct stream_audio_device_state& state, uint64_t played, bool pulse) {
    if (!m_markerCount) return;
    const uint64_t now = stream_latency_now();
    const bool native = pulse || (state.route && std::strcmp(state.route, "null") && (state.played >= 0 || m_activeBackend == ma_backend_alsa));
    unsigned keep = 0;
    for (unsigned i = 0; i < m_markerCount; i++) {
        auto& m = m_markers[i];
        const uint64_t age = now - m.timing.written;
        if (!native || state.underrun || age > 2000000) { m_timing(m.timing); continue; }
        if ((pulse ? state.consumed_at && m.frame < state.consumed : state.queue_known && m.frame < played)) {
            int64_t at = pulse ? state.consumed_at - micros(state.consumed - m.frame) : (int64_t)now - micros(played - m.frame);
            if (at <= (int64_t)now) {
                if (at >= (int64_t)m.timing.written) {
                    m.timing.output = at;
                    m.timing.output_estimated = pulse || state.played < 0 || m_clockBase < 0;
                }
                m_timing(m.timing); continue;
            }
        }
        m_markers[keep++] = m;
    }
    m_markerCount = keep;
}

/* PCM для AEC получает время после чтения сервером. Непрочитанный хвост остаётся до следующего снимка. */
void StreamAudioOutput::publishPulseReference(const struct stream_audio_device_state& state, uint64_t written) {
    const uint64_t consumed = std::min(written, state.consumed);
    if (!m_reference || !state.consumed_at || consumed <= m_pulseReferenceRead) return;
    const uint64_t boundary = state.underrun_frame >= 0 ? (uint64_t)state.underrun_frame : 0;
    if (m_pulseReferenceRead < boundary && boundary < consumed) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio AEC timing crossed underrun id=%llu unanchored_frames=%llu",
                   (unsigned long long)m_viewer, (unsigned long long)(boundary - m_pulseReferenceRead));
        m_pulseReferenceRead = boundary;
    }
    constexpr unsigned channels = 2;
    const unsigned capacity = m_pulseReference.size() / channels;
    const int64_t first = state.consumed_at - micros(consumed - m_pulseReferenceRead);
    const int64_t start = std::max(m_referenceEnd, first);
    const uint64_t begin = m_pulseReferenceRead;
    while (m_pulseReferenceRead < consumed) {
        const unsigned offset = (unsigned)(m_pulseReferenceRead % capacity);
        const unsigned frames = (unsigned)std::min<uint64_t>(capacity - offset, consumed - m_pulseReferenceRead);
        m_reference(m_hasActual, m_pulseReference.data() + offset * channels, frames, start + micros(m_pulseReferenceRead - begin), false);
        m_pulseReferenceRead += frames;
    }
    m_referenceEnd = start + micros(consumed - begin);
}

void StreamAudioOutput::savePulseReference(uint64_t written, unsigned accepted) {
    constexpr unsigned channels = 2;
    const unsigned capacity = m_pulseReference.size() / channels;
    if (written + accepted - m_pulseReferenceRead > capacity) {
        const auto firstKept = written + accepted - capacity;
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio AEC timing backlog id=%llu dropped_frames=%llu",
                   (unsigned long long)m_viewer, (unsigned long long)(firstKept - m_pulseReferenceRead));
        m_pulseReferenceRead = firstKept;
    }
    const unsigned offset = (unsigned)(written % capacity);
    const unsigned first = std::min(accepted, capacity - offset);
    std::memcpy(m_pulseReference.data() + offset * channels, m_pcm.data(), first * channels * sizeof(int16_t));
    if (first < accepted)
        std::memcpy(m_pulseReference.data(), m_pcm.data() + first * channels, (accepted - first) * channels * sizeof(int16_t));
}

StreamAudioOutput::Position StreamAudioOutput::render(stream_playback_audio* audio, int64_t now, bool present, bool ended, float volume,
                                                       int64_t livePts, unsigned targetFrames, int64_t holdUs) {
    m_position.catchup = false;
    if (!audio || !present) { m_gap.reset(); m_prepare = {}; return m_position; }
    if (!m_started) m_gap.reset();
    // Сначала разобрать накопившееся событие underrun, если поток проснулся уже после опустошения.
    if (m_started && m_endAt && now >= m_endAt) stream_audio_device_wait(m_device, 0, 0);
    const auto state = stream_audio_device_state(m_device);
    if (state.error) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio snapshot failed id=%llu backend=%s error=%d",
                    (unsigned long long)m_viewer, ma_get_backend_name(m_activeBackend), state.error);
        deviceFailed(); return m_position;
    }
    if (state.capacity != capacityFrames()) m_capacityFrames.store(state.capacity, std::memory_order_relaxed);

    const bool pulse = state.prebuffer != 0;
    const bool deadline = state.deadline != 0;
    const unsigned ready = stream_playback_audio_buffered(audio);
    if (deadline && !m_started && ready) {
        stream_playback_audio_tail tail{};
        if (stream_playback_audio_get_tail(audio, &tail))
            m_deadlinePcmReserve = std::max(m_deadlinePcmReserve, framesAt(tail.packet_us) + 5 * framesPerMs);
    }
    const int64_t wakeGap = m_previousWake ? now - m_previousWake : 0;
    m_maxWakeGap = std::max(m_maxWakeGap, wakeGap);
    const uint64_t written = stream_playback_audio_written(audio);
    const unsigned target = deviceLimit(state);
    const unsigned quantum = deadline ? (unsigned)STREAM_ALSA_DEADLINE_QUANTUM : std::max(1u, std::min(target, state.period));
    const unsigned initial = initialFrames(state);
    m_position.draining = pulse && ended;
    if (pulse && m_started && m_pulseTimingKnown != bool(state.queue_known)) {
        if (m_diagnostic && !state.queue_known) m_diagnostic({STREAM_LATENCY_DEVICE_TIMING_LOST, stream_latency_now(), 0, 0, 0, 0, 0});
        DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio timing id=%llu known=%d writable_frames=%u queued_frames=%u "
                    "consumed_frames=%llu written_frames=%llu",
                    (unsigned long long)m_viewer, state.queue_known, state.writable, state.queued,
                    (unsigned long long)state.consumed, (unsigned long long)written);
        m_pulseTimingKnown = state.queue_known;
    }
    if (now > m_suspectUntil) m_suspectAt = 0;
    if (!pulse && m_started && !m_gapAt && m_endAt && now - m_endAt >= 1000 && wakeGap >= micros(quantum)) {
        // Сохранить срок старой порции до первой записи после простоя.
        if (!m_suspectAt) m_suspectAt = m_endAt;
        m_suspectUntil = now + std::max<int64_t>(20000, micros(quantum * 2));
    }
    const unsigned queued = pulse ? state.queued : state.underrun ? 0 : state.queue_known ? state.queued
        : std::max(state.queued, framesAt(m_endAt - now));
    unsigned liveQueued = (unsigned)std::min<uint64_t>(queued, written);
    uint64_t played = written - liveQueued;
    if (pulse) {
        const uint64_t consumed = std::min(written, state.consumed);
        m_position.playLimit = consumed;
        const auto tail = framesAt(state.consumed_at - now);
        played = consumed - std::min<uint64_t>(consumed, tail);
        publishPulseReference(state, written);
    } else if (deadline) {
        played = written - std::min<uint64_t>(written, std::max(liveQueued, state.output_delay));
    } else if (state.played >= 0 && m_clockBase >= 0) {
        played = (uint64_t)std::clamp<int64_t>(state.played - m_clockBase, 0, (int64_t)written);
        liveQueued = (unsigned)(written - played);
    }
    publishTiming(state, played, pulse);
    if (m_recovery.at && !state.underrun && state.queue_known && played > m_recoveryFrame) {
        uint64_t at = stream_latency_now() - micros(played - m_recoveryFrame);
        if (at >= m_recovery.at) { m_recovery.duration += at - m_recovery.at; m_recovery.at = at; }
        m_diagnostic(m_recovery); m_recovery = {};
    }
    const unsigned effective = effectiveTargetFrames(targetFrames);
    if (m_effectiveFrames != effective) m_floorHistory = {};
    if (state.queue_known) {
        m_position.frames = std::max(m_position.frames, played);
        m_position.playedPts = stream_playback_audio_position(audio, m_position.frames);
        if (livePts >= 0 && m_position.playedPts >= 0)
            m_floorHistory.observe(now, livePts - m_position.playedPts - micros(effective));
    }
    const auto floorAge = m_floorHistory.age(now);
    if (stream_catchup::recently_low(m_position.floorAgeUs) != stream_catchup::recently_low(floorAge))
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "direct audio catchup history id=%llu live_pts=%lld played_pts=%lld target_us=%lld floor_age_us=%lld",
                    (unsigned long long)m_viewer, (long long)livePts, (long long)m_position.playedPts,
                    (long long)micros(effective), (long long)floorAge);
    m_position.floorAgeUs = floorAge;
    m_position.deviceFrames = liveQueued;
    // У WASAPI clock считает также PCM, уже ушедший из клиентской очереди в аудиодвижок.
    // Для дозаполнения запаса используем GetCurrentPadding, а clock оставляем для позиции и PTS.
    const unsigned queuedForReserve = state.wasapi_shared ? (unsigned)std::min<uint64_t>(queued, written) : liveQueued;
    const uint64_t queueStart = written - queuedForReserve;
    const unsigned localQueued = queueStart < m_localEnd ? stream_playback_audio_local_after(audio, queueStart) : 0;
    m_position.mediaDeviceFrames = queuedForReserve - std::min(queuedForReserve, localQueued);
    const unsigned reserve = ready + m_position.mediaDeviceFrames;
    // Уже принятый устройством звук даёт время следующей записи. Вычитаем его номинальную длительность
    // из PTS записи: применённое сжатие остаётся учтено, локальная тишина не становится запасом.
    const auto historyPts = stream_playback_audio_written_pts(audio) - micros(m_position.mediaDeviceFrames);
    const auto historyFrames = state.queue_known && m_started ?
        m_pcmHistory.observe(now, historyPts, int64_t(reserve) - quantum, std::max({quantum, initial, audio_path::reserve()}) - quantum).gain : 0u;
    const unsigned limit = std::max(initial, effective);
    if (m_selectedFrames != targetFrames || m_position.inputLimit != limit)
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio fixed reserve id=%llu target_frames=%u effective_frames=%u "
                   "floor_frames=%u input_limit_frames=%u route=%s",
                   (unsigned long long)m_viewer, targetFrames, effective, initial, limit, state.route ? state.route : "?");
    m_selectedFrames = targetFrames;
    m_position.inputLimit = limit;
    const auto lag = state.queue_known && livePts >= 0 && m_position.playedPts >= 0 && !ended ? livePts - m_position.playedPts : -1;
    m_position.preparation = m_prepare.update(effective, limit + 80 * framesPerMs, lag);
    m_waitMs = std::clamp(quantum / (pulse ? 96 : 48), 1u, 20u);
    // WASAPI сигнализирует раз в период. У ALSA доступное место будит poll непрерывно, пока нечего писать.
    const bool watchPeriod = m_backend == ma_backend_wasapi && m_started;
    m_watch = watchPeriod || (!deadline && ready && queued < target);
    if (deadline && m_started) planDeadline(now, liveQueued, target, ready != 0);
    const bool drained = pulse ? !state.playing : state.underrun || (state.queue_known && written && !liveQueued);
    m_needStart |= !pulse && state.underrun;
    if (m_started && !ended && effective > m_effectiveFrames && reserve < limit && !m_refilling) {
        m_refilling = true;
        m_refillDrained = false;
        m_gap.reset(); m_sourceGap = false;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio filling requested reserve id=%llu input_limit_frames=%u available_frames=%u",
                   (unsigned long long)m_viewer, limit, reserve);
    }
    const bool lowered = effective < m_effectiveFrames;
    m_effectiveFrames = effective;
    const bool refilling = m_refilling;
    if (refilling) {
        m_refillDrained |= drained;
        if (!ended && !lowered && reserve < limit) { setCatchup(refill); m_watch = watchPeriod; return m_position; }
        if (m_refillDrained && (!pulse || (state.queue_known && !liveQueued))) m_resume = afterRefill;
        m_refilling = false; m_suspectAt = 0; clearGap();
        if (!pulse) m_endAt = liveQueued ? now + micros(liveQueued) : 0;
        if (drained && state.played >= 0) m_clockBase = std::max(m_clockBase, state.played - (int64_t)written);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                   "direct audio requested reserve resumed id=%llu input_limit_frames=%u available_frames=%u lowered=%d ended=%d",
                   (unsigned long long)m_viewer, limit, reserve, lowered, ended);
    }
    if (!pulse && liveQueued && state.queue_known && !state.underrun) m_endAt = now + micros(liveQueued);
    const bool previouslyGapped = m_gapAt != 0;
    if (pulse && m_started && state.underrun && !refilling && !ended && !m_gapAt) {
        m_gapAt = state.underrun_at;
        if (!state.playing && state.underrun_frame >= 0 && (uint64_t)state.underrun_frame >= written) m_resume = afterGap;
        if (m_diagnostic) m_diagnostic({STREAM_LATENCY_UNDERRUN, (uint64_t)m_gapAt, 0, 0, 0, ready, 1});
        else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio underrun id=%llu route=%s read_at_underrun=%lld "
                   "consumed_frames=%llu written_frames=%llu queued_frames=%u writable_frames=%u pcm_frames=%u timing_known=%d",
                   (unsigned long long)m_viewer, state.route ? state.route : "?", (long long)state.underrun_frame,
                   (unsigned long long)state.consumed, (unsigned long long)written, queued, state.writable, ready, state.queue_known);
    }
    const int64_t emptyTolerance = deadline ? 0 : 1000;
    if (!pulse && m_started && !ended && !m_gapAt && drained && m_endAt && (state.underrun || now - m_endAt >= emptyTolerance)) {
        m_gapAt = std::min(m_suspectAt ? m_suspectAt : m_endAt, now - (deadline ? 1 : 1000));
        if (m_diagnostic) m_diagnostic({STREAM_LATENCY_UNDERRUN, (uint64_t)m_gapAt, 0, 0, 0, ready, state.underrun ? 2 : 3});
    }
    if (m_gapAt && ready && !m_gapReadyAt && (!pulse || !state.playing)) {
        m_gapReadyAt = std::min(now, stream_playback_audio_ready_since(audio));
        stream_playback_audio_live_discontinuity(audio, framesAt(now - m_gapAt));
    }
    if (!previouslyGapped && m_gapAt && livePts >= 0 && (m_sourceGap || !ready || m_gapReadyAt > m_gapAt)) {
        m_gap.reset();
        m_sourceGap = true;
    }
    if (pulse && m_gapAt && state.resumed_at >= m_gapAt && state.playing) reportGap(audio, state.resumed_at, true);
    if (!pulse && m_started && !refilling && (m_gapAt || state.underrun)) m_resume = afterGap;

    const bool outputEmpty = m_started && (pulse ? m_gapAt && state.queue_known && !queued : drained || (state.queue_known && !queued));
    if (outputEmpty) m_deviceRefilledAt = 0;
    else if (m_emptyWithPcm && state.queue_known && !m_deviceRefilledAt) m_deviceRefilledAt = now;
    // После частичной записи пустая очередь может наблюдаться снова в том же эпизоде.
    if (m_emptyWithPcm && m_deviceRefilledAt && now - m_deviceRefilledAt >= 20000) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio device queue recovered id=%llu observed_us=%lld",
                   (unsigned long long)m_viewer, (long long)(now - m_emptyWithPcm));
        m_emptyWithPcm = m_deviceRefilledAt = 0;
    }
    const bool newEmpty = !refilling && outputEmpty && ready && !m_emptyWithPcm;
    if (newEmpty) {
        m_emptyWithPcm = now;
        const int64_t readyAt = stream_playback_audio_ready_since(audio);
        const int64_t emptyAt = m_gapAt ? m_gapAt : m_suspectAt ? m_suspectAt : m_endAt;
        const char* relation = !emptyAt || !readyAt ? "unknown" : readyAt <= emptyAt ? "before" : "after";
        if (m_diagnostic) m_diagnostic({STREAM_LATENCY_PCM_WAITING, (uint64_t)now, (uint64_t)wakeGap, (uint64_t)readyAt, (uint64_t)m_lastWrite,
                                       ready, !emptyAt || !readyAt ? 0 : readyAt <= emptyAt ? 1 : 2});
        else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio PCM waiting at empty device id=%llu backend=%s route=%s pcm_frames=%u "
                   "device_frames=%u writable_frames=%u native_underrun=%d ready_at_us=%lld estimated_empty_at_us=%lld ready=%s "
                   "wake_gap_us=%lld max_wake_gap_us=%lld since_write_us=%lld",
                   (unsigned long long)m_viewer, ma_get_backend_name(m_backend), state.route ? state.route : "?", ready, queued, state.writable,
                   state.underrun, (long long)readyAt, (long long)emptyAt, relation, (long long)wakeGap,
                   (long long)m_maxWakeGap, (long long)(m_lastWrite ? now - m_lastWrite : 0));
    }
    const auto gate = !m_started ? startup : ended ? endedTrack : refilling ? refill : m_gapAt || drained || m_sourceGap || localQueued ? gap
        : !state.queue_known || livePts < 0 ? unknownTiming : m_envelope.active() ? envelope : live;
    if (m_started && now - m_statsAt >= 1000000) {
        const auto lag = livePts >= 0 && m_position.playedPts >= 0 ? livePts - m_position.playedPts : -1;
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "direct audio id=%llu lag_us=%lld pcm_frames=%u device_frames=%u media_device_frames=%u "
                    "target_frames=%u input_limit_frames=%u prepare_limit_frames=%u history_gain_frames=%u gaps=%u "
                    "catchup_allowed=%d tempo=%d max_wake_gap_us=%lld no_progress=%u lock_misses=%u",
                    (unsigned long long)m_viewer, (long long)lag, ready, liveQueued, m_position.mediaDeviceFrames,
                    targetFrames, limit, m_position.prepareLimit(), historyFrames, m_position.gaps, gate == live, stream_playback_audio_tempo(audio),
                    (long long)m_maxWakeGap, m_writeNoProgress, m_deadlineLockMisses);
        m_statsAt = now; m_maxWakeGap = 0; m_writeNoProgress = m_deadlineLockMisses = 0;
    }
    if (ended && !ready) { m_gap.reset(); m_sourceGap = false; }
    if (pulse && ended && !ready && stream_playback_audio_empty(audio)) {
        setCatchup(gate);
        const int result = stream_audio_device_drain(m_device);
        if (result > 0) {
            m_position.frames = m_position.playLimit = written;
            m_position.playedPts = stream_playback_audio_position(audio, written);
            m_position.deviceFrames = m_position.mediaDeviceFrames = 0;
            m_position.draining = false;
        } else if (result < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio EOF drain failed id=%llu error=%d", (unsigned long long)m_viewer, result);
            deviceFailed();
        }
        return m_position;
    }
    const unsigned low = std::max(1u, quantum / 2);
    const bool tailAllowed = m_started && livePts >= 0 && !ended && !refilling && state.queue_known;
    unsigned tailRoom = 0;
    if (!ready && tailAllowed) {
        if (drained || !liveQueued) {
            m_gap.reset();
            m_sourceGap = true; m_resume = afterGap;
        } else if (state.mixed ? state.writable >= state.period : liveQueued <= low) {
            tailRoom = state.mixed ? quantum : quantum - std::min(quantum, liveQueued);
        } else if (!state.mixed) {
            int64_t until = micros(liveQueued - low);
            if (deadline) m_deadlineAt = now + std::max<int64_t>(125, until - 80);
            else m_waitMs = std::min(m_waitMs, (unsigned)std::max<int64_t>(1, until / 1000));
        }
    }
    if ((!ready && !tailRoom) || (!pulse && queued >= target) || (!m_started && reserve < m_position.inputLimit && !ended)) {
        m_watch = watchPeriod;
        setCatchup(m_sourceGap && gate == live ? gap : gate);
        return m_position;
    }
    if (deadline && !ended && queued > target - quantum) { setCatchup(gate); return m_position; }

    auto envelope = m_envelope;
    const char* envelopeReason = nullptr;
    if (m_gap.active()) envelope = {};
    else if (m_resume != continuous) {
        envelope.rise();
        envelopeReason = m_resume == afterRefill ? "refill" : "gap";
    }
    if (ended && !m_eofFade) m_eofFade = std::min(ready, StreamAudioEnvelope::frames);

    if (stream_playback_audio_live_control(audio, livePts, m_position.frames, micros(std::max(effective, initial)),
                                         gate == live && !state.underrun, historyFrames, holdUs)) m_sourceGap = true;
    const unsigned room = pulse ? state.capacity : target - queued;
    const unsigned available = std::min({state.writable, room, (unsigned)m_pcm.size() / 2});
    // peek закрепляет порцию до commit. Сразу просим весь доступный PCM, даже если на входе было пусто.
    const unsigned media = stream_playback_audio_peek(audio, m_raw.data(), available);
    const unsigned local = !media && tailRoom ? m_gap.peekLocal(m_local.data(), std::min(available, tailRoom), quantum) : 0;
    const bool shaping = envelope.active() || ended;
    setCatchup(m_sourceGap && gate == live ? gap : shaping && gate == live ? StreamAudioOutput::envelope : gate);
    const unsigned count = local + media;
    if (!count) {
        if (newEmpty) DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "direct audio no writable frames at empty device id=%llu writable=%u",
                                 (unsigned long long)m_viewer, state.writable);
        if (deadline && tailRoom) planDeadline(now, liveQueued, target, false);
        return m_position;
    }
    float gain = m_gain;
    for (unsigned i = 0; i < count; i++) {
        gain += std::clamp(volume - gain, -1.0f / 480, 1.0f / 480);
        float outputGain = shaping ? gain * envelope.gain(i) : gain;
        if (ended) outputGain *= StreamAudioEnvelope::tailGain(ready - i, m_eofFade);
        for (unsigned ch = 0; ch < 2; ch++) {
            auto& sample = m_pcm[i * 2 + ch];
            const float value = local ? m_local[i * 2 + ch] * 32768.f : m_gap.media(m_raw[i * 2 + ch], i, ch);
            sample = (int16_t)std::clamp(value * outputGain, -32768.0f, 32767.0f);
        }
    }
    const int accepted = stream_audio_device_write(m_device, m_pcm.data(), count);
    stream_playback_audio_marker marker{};
    if (newEmpty)
        DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "direct audio write at empty device id=%llu requested=%u accepted=%d",
                    (unsigned long long)m_viewer, count, accepted);
    const unsigned localAccepted = accepted > 0 ? std::min(local, (unsigned)accepted) : 0;
    const unsigned mediaAccepted = accepted > 0 ? (unsigned)accepted - localAccepted : 0;
    if (accepted < 0 || (unsigned)accepted > count ||
        (localAccepted && stream_playback_audio_commit_local(audio, localAccepted, !m_gap.active()) < 0) ||
        (mediaAccepted && stream_playback_audio_commit_timed(audio, mediaAccepted, m_timing ? &marker : nullptr) < 0)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio write failed id=%llu requested=%u result=%d",
                    (unsigned long long)m_viewer, count, accepted);
        deviceFailed(); return m_position;
    }
    if (!accepted) {
        m_writeNoProgress++; m_watch = watchPeriod;
        if (deadline && local) deferDeadline();
        return m_position;
    }
    if (localAccepted) {
        m_gap.commitLocal(m_local.data(), localAccepted);
        m_position.fill = m_gap.stats();
        m_localEnd = written + localAccepted;
        if (!m_sourceGap) m_fadedTail = 0;
        m_sourceGap = true;
        m_fadedTail += localAccepted;
    }
    if (mediaAccepted) {
        m_gap.commitMedia(m_raw.data(), mediaAccepted);
        m_sourceGap = false;
    }
    if (stream_latency_sample_present(&marker.timing)) {
        marker.timing.written = stream_latency_now();
        if (m_markerCount < m_markers.size()) m_markers[m_markerCount++] = marker;
        else m_timing(marker.timing);
    }

    if (m_gapAt && !m_gapFirstWrite) {
        m_gapFirstWrite = std::max(now, nowUs());
        if (!pulse) {
            reportGap(audio, m_gapFirstWrite, false);
            m_recoveryFrame = written;
            m_suspectAt = 0;
            if (state.played >= 0) m_clockBase = std::max(m_clockBase, state.played - (int64_t)written);
        }
    }
    const unsigned shaped = envelope.commit((unsigned)accepted);
    if (envelopeReason) m_fadedTail = 0;
    const unsigned eofPrefix = ready > m_eofFade ? ready - m_eofFade : 0;
    const unsigned eofShaped = ended && (unsigned)accepted > eofPrefix ? (unsigned)accepted - eofPrefix : 0;
    if (shaped || eofShaped)
        DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "direct audio envelope id=%llu reason=%s rising=%d applied_frames=%u eof_frames=%u pcm_frames=%u device_frames=%u",
                    (unsigned long long)m_viewer, envelopeReason ? envelopeReason : eofShaped ? "eof" : "continuing",
                    shaped != 0, shaped, eofShaped, ready, liveQueued);
    m_envelope = envelope;
    m_resume = continuous;
    if (!m_started || m_needStart) {
        int result = stream_audio_device_start(m_device);
        if (result < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio start failed id=%llu error=%d", (unsigned long long)m_viewer, result);
            deviceFailed(); return m_position;
        }
        if (!m_started) {
            m_clockBase = state.played;
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio playing id=%llu target_frames=%u input_limit_frames=%u period_frames=%u",
                       (unsigned long long)m_viewer, targetFrames, limit, state.period);
        }
        m_started = true; m_needStart = false;
    }
    m_gain += std::clamp(volume - m_gain, -accepted / 480.0f, accepted / 480.0f);
    // Монопольный ALSA выбран отдельным hw: путем, который не соответствует ключу AudioDevice в SoundManager.
    if (m_reference && !state.mixed) {
        if (pulse) savePulseReference(written, (unsigned)accepted);
        else {
            int64_t first = std::max(m_referenceEnd, now + micros(liveQueued));
            m_reference(m_hasActual, m_pcm.data(), (unsigned)accepted, first, m_activeBackend == ma_backend_alsa);
            m_referenceEnd = first + micros((unsigned)accepted);
        }
    }
    m_lastWrite = now;
    m_position.deviceFrames = liveQueued + (unsigned)accepted;
    m_position.mediaDeviceFrames += mediaAccepted;
    if (!pulse) m_endAt = now + micros(liveQueued + (unsigned)accepted);
    const bool canWriteMore = pulse ? state.writable > (unsigned)accepted : queued + (unsigned)accepted < target;
    if (deadline && localAccepted)
        m_deadlineAt = now + std::max<int64_t>(125, micros(m_position.deviceFrames > low ? m_position.deviceFrames - low : 0) - 80);
    else if (deadline) planDeadline(now, m_position.deviceFrames, target, ready > mediaAccepted);
    else if (ready > mediaAccepted && canWriteMore) {
        m_waitMs = 0;
        DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "direct audio immediate refill id=%llu available=%u ready=%u selected=%u accepted=%d queued=%u target=%u",
                    (unsigned long long)m_viewer, available, ready, count, accepted, queued, target);
    }
    return m_position;
}

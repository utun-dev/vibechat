#include "stream_rtla_input.h"
#include "debug_config.h"
extern "C" {
#include "../../../src/call/call_video_playout.h"
}

#ifdef _WIN32
#include <qt_windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace {
constexpr unsigned Rate = 48000, Channels = 2, Frames = 60, MaxFrames = 960;
constexpr uint64_t Silent = (1u << Channels) - 1;
constexpr auto Period = std::chrono::microseconds(Frames * 1000000 / Rate);
using Clock = std::chrono::steady_clock;

debug_level_t logLevel(const char* level) {
    switch (level[0]) {
    case 'E': return DEBUG_LEVEL_ERROR;
    case 'W': return DEBUG_LEVEL_WARN;
    case 'T': return DEBUG_LEVEL_TRACE;
    case 'D': return DEBUG_LEVEL_DEBUG;
    default: return DEBUG_LEVEL_INFO;
    }
}

void setupLogging() {
    static const bool installed = [] {
        rtla::setLogSink([](const char* level) { return bool(debug_should_output(logLevel(level), DEBUG_CATEGORY_STREAM)); },
            [](const char* level, const char* message) {
                debug_output(logLevel(level), DEBUG_CATEGORY_STREAM, __func__, __FILE__, __LINE__, "RTLA %s", message);
            });
        return true;
    }();
    (void)installed;
}

class PlayoutClock {
public:
#ifdef _WIN32
    PlayoutClock() {
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!m_timer) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "RTLA high-resolution playout timer unavailable os_error=%lu", GetLastError());
    }
    ~PlayoutClock() { if (m_timer) CloseHandle(m_timer); }
#endif
    void waitUntil(Clock::time_point deadline) {
#ifdef _WIN32
        if (m_timer) {
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
            if (left <= 0) return;
            LARGE_INTEGER timeout; timeout.QuadPart = -std::max<int64_t>(1, left / 100);
            if (SetWaitableTimer(m_timer, &timeout, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(m_timer, INFINITE) == WAIT_OBJECT_0)
                return;
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "RTLA playout timer failed os_error=%lu; using sleep_until", GetLastError());
            CloseHandle(m_timer); m_timer = nullptr;
        }
#endif
        std::this_thread::sleep_until(deadline);
    }
private:
#ifdef _WIN32
    HANDLE m_timer = nullptr;
#endif
};
}

struct StreamRtlaInput::Impl {
    rtla::Engine engine;
    const Receive receive;
    mutable std::mutex lock;
    std::condition_variable changed;
    std::thread worker;
    rtla::Config desired = StreamRtlaInput::defaults();
    uint64_t revision = 1, route = 0;
    Mode mode = Mode::Off;
    bool ready = false, closing = false, restart = false, startFailed = false; // ready защищает playout от асинхронных start/stop.

    explicit Impl(Receive callback) : receive(std::move(callback)) {}

    void run() {
        PlayoutClock clock;
        Clock::time_point deadline;
        uint64_t applied = 0, clockRoute = 0;
        bool session = false, signal = false, clockReset = true;
        unsigned skipped = 0, lateUs = 0;
        auto report = Clock::now();
        for (;;) {
            uint64_t currentRoute;
            {
                std::unique_lock<std::mutex> guard(lock);
                if (mode == Mode::Off || closing || restart) {
                    restart = false;
                    if (session) {
                        ready = false;
                        guard.unlock();
                        engine.stop();
                        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "RTLA receiver stopped signal=%d", signal);
                        guard.lock();
                        session = signal = startFailed = false; applied = 0; clockReset = true;
                    }
                    changed.wait(guard, [this] { return mode != Mode::Off || closing; });
                    if (closing) return;
                    if (restart) continue;
                }
                if (!session || applied != revision) {
                    const auto settings = desired; applied = revision;
                    guard.unlock();
                    const auto error = engine.setConfig(settings);
                    if (!error.empty()) DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "RTLA apply receiver settings failed: %s", error.c_str());
                    if (!session) {
                        session = true;
                        const bool started = error.empty() && engine.start(Rate, Channels, MaxFrames);
                        if (started) {
                            engine.setProcessing(true);
                            float left[Frames]{}, right[Frames]{};
                            float* output[]{left, right};
                            engine.process(nullptr, 0, output, Frames, true); // Открыть RX до первого блока микрофона.
                        }
                        else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "RTLA receiver start failed endpoint=%s", rtla::endpointText(settings.listen).c_str());
                        clockReset = true;
                        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "RTLA receiver started=%d endpoint=%s rate=%u frames=%u min_ms=%u max_ms=%u",
                            started, rtla::endpointText(settings.listen).c_str(), Rate, Frames, settings.minMs, settings.maxMs);
                        guard.lock(); ready = started; startFailed = !started;
                    } else {
                        guard.lock();
                    }
                    if (mode == Mode::Off || closing || restart) continue;
                }
                if (mode == Mode::Mix) {
                    clockReset = true;
                    changed.wait(guard, [&] { return mode != Mode::Mix || revision != applied || closing || restart; });
                    continue;
                }
                currentRoute = route;
            }
            if (clockReset || clockRoute != currentRoute) {
                clockReset = false; clockRoute = currentRoute; deadline = report = Clock::now(); skipped = lateUs = 0;
            }
            clock.waitUntil(deadline);
            const auto now = Clock::now();
            const auto missed = (now - deadline) / Period;
            if (missed > 0) { skipped += static_cast<unsigned>(missed); deadline += missed * Period; }
            const auto lateness = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(now - deadline).count());
            lateUs = std::max(lateUs, static_cast<unsigned>(lateness));
            const int64_t first = call_video_playout_now_us() - lateness - Period.count();
            deadline += Period;

            float left[Frames]{}, right[Frames]{};
            float* output[] = {left, right};
            bool playing = false;
            {
                const std::lock_guard<std::mutex> guard(lock);
                if (route != currentRoute || mode == Mode::Off || mode == Mode::Mix || closing || restart) continue;
                playing = ready && engine.process(nullptr, 0, output, Frames, true) != Silent;
                if (mode == Mode::Network) {
                    int16_t pcm[Frames * Channels];
                    for (unsigned i = 0; i < Frames; ++i) {
                        pcm[2 * i] = sample(left[i]); pcm[2 * i + 1] = sample(right[i]);
                    }
                    receive(pcm, Frames, first, currentRoute, missed > 0);
                }
            }
            if (playing != signal) {
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "RTLA input %s", playing ? "playing" : "waiting for audio");
                signal = playing;
            }
            if (now - report >= std::chrono::seconds(1)) {
                if (skipped) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "RTLA playout clock skipped=%u max_late_us=%u", skipped, lateUs);
                skipped = lateUs = 0; report = now;
            }
        }
    }

    static int16_t sample(float v) {
        if (!std::isfinite(v)) return 0;
        return static_cast<int16_t>(std::clamp(std::lround(std::clamp(v, -1.f, 1.f) * 32768.f), -32768l, 32767l));
    }
};

StreamRtlaInput::StreamRtlaInput(Receive receive) : m(std::make_unique<Impl>(std::move(receive))) { setupLogging(); }
StreamRtlaInput::~StreamRtlaInput() {
    { const std::lock_guard<std::mutex> guard(m->lock); m->closing = true; m->mode = Mode::Off; }
    m->changed.notify_one();
    if (m->worker.joinable()) m->worker.join();
}

rtla::Config StreamRtlaInput::defaults() {
    rtla::Config config; config.listen.port = 5552; config.passthru = true;
    rtla::parseName("VibeChat", config.name);
    return config;
}

rtla::Config StreamRtlaInput::config() const {
    const std::lock_guard<std::mutex> guard(m->lock); return m->desired;
}

std::string StreamRtlaInput::setConfig(rtla::Config config) {
    config.to = {}; config.passthru = true;
    const auto error = rtla::validate(config, Channels);
    if (!error.empty()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "RTLA invalid receiver settings: %s", error.c_str()); return error;
    }
    const std::lock_guard<std::mutex> guard(m->lock);
    m->desired = config; ++m->revision; m->changed.notify_one(); return {};
}

StreamRtlaInput::Status StreamRtlaInput::status() const {
    bool startFailed; rtla::Endpoint endpoint;
    {
        const std::lock_guard<std::mutex> guard(m->lock);
        if (m->mode == Mode::Off) return {};
        startFailed = m->startFailed; endpoint = m->desired.listen;
    }
    auto audio = m->engine.audioStatus();
    if (audio.listen != endpoint) {
        audio = {}; audio.listen = endpoint;
        audio.listenState = audio.listen.port ? rtla::ListenState::pending : rtla::ListenState::off;
    }
    return {audio, m->engine.discovered().error, startFailed};
}

void StreamRtlaInput::clearCounters() { m->engine.clearCounters(); }

void StreamRtlaInput::setMode(Mode mode, uint64_t route) {
    const std::lock_guard<std::mutex> guard(m->lock);
    if (mode == Mode::Off && m->mode != Mode::Off) {
        m->restart = true; m->ready = false; // Не сохранять UDP даже при быстрой паре off/on до пробуждения worker.
    }
    m->mode = mode; m->route = route;
    if (mode == Mode::Off) m->startFailed = false;
    if (mode != Mode::Off && !m->worker.joinable() && !m->startFailed) {
        try { m->worker = std::thread([this] { m->run(); }); }
        catch (const std::system_error& error) {
            m->startFailed = true;
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "RTLA playout worker start failed: %s", error.what());
        }
    }
    m->changed.notify_one();
}

bool StreamRtlaInput::read(float* left, float* right, unsigned frames, uint64_t route) {
    if (frames > MaxFrames) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "RTLA read block exceeds scratch capacity frames=%u", frames); return false;
    }
    const std::unique_lock<std::mutex> guard(m->lock, std::try_to_lock);
    if (!guard.owns_lock() || m->mode != Mode::Mix || m->route != route || !m->ready || m->restart) return false;
    float* output[]{left, right};
    return m->engine.process(nullptr, 0, output, frames, true) != Silent;
}

void StreamRtlaInput::add(int16_t* stereo, const float* left, const float* right, unsigned frames) {
    for (unsigned i = 0; i < frames; ++i) {
        stereo[2 * i] = Impl::sample(stereo[2 * i] / 32768.f + left[i]);
        stereo[2 * i + 1] = Impl::sample(stereo[2 * i + 1] / 32768.f + right[i]);
    }
}

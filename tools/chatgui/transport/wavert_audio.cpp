#include "../src/audio_path.h"
#include "wavert_audio.h"
#ifdef _WIN32
#include "wavert_pin.h"
#include "win_default_audio_events.h"
#include "wavert_clock.h"
#include "wavert_mixer.h"
#include "wavert_render_window.h"
#include "audio_diagnostics.h"
#include "../../../lib/debug_config.h"
#include <avrt.h>
#include <objbase.h>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <future>
#include <list>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace {
std::atomic<bool> enabled{false};
int64_t audioNow() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t frameTime(uint64_t frames) { return int64_t(frames * 1000 / 48); }
// Для валидной позиции драйвер задаёт половину, время уточняет число пропущенных оборотов.
int64_t packetAtHalf(int64_t previous, unsigned half, int64_t elapsed, double period) {
    if (previous < 0) return half;
    const double intervals = elapsed / period;
    const auto minimum = int64_t((previous & 1) ^ half);
    const auto delta = std::max<int64_t>(0, std::llround((intervals - minimum) / 2)) * 2 + minimum;
    return previous + delta;
}
int64_t fromQpc(int64_t ticks) {
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return audioNow() + (ticks - now.QuadPart) * 1000000 / frequency.QuadPart;
}
}

struct WaveRtAudio::Client {
    static constexpr unsigned ringFrames = WaveRtMixer::maxFrames * 2;
    std::array<float, ringFrames * 2> pcm{};
    std::atomic<uint64_t> head{0}, tail{0}, played{0};
    std::atomic<int64_t> readyAt{0};
    std::atomic<unsigned> period{0}, limit{0}, generation{0};
    std::atomic<int64_t> dacOriginUs{0}; // DAC-время логического кадра 0. Одно атомарное значение связывает FIFO с часами.
    std::atomic<unsigned> capacity{0};
    std::atomic<int> dmaQueued{-1};
    std::atomic<unsigned> dmaRingFrames{0}, targetFrames{0};
    std::mutex producer; // Диспетчер берёт только при смене поколения, после остановки pin.
    std::atomic<bool> healthy{true}, underrun{false};
    std::atomic<bool> wakeOnPcm{false}; // Первый свежий PCM после пропуска будит DMA, пока окно записи ещё открыто.
    HANDLE dispatcherEvent = nullptr; // Заимствован до detach, принадлежит WaveRtDispatcher.
    uint64_t end[2]{}; // Прогресс клиента на конце каждой половины DMA. Только диспетчер.
    unsigned pending = 0;
    struct Commit { uint64_t dma, first; unsigned count; };
    std::array<Commit, 64> commits{};
    unsigned commitRead = 0, commitWrite = 0;
    struct RefBlock {
        std::array<int16_t, 2 * WaveRtMixer::maxFrames> pcm;
        int64_t at;
        unsigned frames;
        unsigned generation;
        AudioReferenceGap gap;
    };
    std::array<RefBlock, 32> refBlocks{};
    std::atomic<unsigned> refRead{0}, refWrite{0};
    bool refLost = false;
    bool started = false, consumedAudio = false, followDefault = false, timedMixer = false, aligning = false;
    unsigned defaultGeneration = 0; // Снимок перед открытием. Далее меняет только поток владельца.
    ULONGLONG nextDefaultCheck = 0; // Резервный опрос только при отказе подписки.
    std::wstring endpoint;
    Capture capture;
    Reference reference;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Client() { if (event) CloseHandle(event); }

    template<class Sample> unsigned write(const Sample* samples, unsigned frames, float scale, unsigned expected, uint64_t first) {
        std::lock_guard lock(producer);
        if (generation.load(std::memory_order_relaxed) != expected) return 0;
        const auto written = head.load(std::memory_order_relaxed), read = tail.load(std::memory_order_acquire);
        const auto capacity = limit.load(std::memory_order_relaxed);
        const auto next = std::max(written, read);
        if (timedMixer && first != next) return 0;
        if (!healthy.load(std::memory_order_relaxed) || next - read >= capacity) return 0;
        frames = std::min(frames, unsigned(capacity - (next - read)));
        for (unsigned i = 0; i < frames * 2; ++i) pcm[(2 * next + i) % pcm.size()] = samples[i] * scale;
        if (next == read) readyAt.store(audioNow(), std::memory_order_relaxed);
        head.store(next + frames, std::memory_order_release);
        if (wakeOnPcm.load(std::memory_order_acquire) && wakeOnPcm.exchange(false)) SetEvent(dispatcherEvent);
        return frames;
    }

    void submitReference(const int16_t* pcm, unsigned frames, int64_t at, AudioReferenceGap gap) {
        if (!reference) return;
        const unsigned write = refWrite.load(std::memory_order_relaxed);
        if (write - refRead.load(std::memory_order_acquire) == refBlocks.size()) {
            if (!refLost) audio_diag_log(this, 2, "WaveRT: render reference FIFO full, starting a new reference segment");
            refLost = true; return;
        }
        auto& block = refBlocks[write % refBlocks.size()];
        std::copy_n(pcm, frames * 2, block.pcm.data());
        block.frames = frames; block.at = at; block.gap = refLost ? AudioReferenceGap::Discontinuity : gap; refLost = false;
        block.generation = generation.load(std::memory_order_relaxed);
        refWrite.store(write + 1, std::memory_order_release);
    }

    void drainedTo(uint64_t play) {
        while (commitRead != commitWrite) {
            const auto& c = commits[commitRead % commits.size()];
            if (play < c.dma) break;
            const auto n = std::min<uint64_t>(play - c.dma, c.count);
            played.store(c.first + n, std::memory_order_release);
            if (n < c.count) break;
            ++commitRead;
        }
    }

    unsigned queued() const {
        const auto read = tail.load(std::memory_order_relaxed), written = head.load(std::memory_order_acquire);
        return unsigned(written - std::min(written, read));
    }

    unsigned discardPending(uint64_t frames) {
        const unsigned count = unsigned(std::min<uint64_t>(frames, queued()));
        aligning = timedMixer && consumedAudio;
        tail.fetch_add(aligning ? frames : count, std::memory_order_release);
        return count;
    }

    void add(WaveRtMixer& mixer, unsigned frames) {
        const auto read = tail.load(std::memory_order_relaxed);
        pending = std::min(frames, queued());
        const auto offset = unsigned(read % ringFrames);
        const auto first = std::min(pending, ringFrames - offset);
        mixer.add(pcm.data() + 2 * offset, first);
        mixer.add(pcm.data(), pending - first, first);
    }
};

class WaveRtDispatcher {
    using Client = WaveRtAudio::Client;
    struct Endpoint {
        WaveRtPin pin;
        std::vector<std::shared_ptr<Client>> clients;
        std::wstring id;
        bool capture = false, running = false, failed = false, triedFast = false;
        int64_t usefulAt = 0, reportAt = 0, lastRender = -1, countedThrough = -1, lastCapture = -1;
        int phase = -1, uncertain = 0;
        bool legacyCapture = false;
        bool capturePosition = false;
        unsigned captureLost = 0;
        unsigned captureCursorLead = 0, captureUnsafe = 0, capturePositionErrors = 0;
        uint64_t tails[2]{};
        WaveRtClock clock;
        WaveRtCaptureDrain drain; // Не зависит от двухпакетного событийного режима.
        WaveRtRenderWindow render;
        WaveRtMixer mixer;
        std::array<int16_t, 2 * WaveRtMixer::maxFrames> pcm{};
        AudioReferenceGap referenceGap = AudioReferenceGap::Start;
        bool renderStarved = true;
        int16_t renderEdge[2]{};
        int64_t maxReadyUs = 0, maxWorkUs = 0, maxWakeUs = 0;
        uint64_t packets = 0, missed = 0, repaired = 0, emptyWithPcm = 0, clips = 0;
        uint64_t sourceShort = 0, sourceMissingFrames = 0, silenceFrames = 0, waitingForPcm = 0;
        uint64_t discardedPcm = 0, writeClosed = 0, writeRechecksFailed = 0, cursorErrors = 0, cursorLate = 0, zeroedFrames = 0;
        int64_t cursorFailedAt = 0, writeFailedAt = 0, recoveryDacUs = 0;
        bool rebuilding = false;
        int64_t maxCursorUs = 0, maxPositionError = 0, minPaddingReserve = 0;
        unsigned minPaddingReady = UINT_MAX;
        unsigned minAhead = UINT_MAX, rampPosition = 0;
    };
public:
    WaveRtDispatcher() : m_control(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
        if (!m_control) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "WaveRT: dispatcher event error=%lu", GetLastError()); return; }
        m_renderTimer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!m_renderTimer) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: high-resolution render timer unavailable error=%lu", GetLastError());
        try { m_thread = std::thread([this] { run(); }); }
        catch (const std::system_error& error) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "WaveRT: dispatcher startup: %s", error.what()); }
    }
    ~WaveRtDispatcher() {
        m_stop = true;
        if (m_control) SetEvent(m_control);
        if (m_thread.joinable()) m_thread.join();
        if (m_control) CloseHandle(m_control);
        if (m_renderTimer) CloseHandle(m_renderTimer);
    }

    bool attach(const std::shared_ptr<Client>& client, const std::wstring& requested, WaveRtOpenFailure* failure) {
        return command([&, this] {
            client->dispatcherEvent = m_control;
            if (client->followDefault && m_defaultEvents) client->defaultGeneration = m_defaultEvents->generation(bool(client->capture));
            auto id = wavert_endpoint(requested.empty() ? nullptr : requested.c_str(), bool(client->capture));
            if (id.empty()) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: no MMDevice direction=%d", !!client->capture); return false; }
            client->endpoint = id;
            for (auto& route : m_endpoints) {
                if (route.id != id || route.capture != bool(client->capture)) continue;
                if (route.failed) return false;
                configureClient(*client, route);
                route.clients.push_back(client);
                return true;
            }
            if (m_endpoints.size() >= MAXIMUM_WAIT_OBJECTS - 2) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: too many endpoints"); return false;
            }
            if (m_failed.count({id, bool(client->capture)})) return false;
            auto& route = m_endpoints.emplace_back();
            route.id = id;
            route.capture = !!client->capture;
            if (!openRoute(route, failure)) { m_endpoints.pop_back(); return false; }
            route.clients.push_back(client);
            configureClient(*client, route);
            return true;
        });
    }

    bool setStarted(const std::shared_ptr<Client>& client, bool start) {
        return command([&, this] {
            auto* route = find(*client);
            if (!route || (start && route->failed)) return false;
            client->started = start;
            if (start && !route->running) {
                if (!startRoute(*route)) { fail(*route, "start"); return false; }
                tryFastDuplex(*route);
            }
            if (!start) {
                std::lock_guard lock(client->producer);
                const auto written = client->head.load(std::memory_order_acquire);
                client->tail = client->played = written;
                client->end[0] = client->end[1] = written;
                client->commitRead = client->commitWrite = 0;
                client->consumedAudio = false;
                client->underrun = false;
                if (std::none_of(route->clients.begin(), route->clients.end(), [](const auto& c) { return c->started; })) {
                    if (route->pin.frames() == 16) leaveFastDuplex(*route, "paired route stopped");
                    route->pin.close();
                    route->running = false;
                }
            }
            return true;
        });
    }

    void detach(const std::shared_ptr<Client>& client) {
        command([&, this] {
            for (auto it = m_endpoints.begin(); it != m_endpoints.end(); ++it) {
                auto& sources = it->clients;
                auto source = std::find(sources.begin(), sources.end(), client);
                if (source == sources.end()) continue;
                sources.erase(source);
                if (sources.empty()) {
                    if (it->pin.frames() == 16) leaveFastDuplex(*it, "paired route detached");
                    m_endpoints.erase(it);
                } else if (std::none_of(sources.begin(), sources.end(), [](const auto& c) { return c->started; })) {
                    if (it->pin.frames() == 16) leaveFastDuplex(*it, "paired route idle");
                    it->pin.close(); it->running = false;
                }
                return true;
            }
            return false;
        });
    }

    bool checkDefault(Client& client) const {
        if (!client.followDefault) return false;
        if (m_defaultEvents) {
            const unsigned generation = m_defaultEvents->generation(bool(client.capture));
            if (generation == client.defaultGeneration) return false;
            client.defaultGeneration = generation;
        } else {
            const auto now = GetTickCount64();
            if (now < client.nextDefaultCheck) return false;
            client.nextDefaultCheck = now + 1000;
        }
        const bool changed = wavert_endpoint(nullptr, bool(client.capture)) != client.endpoint;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "WaveRT: default endpoint checked capture=%d generation=%u changed=%d",
                    bool(client.capture), client.defaultGeneration, changed);
        return changed;
    }

    void setEnabled(bool value) {
        if (value) command([this] { m_failed.clear(); return true; });
    }

    void allowRenderRetry(const wchar_t* requested) {
        command([&, this] {
            const auto id = wavert_endpoint(requested, false);
            if (id.empty()) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: cannot resolve playback endpoint for manual retry");
                return false;
            }
            const auto failed = m_failed.erase({id, false});
            // Старые клиенты уже нездоровы и ждут своего recovery. Они не владеют новым pin.
            m_endpoints.remove_if([&](const Endpoint& route) { return route.failed && !route.capture && route.id == id; });
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: manual playback retry cached_failure=%zu", failed);
            return true;
        });
    }

private:
    template<class F> bool command(F call) {
        if (!m_thread.joinable() || m_stop) return false;
        std::packaged_task<bool()> work(call);
        auto result = work.get_future();
        {
            std::lock_guard guard(m_lock);
            m_commands.push_back(std::move(work));
        }
        SetEvent(m_control);
        return result.get();
    }

    Endpoint* find(Client& client) {
        for (auto& route : m_endpoints) {
            if (route.capture != bool(client.capture) || route.id != client.endpoint) continue;
            for (const auto& attached : route.clients) if (attached.get() == &client) return &route;
        }
        return nullptr;
    }

    void configureClient(Client& client, const Endpoint& route) {
        client.limit.store(route.pin.frames() * (route.pin.cyclic() ? 2 : 1), std::memory_order_relaxed);
        client.capacity.store(3 * route.pin.frames(), std::memory_order_relaxed);
        client.dmaQueued.store(-1, std::memory_order_relaxed);
        client.dmaRingFrames.store(route.pin.ringFrames(), std::memory_order_relaxed);
        client.targetFrames.store(0, std::memory_order_relaxed);
        client.period.store(route.pin.frames(), std::memory_order_release);
    }

    bool openRoute(Endpoint& route, WaveRtOpenFailure* failure = nullptr) {
        if (m_renderTimer) {
            WaveRtOpenFailure result;
            if (route.pin.open(route.id, route.capture, WaveRtRenderWindow::quantum, &result, true)) return true;
            if (result == WaveRtOpenFailure::Busy || result == WaveRtOpenFailure::AccessDenied) {
                if (failure) *failure = result;
                return false;
            }
        }
        return route.pin.open(route.id, route.capture, 48, failure);
    }

    bool startRoute(Endpoint& route, unsigned reserve = WaveRtRenderWindow::minimum) {
        if (!route.pin.frames() && !openRoute(route)) return false;
        route.clock.reset(route.pin.frames());
        route.lastCapture = route.lastRender = route.countedThrough = -1; route.phase = -1; route.uncertain = 0;
        route.legacyCapture = false;
        route.capturePosition = false;
        route.drain = {};
        route.referenceGap = AudioReferenceGap::Start;
        route.render = WaveRtRenderWindow(reserve);
        route.rampPosition = 0;
        route.renderStarved = true; route.renderEdge[0] = route.renderEdge[1] = 0;
        route.cursorFailedAt = route.writeFailedAt = route.recoveryDacUs = 0; route.rebuilding = false;
        if (route.capture) {
            // На проверенном Realtek при 48 кадрах KS-курсор отстаёт от записи в кольцо на размер FIFO.
            const auto fifo = route.pin.fifoFrames();
            route.captureCursorLead = route.pin.frames() == 48 && fifo == 32 && route.pin.testedFastAdapter() ? fifo : 0;
            route.captureUnsafe = route.capturePositionErrors = 0;
            route.tails[0] = route.pin.tail(0); route.tails[1] = route.pin.tail(1);
        }
        if (!route.pin.run()) {
            if (!route.capture || !route.pin.cyclic()) return false;
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: timer capture start failed, retrying event mode");
            return changePeriod(route, 48);
        }
        for (auto& client : route.clients) {
            std::lock_guard lock(client->producer);
            const auto sent = std::max(client->head.load(), client->tail.load());
            client->end[0] = client->end[1] = sent; client->head = client->tail = client->played = sent;
            client->commitRead = client->commitWrite = 0;
            client->aligning = client->consumedAudio = false;
            client->wakeOnPcm = false;
            configureClient(*client, route);
            client->dacOriginUs = 0; ++client->generation;
        }
        route.usefulAt = route.reportAt = audioNow();
        return route.running = true;
    }

    Endpoint* pair(const Endpoint& route) {
        if (!route.pin.testedFastAdapter()) return nullptr;
        for (auto& other : m_endpoints)
            if (other.running && other.capture != route.capture && other.pin.adapter() == route.pin.adapter()) return &other;
        return nullptr;
    }

    bool changePeriod(Endpoint& route, unsigned frames, bool cyclic = false, unsigned reserve = WaveRtRenderWindow::minimum) {
        const auto previous = route.pin.frames();
        int64_t before = audioNow();
        route.pin.close(); route.running = false;
        if (!route.pin.open(route.id, route.capture, frames, nullptr, cyclic) || !startRoute(route, reserve)) return false;
        for (auto& client : route.clients) {
            client->underrun = client->started && !route.capture;
            SetEvent(client->event);
        }
        const auto pauseUs = std::max<int64_t>(0, audioNow() - before);
        if (route.capture) route.captureLost += unsigned(pauseUs * 48 / 1000);
        else route.referenceGap = AudioReferenceGap::PeriodChange;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: period change capture=%d frames=%u->%u pause_us=%lld",
                   route.capture, previous, route.pin.frames(), (long long)pauseUs);
        return true;
    }

    void tryFastDuplex(Endpoint& route) {
        auto* other = pair(route);
        if (route.triedFast || !other || other->triedFast || route.pin.cyclic() || other->pin.cyclic()) return;
        route.triedFast = other->triedFast = true;
        // Сначала проверяем вход, который на этом устройстве требует привязки половины по QPC.
        auto& input = route.capture ? route : *other;
        auto& output = route.capture ? *other : route;
        if (changePeriod(input, 16) && changePeriod(output, 16)) {
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: enabled 16-frame duplex on tested Realtek adapter");
            return;
        }
        if (!input.running || input.pin.frames() != 48)
            if (!changePeriod(input, 48)) fail(input, "48-frame capture after duplex probe");
        if (!output.running || output.pin.frames() != 48)
            if (!changePeriod(output, 48)) fail(output, "48-frame render after duplex probe");
    }

    void leaveFastDuplex(Endpoint& route, const char* reason) {
        auto* other = pair(route);
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: 16-frame duplex ended capture=%d reason=%s missed_packets=%llu",
                   route.capture, reason, (unsigned long long)route.missed);
        if (other && other->pin.frames() == 16 && !changePeriod(*other, 48)) fail(*other, "48-frame duplex recovery");
    }

    void recover(Endpoint& route, const char* reason) {
        if (route.capture && route.pin.cyclic()) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: timer capture returning to notifications reason=%s", reason);
            if (changePeriod(route, 48)) return;
        } else if (route.pin.cyclic()) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: cyclic render recovery reason=%s", reason);
            if (changePeriod(route, 96) || changePeriod(route, 48)) return;
        }
        if (route.pin.frames() == 16) {
            leaveFastDuplex(route, reason);
            if (changePeriod(route, 48)) return;
        }
        fail(route, reason);
    }

    void fail(Endpoint& route, const char* reason) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: fallback to WASAPI direction=%d period=%u reason=%s",
                   route.capture, route.pin.frames(), reason);
        route.pin.close(); route.running = false; route.failed = true;
        m_failed.emplace(route.id, route.capture);
        for (const auto& client : route.clients) {
            client->healthy = false;
            SetEvent(client->event);
        }
    }

    void report(Endpoint& route, int64_t now) {
        if (now - route.reportAt < 1000000) return;
        char message[256];
        if (route.missed || route.emptyWithPcm || route.captureUnsafe || route.capturePositionErrors) {
            std::snprintf(message, sizeof(message), "WaveRT: capture=%d period=%u missed_packets=%llu dma_late_with_pcm=%llu discarded_pcm=%llu recovered=%llu "
                          "unsafe_reads=%u position_errors=%u",
                          route.capture, route.pin.frames(), (unsigned long long)route.missed, (unsigned long long)route.emptyWithPcm,
                          (unsigned long long)route.discardedPcm, (unsigned long long)route.repaired, route.captureUnsafe, route.capturePositionErrors);
            audio_diag_log(&route, 2, message);
        }
        std::snprintf(message, sizeof(message), "WaveRT: capture=%d period=%u packets=%llu sources=%zu clipped_samples=%llu "
                      "ready_to_dma_max_us=%lld work_max_us=%lld estimated_period_us=%.2f", route.capture, route.pin.frames(),
                      (unsigned long long)route.packets, route.clients.size(), (unsigned long long)route.clips,
                      (long long)route.maxReadyUs, (long long)route.maxWorkUs, route.clock.period());
        audio_diag_log(&route, 3, message);
        if (route.sourceShort) {
            std::snprintf(message, sizeof(message), "WaveRT: render padding blocks=%llu source_missing=%llu silence_frames=%llu "
                          "min_ready=%u min_reserve_frames=%lld",
                          (unsigned long long)route.sourceShort, (unsigned long long)route.sourceMissingFrames,
                          (unsigned long long)route.silenceFrames, route.minPaddingReady, (long long)route.minPaddingReserve);
            audio_diag_log(&route, 2, message);
        }
        if (!route.capture && route.pin.cyclic()) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,
            "WaveRT: cyclic ring_frames=%u target_frames=%u ahead_frames=%llu min_ahead_frames=%u wait_pcm=%llu "
            "write_window_closed=%llu cursor_errors=%llu cursor_late=%llu cursor_batch_max_us=%lld position_error_frames=%lld "
            "wake_late_max_us=%lld zeroed_frames=%llu write_recheck_failed=%llu",
            route.pin.ringFrames(), route.render.target(),
            (unsigned long long)(route.render.end() - std::min(route.render.end(), route.render.play())),
            route.minAhead == UINT_MAX ? 0 : route.minAhead, (unsigned long long)route.waitingForPcm,
            (unsigned long long)route.writeClosed, (unsigned long long)route.cursorErrors, (unsigned long long)route.cursorLate,
            (long long)route.maxCursorUs, (long long)route.maxPositionError, (long long)route.maxWakeUs,
            (unsigned long long)route.zeroedFrames, (unsigned long long)route.writeRechecksFailed);
        route.maxWakeUs = route.maxCursorUs = route.maxPositionError = route.minPaddingReserve = 0;
        route.minAhead = route.minPaddingReady = UINT_MAX;
        route.sourceShort = route.sourceMissingFrames = route.silenceFrames = route.waitingForPcm = 0;
        route.discardedPcm = route.writeClosed = route.writeRechecksFailed = route.cursorErrors = route.cursorLate = route.zeroedFrames = 0;
        route.reportAt = now;
        route.packets = route.missed = route.emptyWithPcm = route.repaired = route.clips = 0;
        route.maxReadyUs = route.maxWorkUs = 0;
        route.captureUnsafe = route.capturePositionErrors = 0;
    }

    void hardwareMiss(Endpoint& route, bool ready, uint64_t frames) {
        ++route.missed;
        if (ready) ++route.emptyWithPcm;
        if (route.referenceGap == AudioReferenceGap::None) route.referenceGap = AudioReferenceGap::WaveRtUnderrun;
        for (auto& client : route.clients) if (client->started) client->underrun = true;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "WaveRT: render deadline missed cyclic=%d frames=%llu ready=%d",
            route.pin.cyclic(), (unsigned long long)frames, ready);
    }

    bool renderCyclic(Endpoint& route, int64_t now) {
        constexpr unsigned quantum = WaveRtRenderWindow::quantum;
        auto& window = route.render;
        window.setMinimum(audio_path::dma.get());
        const unsigned ring = route.pin.ringFrames();
        WaveRtRenderWindow::Samples samples{};
        for (auto& sample : samples) {
            const auto before = audioNow();
            sample.valid = route.pin.renderPosition(sample.play, sample.transfer);
            const auto after = audioNow();
            sample.at = before + (after - before) / 2;
            if (after - now >= WaveRtRenderWindow::pollBudgetUs) break;
        }
        const auto sampled = audioNow();
        route.maxCursorUs = std::max(route.maxCursorUs, sampled - now);
        unsigned readyFrames = 0;
        for (const auto& client : route.clients) if (client->started) {
            readyFrames = std::max(readyFrames, client->queued());
        }
        const bool ready = readyFrames != 0;
        const auto previousPlay = window.play();
        const auto end = window.end();
        const auto oldEndUs = end ? window.timeAt(end) : 0;
        const auto position = window.observe(samples, ring, route.pin.fifoFrames(), now, sampled);
        const bool reanchored = position == WaveRtRenderWindow::Position::Reanchored;
        if (!reanchored && (position != WaveRtRenderWindow::Position::Valid || (end && previousPlay == window.play()))) {
            if (position == WaveRtRenderWindow::Position::Late) ++route.cursorLate;
            else if (position == WaveRtRenderWindow::Position::Invalid) {
                ++route.cursorErrors;
            }
            if (!route.cursorFailedAt) route.cursorFailedAt = sampled;
            if (sampled - route.cursorFailedAt < 8000) return true;
            if (route.pin.disablePositionRegister("no advancing cursor")) { route.cursorFailedAt = sampled; return true; }
            if (sampled - route.cursorFailedAt < 250000) return true;
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: no advancing KS cursor for 250ms status=%d play=%llu",
                       int(position), (unsigned long long)window.play());
            return false;
        }
        route.cursorFailedAt = 0;
        route.maxPositionError = std::max<int64_t>(route.maxPositionError, std::abs(window.positionError()));
        const auto clear = window.clearRange(ring);
        const auto passedClear = clear.first - window.clearCursor();
        if (clear.end > clear.first) {
            unsigned play, transfer;
            const auto before = audioNow();
            if (route.pin.renderPosition(play, transfer) &&
                window.writeDeadline(clear.first, play, transfer, ring, route.pin.fifoFrames(), before, audioNow())) {
                const auto frames = (unsigned)(clear.end - clear.first);
                route.pin.writeRange(clear.first, frames, nullptr);
                window.cleared(clear.end);
                route.zeroedFrames += frames;
            }
        }
        if (!end) {
            window.prime(ring, readyFrames);
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "WaveRT: prime cleared ring play=%llu first_write=%llu ready=%u target=%u",
                        (unsigned long long)window.play(), (unsigned long long)window.start(), readyFrames, window.target());
        }
        const auto newHead = window.start();
        const auto tuneAt = audioNow();
        const auto ahead = window.reserve(tuneAt);
        if (end) route.minAhead = std::min(route.minAhead, (unsigned)std::max<int64_t>(0, ahead));
        const auto oldTarget = window.target();
        bool awaitFresh = false;
        if (end && (newHead > end || reanchored)) {
            const auto firstUs = window.timeAt(newHead);
            const uint64_t hole = reanchored ? std::max<int64_t>(0, std::llround((firstUs - oldEndUs) * 0.048)) : newHead - end;
            hardwareMiss(route, ready, hole);
            if (reanchored) route.referenceGap = AudioReferenceGap::ClockReanchor;
            route.rebuilding = true;
            if (!route.recoveryDacUs) route.recoveryDacUs = firstUs;
            unsigned discarded = 0;
            for (auto& client : route.clients) if (client->started) {
                if (reanchored) client->commitRead = client->commitWrite;
                discarded += client->discardPending(hole);
                if (client->aligning && route.recoveryDacUs == firstUs) {
                    awaitFresh = true;
                    client->wakeOnPcm.store(true, std::memory_order_release);
                }
                client->dacOriginUs.store(firstUs - frameTime(client->tail.load()), std::memory_order_relaxed);
                SetEvent(client->event);
            }
            route.discardedPcm += discarded;
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: DMA recovery reanchored=%d missed_frames=%llu discarded_fifo=%u passed_clear=%llu "
                       "first_dac_us=%lld target=%u", reanchored, (unsigned long long)hole, discarded, (unsigned long long)passedClear,
                       (long long)firstUs, oldTarget);
            window.committed(newHead); // Разрыв учитывается один раз, даже если на этом тике нет безопасной записи.
        } else if (end && !route.rebuilding) window.tune(tuneAt, ready);
        if (window.target() != oldTarget) {
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: cyclic reserve previous_frames=%u target_frames=%u predicted_frames=%lld cursor_batch_us=%lld",
                       oldTarget, window.target(), (long long)ahead, (long long)(sampled - now));
        }
        for (auto& client : route.clients) if (client->started) client->drainedTo(window.play());

        auto next = newHead;
        const auto goal = window.goal(ring);
        bool deferred = false;
        // В каждом тике ограничиваем длительность подготовки. Незакрытый запас дольём со следующего пробуждения.
        while (next + quantum <= goal && audioNow() - sampled < WaveRtRenderWindow::accessBudgetUs) {
            route.mixer.clear(quantum);
            unsigned present = 0, minReady = quantum;
            for (auto& client : route.clients) if (client->started) {
                client->add(route.mixer, quantum);
                if (client->consumedAudio || client->pending) minReady = std::min(minReady, client->pending);
                present = std::max(present, client->pending);
            }
            const auto checkedAt = audioNow();
            // Здесь уже цифровой ноль. Даём feeder дописать свежий микс в этот же квант до очередного тика.
            if (awaitFresh && !present && window.clearCursor() >= next + quantum) { deferred = true; break; }
            if (window.canWait(next, std::min(minReady, present), checkedAt)) {
                ++route.waitingForPcm; deferred = true; break;
            }
            const auto clips = route.mixer.pcm16(route.pcm.data(), quantum);
            const bool gap = route.referenceGap != AudioReferenceGap::None;
            unsigned ramp = gap || route.renderStarved ? 0 : route.rampPosition;
            for (unsigned i = 0; i < present && ramp < quantum; ++i, ++ramp)
                for (unsigned ch = 0; ch < 2; ++ch) route.pcm[2 * i + ch] =
                    int16_t(int(route.pcm[2 * i + ch]) * int(ramp) / int(quantum));
            if (present < quantum) {
                for (unsigned ch = 0; ch < 2; ++ch) {
                    const int edge = present ? route.pcm[2 * (present - 1) + ch] : gap ? 0 : route.renderEdge[ch];
                    for (unsigned i = present; i < quantum; ++i)
                        route.pcm[2 * i + ch] = int16_t(edge * int(quantum - 1 - i) / int(quantum - present));
                }
            }
            unsigned play, transfer;
            const auto before = audioNow();
            const auto deadline = route.pin.renderPosition(play, transfer)
                ? window.writeDeadline(next, play, transfer, ring, route.pin.fifoFrames(), before, audioNow()) : 0;
            if (!deadline) {
                ++route.writeRechecksFailed;
                break;
            }
            route.pin.writeRange(next, quantum, route.pcm.data());
            const auto completed = audioNow();
            // Если вытеснили прямо в копировании, часть сэмплов могла попасть в другой оборот кольца.
            if (completed - sampled >= int64_t(ring - quantum) * 1000 / 48) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: ambiguous DMA copy frame=%llu, waiting for fresh position", (unsigned long long)next);
                return true; // Ни PCM, ни reference не подтверждены. Следующий замер определит пропуск целиком.
            }
            const bool lateCopy = completed >= deadline;
            if (lateCopy) {
                hardwareMiss(route, ready, quantum);
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: DMA write crossed fetch deadline frame=%llu late_us=%lld",
                           (unsigned long long)next, (long long)(completed - deadline));
            }
            route.clips += clips; route.rampPosition = ramp;
            route.renderStarved = lateCopy || present < quantum;
            route.renderEdge[0] = route.pcm[2 * quantum - 2]; route.renderEdge[1] = route.pcm[2 * quantum - 1];
            const auto firstUs = window.timeAt(next);
            for (auto& client : route.clients) if (client->started) {
                const auto read = client->tail.load(std::memory_order_relaxed);
                if (client->pending) {
                    if (client->commitWrite - client->commitRead >= client->commits.size()) {
                        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "WaveRT: cyclic commit ledger overflow");
                        return false;
                    }
                    if (!lateCopy) client->commits[client->commitWrite++ % client->commits.size()] = {next, read, client->pending};
                    client->tail.store(read + client->pending, std::memory_order_release);
                    client->consumedAudio = true;
                }
                if (client->aligning) {
                    if (client->pending < quantum) client->tail.store(read + quantum, std::memory_order_release);
                    else client->aligning = false;
                }
                if (!lateCopy) client->submitReference(route.pcm.data(), quantum, firstUs, route.referenceGap);
            }
            if (route.recoveryDacUs && present && !lateCopy) {
                DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: DMA resumed dac_us=%lld after_safe_us=%lld pcm=%u target=%u",
                           (long long)firstUs, (long long)(firstUs - route.recoveryDacUs), present, window.target());
                route.recoveryDacUs = 0;
            }
            if (minReady < quantum) {
                const auto reserve = (int64_t)next - (int64_t)window.safe();
                route.minPaddingReserve = route.sourceShort ? std::min(route.minPaddingReserve, reserve) : reserve;
                route.minPaddingReady = std::min(route.minPaddingReady, minReady);
                ++route.sourceShort;
                route.sourceMissingFrames += quantum - minReady;
                route.silenceFrames += quantum - present;
            }
            if (!lateCopy) route.referenceGap = AudioReferenceGap::None;
            next += quantum; ++route.packets;
            window.committed(next);
            if (minReady < quantum || present < quantum) { deferred = true; break; }
        }
        if (next + quantum > goal) route.rebuilding = false;
        if (!deferred && next == newHead && next + quantum <= goal) {
            ++route.writeClosed;
            if (!route.writeFailedAt) route.writeFailedAt = sampled;
            if (sampled - route.writeFailedAt >= 250000) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: could not validate a DMA write for 250ms");
                return false;
            }
        } else route.writeFailedAt = 0;
        for (auto& client : route.clients) if (client->started) {
            client->dacOriginUs.store(window.timeAt(next) - frameTime(client->tail.load()), std::memory_order_relaxed);
            client->capacity.store(client->limit.load(std::memory_order_relaxed) +
                (unsigned)(window.goal(ring) - window.play()), std::memory_order_relaxed);
            client->dmaQueued.store(int(window.end() - std::min(window.end(),window.play())), std::memory_order_relaxed);
            client->targetFrames.store(window.target(), std::memory_order_relaxed);
            SetEvent(client->event);
        }
        route.usefulAt = sampled;
        return true;
    }

    void serviceCyclic(Endpoint& route, int64_t began) {
        if (!renderCyclic(route, began)) recover(route, "cyclic cursor or write unavailable");
        else route.maxWorkUs = std::max(route.maxWorkUs, audioNow() - began);
    }

    bool renderPacket(Endpoint& route, int64_t now) {
        const auto frames = route.pin.frames();
        const auto clockPacket = route.clock.event(now);
        uint32_t current;
        unsigned play = 0, transfer = 0;
        const bool numbered = route.pin.packetCount(current);
        if (!numbered) {
            if (!route.pin.position(play, transfer)) return false;
            const auto half = (transfer != play ? transfer : (play + route.pin.fifoFrames()) % (frames * 2)) / frames;
            current = uint32_t(packetAtHalf(route.lastRender, half, now - route.usefulAt, route.clock.period()));
        }
        if (current <= route.lastRender) return true;
        const auto target = current + 1;
        const auto counted = std::max(route.countedThrough, route.lastRender);
        if (counted >= 0 && current > counted + 1) {
            const bool ready = std::any_of(route.clients.begin(), route.clients.end(), [](const auto& client) {
                return client->started && client->head.load() > client->tail.load();
            });
            const auto hole = (unsigned)(current - counted - 1) * frames;
            hardwareMiss(route, ready, hole);
            for (auto& client : route.clients) if (client->started) route.discardedPcm += client->discardPending(hole);
            route.countedThrough = current - 1;
        }
        route.mixer.clear(frames);
        for (auto& client : route.clients) if (client->started) client->add(route.mixer, frames);
        route.clips += route.mixer.pcm16(route.pcm.data(), frames);
        auto latePacket = [&](const char* reason) {
            ++route.writeClosed;
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "WaveRT: next packet window closed reason=%s packet=%u work_us=%lld",
                reason, target, (long long)(audioNow() - now));
            // Считаем пропуск при следующем продвижении счётчика, чтобы не учесть его дважды.
            return true;
        };
        // Узкое окно проверяется повторно непосредственно перед записью. После опоздания старые кадры оставляем источнику.
        if (audioNow() - now > frameTime(frames) / 2) return latePacket("mix");
        if (numbered) {
            uint32_t check;
            if (!route.pin.packetCount(check) || check != current) return latePacket("packet moved");
        } else {
            unsigned checkPlay, checkTransfer;
            if (!route.pin.position(checkPlay, checkTransfer)) return false;
            const auto head = checkTransfer != checkPlay ? checkTransfer : (checkPlay + route.pin.fifoFrames()) % (2 * frames);
            if (head / frames != (current & 1) || frames - head % frames <= 2) return latePacket("cursor moved");
        }
        if (audioNow() - now > frameTime(frames) / 2) return latePacket("validation");
        if (!route.pin.submit(target, route.pcm.data())) return false;
        const auto submitted = audioNow();
        for (auto& client : route.clients) if (client->started) {
            // current-1 целиком вышел из DMA. Для пропуска двух событий уже оба старых пакета ушли.
            const auto slot = target % 2;
            auto played = client->end[slot];
            if (route.lastRender >= 0 && current - route.lastRender > 1) played = std::max(played, client->end[1 - slot]);
            client->played.store(played, std::memory_order_release);
            const auto end = client->tail.load(std::memory_order_relaxed) + client->pending;
            client->end[slot] = end;
            if (client->pending) {
                route.maxReadyUs = std::max(route.maxReadyUs, submitted - client->readyAt.load(std::memory_order_relaxed));
                client->consumedAudio = true;
                client->tail.store(end, std::memory_order_release);
            } else if (client->consumedAudio) {
                client->underrun = true;
            }
            if (client->aligning) {
                if (client->pending < frames) client->tail.store(end + frames - client->pending, std::memory_order_release);
                else client->aligning = false;
            }
        }
        route.lastRender = current; route.usefulAt = now;
        ++route.packets;
        const auto firstUs = int64_t(std::llround(route.clock.at(clockPacket + 1))) + frameTime(route.pin.fifoFrames());
        for (auto& client : route.clients) if (client->started) {
            client->dacOriginUs.store(firstUs + frameTime(frames) - frameTime(client->tail.load()), std::memory_order_relaxed);
            client->submitReference(route.pcm.data(), frames, firstUs, route.referenceGap);
            SetEvent(client->event);
        }
        route.referenceGap = AudioReferenceGap::None;
        return true;
    }

    void deliverCapture(Endpoint& route, int64_t packet, int64_t firstUs, unsigned half, bool measured, bool timer, int64_t now,
                        const WaveRtCaptureWindow* window = nullptr) {
        if (packet <= route.lastCapture) return;
        const auto frames = route.pin.frames();
        if (window && !window->canRead()) { ++route.captureUnsafe; return; }
        route.pin.read(half, route.pcm.data());
        if (window) {
            unsigned play, write;
            if (!route.pin.position(play, write)) { ++route.capturePositionErrors; return; }
            const auto after = WaveRtCaptureWindow::cursor(write, frames, route.captureCursorLead);
            if (!window->stillSafe(after, audioNow() - now)) { ++route.captureUnsafe; return; }
        }
        const auto skipped = route.lastCapture < 0 ? 0 : unsigned(packet - route.lastCapture - 1);
        route.lastCapture = packet; route.usefulAt = now;
        route.missed += skipped; route.repaired += timer; ++route.packets;
        for (auto& client : route.clients) if (client->started)
            client->capture(route.pcm.data(), frames, firstUs, route.captureLost + skipped * frames, measured);
        route.captureLost = 0;
    }

    // Таймер общий с выводом, уведомления о половинах буфера не нужны. Порция зависит
    // от реального продвижения DMA, не от времени с предыдущего пробуждения.
    void captureCyclic(Endpoint& route, int64_t now) {
        unsigned play = 0, read = 0;
        const auto ring = route.pin.ringFrames();
        if (!route.pin.position(play,read) || !route.drain.observe(read,ring,now)) {
            ++route.capturePositionErrors;
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: invalid capture cursor play=%u read=%u ring=%u idle_us=%lld",
                       play, read, ring, (long long)(now-route.usefulAt));
            recover(route,"capture cursor missing, stale or inconsistent");
            return;
        }
        while (route.drain.available()) {
            const auto part = route.drain.next(WaveRtMixer::maxFrames);
            const auto firstUs = now - frameTime(route.drain.available());
            route.pin.readRange(part.first,part.count,route.pcm.data());
            if (!route.pin.position(play,read) || !route.drain.commit(part.count,read,audioNow())) {
                ++route.captureUnsafe;
                recover(route,"capture cursor overtook reader");
                return;
            }
            route.usefulAt = now;
            ++route.packets;
            for (auto& client : route.clients) if (client->started)
                client->capture(route.pcm.data(),part.count,firstUs,route.captureLost,true);
            route.captureLost = 0;
        }
        route.maxWorkUs = std::max(route.maxWorkUs,audioNow()-now);
    }

    bool capturePacket(Endpoint& route, int64_t now, bool timer) {
        const auto frames = route.pin.frames();
        const auto period = frameTime(frames);
        if (!route.legacyCapture) {
            uint32_t packet;
            int64_t positionQpc;
            bool more;
            if (route.pin.readPacket(packet, positionQpc, more)) {
                // На двухпакетном кольце при накопившихся событиях берём последнюю целую половину.
                for (unsigned i = 0; more && i < 2; ++i) {
                    if (!route.pin.readPacket(packet, positionQpc, more)) return true;
                }
                if (!more) deliverCapture(route, packet, fromQpc(positionQpc), packet & 1, true, false, now);
                return true;
            }
            route.legacyCapture = true;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: capture using notification clock period=%u GETREADPACKET_error=%lu cursor_lead_frames=%u",
                       frames, GetLastError(), route.captureCursorLead);
        }
        const int64_t packet = timer ? route.lastCapture + 1 : route.clock.event(now);
        if (timer && (now < route.clock.at(packet) + 30 || now > route.clock.at(packet) + period * .62)) return true;
        if (!timer) {
            // На устойчивом периоде валидная позиция драйвера даёт завершённую половину и при цифровой тишине.
            if (frames >= 48) {
                unsigned play, write;
                const bool positioned = route.pin.position(play, write);
                const bool needPosition = route.capturePosition || route.captureCursorLead;
                if (!positioned && needPosition) { ++route.capturePositionErrors; return true; }
                if (positioned && (needPosition || write % frames != 0)) {
                    route.capturePosition = true;
                    const WaveRtCaptureWindow window(WaveRtCaptureWindow::cursor(write, frames, route.captureCursorLead), frames);
                    const auto half = window.half();
                    const auto actual = packetAtHalf(route.lastCapture, half, now - route.usefulAt, route.clock.period());
                    deliverCapture(route, actual, now - period, half, false, false, now, &window);
                    return true;
                }
            }
            const uint64_t tails[] = {route.pin.tail(0), route.pin.tail(1)};
            const bool first = tails[0] != route.tails[0], second = tails[1] != route.tails[1];
            std::copy_n(tails, 2, route.tails);
            if (first != second) {
                const auto phase = (unsigned(second) - unsigned(packet & 1)) & 1;
                if (route.phase < 0) route.phase = phase;
                else if (route.phase != int(phase)) {
                    // Дубликат после таймера обновляет снимок, но не публикуется второй раз.
                    if (packet <= route.lastCapture) return true;
                    return ++route.uncertain <= 8;
                } else route.uncertain = 0;
            }
            if (route.clock.ready() && now - route.clock.at(packet) > period * 0.62) return true;
        }
        if (route.phase >= 0)
            deliverCapture(route, packet, int64_t(route.clock.at(packet)) - period, (unsigned(packet) + route.phase) & 1,
                           false, timer, now);
        return true;
    }

    void run() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator* enumerator = nullptr;
        const HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator),
                                            reinterpret_cast<void**>(&enumerator));
        if (SUCCEEDED(hr)) m_defaultEvents = WinDefaultAudioEvents::subscribe(enumerator);
        if (!m_defaultEvents) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: default endpoint watch unavailable, using 1 s polling HRESULT=0x%08lx",
                                         (unsigned long)hr);
        DWORD task = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (!mmcss) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: MMCSS Pro Audio error=%lu", GetLastError());
        int64_t renderDue = 0, previousDue = 0;
        while (!m_stop) {
            HANDLE events[MAXIMUM_WAIT_OBJECTS]{m_control};
            Endpoint* routes[MAXIMUM_WAIT_OBJECTS]{};
            unsigned count = 1;
            bool cyclic = false;
            for (auto& route : m_endpoints) if (route.running) {
                if (route.pin.cyclic()) { cyclic = true; continue; }
                events[count] = route.pin.event();
                routes[count++] = &route;
            }
            const unsigned timerIndex = count;
            if (cyclic) {
                if (!renderDue) {
                    const auto now = audioNow();
                    renderDue = previousDue ? previousDue + 1000 : now + 1000;
                    if (renderDue <= now) renderDue += (1 + (now - renderDue) / 1000) * 1000;
                    LARGE_INTEGER due{}; due.QuadPart = -10 * (renderDue - now);
                    if (!SetWaitableTimer(m_renderTimer, &due, 0, nullptr, nullptr, FALSE)) {
                        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: render timer arm error=%lu", GetLastError());
                        for (auto& route : m_endpoints) if (route.running && route.pin.cyclic()) recover(route, "render timer");
                        renderDue = 0;
                        continue;
                    }
                }
                events[count++] = m_renderTimer;
            } else {
                if (renderDue) CancelWaitableTimer(m_renderTimer);
                renderDue = previousDue = 0;
            }
            DWORD wake = WaitForMultipleObjects(count, events, FALSE, count > 1 ? 10 : INFINITE);
            if (m_stop) break;
            if (wake == WAIT_OBJECT_0) {
                std::list<std::packaged_task<bool()>> work;
                { std::lock_guard guard(m_lock); work.swap(m_commands); }
                for (auto& command : work) command();
                for (auto& route : m_endpoints) {
                    if (route.running && route.pin.cyclic() && route.recoveryDacUs &&
                        std::any_of(route.clients.begin(), route.clients.end(), [](const auto& c) { return c->started && c->queued(); }))
                        serviceCyclic(route, audioNow());
                }
                continue;
            }
            int64_t now = audioNow();
            if (cyclic && wake == WAIT_OBJECT_0 + timerIndex) {
                const auto expected = renderDue; previousDue = expected; renderDue = 0;
                for (auto& route : m_endpoints) if (route.running && route.pin.cyclic()) {
                    const auto began = audioNow();
                    route.maxWakeUs = std::max(route.maxWakeUs, began - expected);
                    if (route.capture) captureCyclic(route, began);
                    else serviceCyclic(route, began);
                }
            } else if (wake > WAIT_OBJECT_0 && wake - WAIT_OBJECT_0 < count) {
                auto& route = *routes[wake - WAIT_OBJECT_0];
                if (!(route.capture ? capturePacket(route, now, false) : renderPacket(route, now))) {
                    recover(route, "packet position/submission");
                } else {
                    route.maxWorkUs = std::max(route.maxWorkUs, audioNow() - now);
                    if (!route.capture) for (auto& input : m_endpoints) {
                        if (!input.running || !input.capture || !input.legacyCapture || input.capturePosition || input.phase < 0 || !input.clock.ready()) continue;
                        const auto expected = input.clock.at(input.lastCapture + 1) + 30;
                        auto current = audioNow();
                        if (expected - current > 100 || expected - now > frameTime(route.pin.frames()) / 2) continue;
                        while (current < expected) { YieldProcessor(); current = audioNow(); }
                        const bool timer = WaitForSingleObject(input.pin.event(), 0) != WAIT_OBJECT_0;
                        if (!capturePacket(input, current, timer)) recover(input, "capture phase");
                    }
                }
            } else if (wake != WAIT_TIMEOUT) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: dispatcher wait error=%lu", GetLastError());
                for (auto& route : m_endpoints) if (route.running) fail(route, "event wait");
            }
            for (auto& route : m_endpoints) if (route.running) {
                if (!route.pin.cyclic() && now - route.usefulAt > 250000) recover(route, "no safe packet for 250ms");
                else if (route.capture && route.pin.frames() == 16 && route.missed > 4) recover(route, "repeated missed capture packets");
                else report(route, now);
            }
        }
        m_endpoints.clear();
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (m_defaultEvents) m_defaultEvents->unsubscribe(enumerator);
        if (enumerator) enumerator->Release();
        if (SUCCEEDED(com)) CoUninitialize();
    }

    WinDefaultAudioEvents* m_defaultEvents = nullptr; // Жив от первой команды до завершения диспетчера.
    HANDLE m_control;
    HANDLE m_renderTimer = nullptr;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
    std::mutex m_lock;
    std::list<std::packaged_task<bool()>> m_commands;
    std::list<Endpoint> m_endpoints;
    std::set<std::pair<std::wstring, bool>> m_failed; // Отказы отдельных MMDevice endpoint и направления.
};

static std::shared_ptr<WaveRtDispatcher> dispatcher() {
    static auto instance = std::make_shared<WaveRtDispatcher>();
    return instance;
}

bool wavert_enabled() { return enabled.load(); }
void wavert_set_enabled(bool value) {
    if (enabled.exchange(value) == value) return;
    if (value) dispatcher()->setEnabled(true);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: preference enabled=%d", value);
}
void wavert_allow_render_retry(const wchar_t* id) { dispatcher()->allowRenderRetry(id); }

WaveRtAudio::WaveRtAudio(std::shared_ptr<WaveRtDispatcher> owner, std::shared_ptr<Client> client)
    : m_dispatcher(std::move(owner)), m_client(std::move(client)) {}
WaveRtAudio::~WaveRtAudio() { m_dispatcher->detach(m_client); }
std::unique_ptr<WaveRtAudio> WaveRtAudio::open(const wchar_t* id, Capture capture, Reference reference, WaveRtOpenFailure* failure, bool timedMixer) {
    if (failure) *failure = WaveRtOpenFailure::Unavailable;
    if (!wavert_enabled()) return {};
    auto client = std::make_shared<Client>();
    if (!client->event) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "WaveRT: client event error=%lu", GetLastError()); return {}; }
    client->followDefault = !id || !*id;
    client->timedMixer = timedMixer;
    client->capture = std::move(capture);
    client->reference = std::move(reference);
    auto owner = dispatcher();
    if (!owner->attach(client, id ? std::wstring(id) : std::wstring{}, failure)) return {};
    if (failure) *failure = WaveRtOpenFailure::None;
    return std::unique_ptr<WaveRtAudio>(new WaveRtAudio(std::move(owner), std::move(client)));
}
bool WaveRtAudio::start() { return m_dispatcher->setStarted(m_client, true); }
void WaveRtAudio::stop() { m_dispatcher->setStarted(m_client, false); }
int WaveRtAudio::dmaQueued() const { return m_client->dmaQueued.load(std::memory_order_relaxed); }
unsigned WaveRtAudio::ringFrames() const { return m_client->dmaRingFrames.load(std::memory_order_relaxed); }
unsigned WaveRtAudio::periodFrames() const { return m_client->period.load(std::memory_order_relaxed); }
WaveRtAudio::State WaveRtAudio::state() {
    auto& client = *m_client;
    const auto period = client.period.load();
    const auto read = client.tail.load(std::memory_order_acquire), written = client.head.load(std::memory_order_acquire);
    const auto played = client.played.load(std::memory_order_acquire);
    const auto limit = client.limit.load(std::memory_order_relaxed);
    const unsigned pending = unsigned(written - std::min(read, written));
    const auto origin = client.dacOriginUs.load(std::memory_order_relaxed);
    const auto first = std::max(read, written);
    return {period, unsigned(written - std::min(played, written)), limit - std::min(limit, pending), client.capacity.load(std::memory_order_relaxed),
            played, client.healthy.load(), client.underrun.exchange(false), origin ? origin + frameTime(first) : 0,
            client.generation.load(std::memory_order_acquire), client.dmaRingFrames.load(std::memory_order_relaxed),
            client.targetFrames.load(std::memory_order_relaxed), first};
}
void WaveRtAudio::drainReference() {
    auto& client = *m_client;
    auto read = client.refRead.load(std::memory_order_relaxed);
    const auto end = client.refWrite.load(std::memory_order_acquire);
    for (; read != end; client.refRead.store(++read, std::memory_order_release)) {
        const auto& block = client.refBlocks[read % client.refBlocks.size()];
        if (block.generation == client.generation.load(std::memory_order_relaxed))
            client.reference(block.pcm.data(), block.frames, block.at, block.gap);
    }
}
unsigned WaveRtAudio::write(const int16_t* stereo, unsigned frames) {
    return m_client->write(stereo, frames, 1.0f / 32768.0f, m_client->generation.load(std::memory_order_relaxed), 0);
}
unsigned WaveRtAudio::write(const float* stereo, unsigned frames, unsigned generation, uint64_t firstFrame) {
    return m_client->write(stereo, frames, 1.0f, generation, firstFrame);
}
intptr_t WaveRtAudio::event() const { return reinterpret_cast<intptr_t>(m_client->event); }
bool WaveRtAudio::isDefault() const { return m_client->followDefault; }
bool WaveRtAudio::defaultChanged() const {
    return m_dispatcher->checkDefault(*m_client);
}
uint64_t WaveRtAudio::route() const { return endpointRoute(m_client->endpoint.c_str()); }

uint64_t WaveRtAudio::endpointRoute(const wchar_t* id) {
    if (!id || !*id) return 0;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (; *id; ++id) { hash ^= uint16_t(*id); hash *= UINT64_C(1099511628211); }
    return hash;
}
#endif

#include "pipewire_capture.h"
#include "pipewire_cycles.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <set>
#include <string>
#include <sched.h>
#include <semaphore>
#include <thread>
#include <utility>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include "../src/audio_event_queue.h"
#include "debug_config.h"
#include "u_async.h"

using namespace std::chrono;
static int64_t nowUs() { return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count(); }

// Только при открытии и после join. Настройки графа PipeWire вне нашего узла не меняем.
using Profile = std::pair<std::string, unsigned>;
static unsigned requestedPeriod(const Profile& profile, bool promote = false) {
    static std::mutex lock;
    static std::set<Profile> larger;
    const std::lock_guard guard(lock);
    if (promote) larger.insert(profile);
    return larger.count(profile) ? 128 : 64;
}

struct PipeWireCapture::Impl {
    static constexpr int Buffers = 32;
    PipeWireCapture& owner;
    Receive receive;
    std::thread reader;
    std::binary_semaphore opened{0};
    std::atomic<bool> running{false};
    pw_loop* loop = nullptr;
    pw_stream* stream = nullptr;
    spa_source* ready = nullptr;
    bool gap = false;
    unsigned stride = 0;
    std::atomic<unsigned> buffers{0};
    std::atomic<int64_t> startUs{0};
    std::atomic<int> signalError{0};
    std::atomic<int> policy{-1}, priority{0};
    unsigned waitingForRt = 0; // До opened читатель считает буферы, поступившие до назначения RT графу.
    PipeWireCycles cycles;
    Profile profile;
    unsigned requested = 0;
    int64_t reportUs = 0, lastDrainUs = 0;
    struct Stats {
        int64_t expected = 0, cycle = 0, longestDrain = 0, longestInterval = 0;
        unsigned peak = 0, gaps = 0, invalid = 0, untimed = 0, batches = 0, frames = 0;
        unsigned size = 0, offset = 0, limit = 0;
        unsigned forward = 0, backward = 0, confirmed = 0;
        int flags = 0;
    } stats;
    AudioEventQueue<Stats, 32> reports; // Читатель не ждёт форматирования сообщений, блокировки лога или fflush.
    std::atomic<unsigned> lostReports{0};

    Impl(PipeWireCapture& capture, Receive callback) : owner(capture), receive(std::move(callback)) {}
    ~Impl() {
        running = false;
        if (reader.joinable()) {
            const int rc = pw_loop_signal_event(loop, ready);
            if (rc < 0 && rc != -EAGAIN) DEBUG_ERROR(DEBUG_CATEGORY_CALL, "pipewire-input: stop wake error=%d", rc);
            reader.join();
        }
        report();
        if (stats.peak) logStats(stats);
        if (requested == 64 && cycles.largerPeriod()) {
            const auto next = requestedPeriod(profile, true);
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: repeated cycle skips source=%s channels=%u next_request=%u",
                       profile.first.c_str(), profile.second, next);
        }
        if (stream) pw_stream_destroy(stream); // Отключает RT-производителя до уничтожения ready.
        if (ready) pw_loop_destroy_source(loop, ready);
        if (loop) pw_loop_destroy(loop);
        DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "pipewire-input: closed last_frames=%u signal_error=%d", owner.period(), signalError.load());
    }

    static void logStats(const Stats& s) {
        if (s.invalid) DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: invalid chunks=%u first_size=%u offset=%u max=%u flags=%d",
                                 s.invalid, s.size, s.offset, s.limit, s.flags);
        if (s.gaps || s.invalid || s.untimed || s.forward || s.backward || s.confirmed) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: gaps=%u invalid_buffers=%u no_clock=%u first_cycle_us=%lld expected_us=%lld "
                       "delta_us=%lld frames=%u peak_batch=%u max_drain_us=%lld max_interval_us=%lld forward=%u backward=%u confirmed=%u",
                       s.gaps, s.invalid, s.untimed, (long long)s.cycle, (long long)s.expected, (long long)(s.cycle - s.expected),
                       s.frames, s.peak, (long long)s.longestDrain, (long long)s.longestInterval, s.forward, s.backward, s.confirmed);
        } else {
            DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "pipewire-input: frames=%u multi_reads=%u peak_batch=%u max_drain_us=%lld max_interval_us=%lld",
                        s.frames, s.batches, s.peak, (long long)s.longestDrain, (long long)s.longestInterval);
        }
    }

    void report() {
        Stats snapshot;
        while (reports.pop(snapshot)) logStats(snapshot);
        if (const auto lost = lostReports.exchange(0))
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: lost diagnostic summaries=%u", lost);
    }

    // В RT-потоке только неблокирующее пробуждение. Несколько уведомлений могут объединиться.
    static void process(void* data) {
        auto& self = *static_cast<Impl*>(data);
        if (!self.owner.period()) {
            sched_param params{};
            const int type = sched_getscheduler(0);
            self.priority = sched_getparam(0, &params) == 0 ? params.sched_priority : -1;
            self.policy = type < 0 ? -2 : type & ~SCHED_RESET_ON_FORK;
        }
        int rc = pw_loop_signal_event(self.loop, self.ready);
        if (rc < 0 && rc != -EAGAIN) {
            self.signalError = rc;
            self.owner.m_failed = true;
        }
    }

    static void state(void* data, pw_stream_state old, pw_stream_state next, const char* error) {
        auto& self = *static_cast<Impl*>(data);
        if ((next == PW_STREAM_STATE_ERROR || (next == PW_STREAM_STATE_UNCONNECTED && self.running)) &&
            !self.owner.m_failed.exchange(true)) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: %s -> %s error=%s", pw_stream_state_as_string(old),
                       pw_stream_state_as_string(next), error ? error : "disconnected");
        }
    }

    void consume(const pw_buffer& buffer) {
        const auto* raw = buffer.buffer;
        const auto* d = raw && raw->n_datas == 1 ? &raw->datas[0] : nullptr;
        const auto* c = d ? d->chunk : nullptr;
        if (!c || !d->data || c->offset > d->maxsize || c->size > d->maxsize - c->offset ||
            !c->size || c->size % stride || c->offset % sizeof(int16_t) || (c->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
            if (!stats.invalid++) {
                stats.size = c ? c->size : 0;
                stats.offset = c ? c->offset : 0;
                stats.limit = d ? d->maxsize : 0;
                stats.flags = c ? c->flags : 0;
            }
            if (startUs.load()) gap = true;
            return;
        }

        const unsigned frames = c->size / stride;
        const int64_t duration = int64_t(frames) * 1000000 / 48000;
        const int64_t cycle = int64_t(buffer.time / 1000);
        // Первый process под нагрузкой может прийти до ответа RTKit. Пока потребители не запущены,
        // возвращаем эти буферы PipeWire и проверяем приоритет повторно, не удлиняя таймаут открытия.
        if (!owner.period() && policy != SCHED_RR && policy != SCHED_FIFO && ++waitingForRt < Buffers) return;
        if (!owner.m_frames.exchange(frames)) opened.release();
        const auto since = startUs.load();
        if (!since || (cycle && cycle < since)) return;

        // Время каждого блока берём из его цикла, даже когда проснулись сразу на несколько блоков.
        pw_time clock{};
        const bool measured = cycle && pw_stream_get_time_n(stream, &clock, sizeof(clock)) >= 0 && clock.rate.num && clock.rate.denom;
        int64_t first = (cycle ? cycle : nowUs()) - duration;
        if (measured) {
            first = cycle - clock.delay * 1000000 * clock.rate.num / clock.rate.denom - int64_t(clock.buffered) * 1000000 / 48000;
        } else ++stats.untimed;
        const auto sample = cycles.observe(cycle, frames, gap);
        stats.forward += sample.forward;
        stats.backward += sample.backward;
        stats.confirmed += sample.confirmed;
        // Не принимаем компенсированное движение часов за два выпадения PCM.
        // Уже полученные данные не держим ещё цикл в ожидании проверки метки.
        gap |= sample.confirmed;
        if (!stats.cycle && (gap || sample.forward || sample.backward)) {
            stats.cycle = cycle;
            stats.expected = cycle - sample.delta;
        }
        stats.gaps += gap;
        auto* pcm = reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(d->data) + c->offset);
        receive(pcm, frames, first, measured, gap);
        gap = false;
    }

    // Один читатель. Забираем всё доступное, возвращая каждый буфер сразу после передачи PCM.
    void drain() {
        const auto start = nowUs();
        unsigned count = 0;
        while (running) {
            auto* buffer = pw_stream_dequeue_buffer(stream);
            if (!buffer) break;
            consume(*buffer);
            ++count;
            int rc = pw_stream_queue_buffer(stream, buffer);
            if (rc < 0) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "pipewire-input: cannot return buffer result=%d", rc);
                owner.m_failed = true;
                return;
            }
            uasync_realtime_checkpoint();
        }
        if (!count) return;
        stats.peak = std::max(stats.peak, count);
        stats.batches += count > 1;
        stats.frames = owner.period();
        if (lastDrainUs) stats.longestInterval = std::max(stats.longestInterval, start - lastDrainUs);
        lastDrainUs = start;
        const auto now = nowUs();
        stats.longestDrain = std::max(stats.longestDrain, now - start);
        if (!reportUs) reportUs = now + 5000000;
        if (now < reportUs) return;
        if (!reports.push(stats)) ++lostReports;
        stats = {};
        reportUs = now + 5000000;
    }

    // У читателя свой цикл без GUI и сетевых блокировок. Поток графа продолжает наполнять очередь PipeWire.
    void readLoop() {
        uasync_request_realtime_worker("mic-reader", 9);
        const int scheduler = sched_getscheduler(0) & ~SCHED_RESET_ON_FORK;
        if (scheduler != SCHED_RR && scheduler != SCHED_FIFO) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: reader RT priority unavailable, using shared PulseAudio");
            owner.m_failed = true;
            opened.release();
            return;
        }
        pw_loop_enter(loop);
        while (running && owner.healthy()) {
            const int rc = pw_loop_iterate(loop, 250);
            if (rc < 0 && rc != -EINTR) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "pipewire-input: loop failed result=%d", rc);
                owner.m_failed = true;
            }
            uasync_realtime_checkpoint();
        }
        pw_loop_leave(loop);
        if (!owner.period()) opened.release();
    }

    int connect(const char* name, unsigned channels) {
        static std::once_flag initialized;
        std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
        if (!pw_check_library_version(1, 0, 5)) return -ENOTSUP; // pw_buffer.time
        loop = pw_loop_new(nullptr);
        if (!loop) return -ENOMEM;
        ready = pw_loop_add_event(loop, [](void* data, uint64_t) { static_cast<Impl*>(data)->drain(); }, this);
        if (!ready) return -ENOMEM;
        static const pw_stream_events events = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.state_changed = state;
            e.process = process;
            e.add_buffer = [](void* data, pw_buffer*) { ++static_cast<Impl*>(data)->buffers; };
            e.remove_buffer = [](void* data, pw_buffer*) { --static_cast<Impl*>(data)->buffers; };
            return e;
        }();
        // Для минимальной устойчивой задержки общего входа запрашиваем 64 кадра (1,33 мс при 48 кГц).
        // При 32 на ALC274 под полной нагрузкой пропадали циклы самого источника даже при RT-приоритете.
        // Буферы страхуют опоздание читателя. Каждый сигнал должен сразу вычитать всё доступное.
        // Проверка без записи звука: test_audio_recovery --pipewire-queue <source> with-output 30.
        profile = {name, channels};
        requested = requestedPeriod(profile);
        auto* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_NODE_NAME, "vibechat-microphone", PW_KEY_TARGET_OBJECT, name, "node.dont-fallback", "true",
            PW_KEY_NODE_LATENCY, requested == 64 ? "64/48000" : "128/48000", nullptr);
        if (!props) return -ENOMEM;
        stream = pw_stream_new_simple(loop, "VibeChat microphone", props, &events, this);
        if (!stream) return errno ? -errno : -EIO;

        stride = channels * sizeof(int16_t);
        uint8_t bytes[1024];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof(bytes));
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_S16_LE;
        info.rate = 48000;
        info.channels = channels;
        info.position[0] = channels == 1 ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL;
        if (channels == 2) info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[] = {
            spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info),
            static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(Buffers), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
                SPA_PARAM_BUFFERS_size, SPA_POD_CHOICE_RANGE_Int(8192 * stride, 32 * stride, INT32_MAX),
                SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride)))
        };
        auto flags = pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_DONT_RECONNECT |
                                     PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_ASYNC);
        int rc = pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY, flags, params, 2);
        if (rc < 0) return rc;
        running = true;
        try {
            reader = std::thread(&Impl::readLoop, this);
        } catch (const std::system_error& error) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "pipewire-input: cannot start reader: %s", error.what());
            return -EAGAIN;
        }
        if (!opened.try_acquire_for(milliseconds(500))) return -ETIMEDOUT;
        if (!owner.healthy() || buffers < 2) return -EIO;
        const char* scheduler = policy == SCHED_RR ? "RR" : policy == SCHED_FIFO ? "FIFO" : "other";
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "pipewire-input: shared source=%s channels=%u rate=48000 frames=%u buffers=%u policy=%s priority=%d "
                   "buffers_before_rt=%u requested=%u", name, channels, owner.period(), buffers.load(), scheduler, priority.load(), waitingForRt, requested);
        if (policy != SCHED_RR && policy != SCHED_FIFO) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: graph RT priority unavailable policy=%d, using shared PulseAudio", policy.load());
            return -EAGAIN;
        }
        return 0;
    }
};

PipeWireCapture::PipeWireCapture(Receive receive) : m(std::make_unique<Impl>(*this, std::move(receive))) {}
PipeWireCapture::~PipeWireCapture() { m.reset(); }
void PipeWireCapture::start() { m->startUs = nowUs(); }
void PipeWireCapture::report() { m->report(); }

std::unique_ptr<PipeWireCapture> PipeWireCapture::open(const char* name, unsigned channels, Receive receive) {
    if (!name || !*name || (channels != 1 && channels != 2) || !receive) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "pipewire-input: invalid source, channel count or consumer");
        return {};
    }
    auto capture = std::unique_ptr<PipeWireCapture>(new PipeWireCapture(std::move(receive)));
    int rc = capture->m->connect(name, channels);
    if (rc < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "pipewire-input: cannot open source=%s channels=%u result=%d", name, channels, rc);
        return {};
    }
    return capture;
}

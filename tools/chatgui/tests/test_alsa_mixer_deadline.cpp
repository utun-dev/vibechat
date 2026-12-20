/* Измеряет реальный AudioDevice writer на null/ALSA. Аппаратный режим пишет только тишину. */
#include "../src/audio_device.h"
#include "../src/alsa_queue_jitter.h"
#include "../transport/stream_audio_device.h"
#include "debug_config.h"
#include <QCoreApplication>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono;
bool realDevice = false;
std::atomic<unsigned> snapshots{0}, writes{0};
unsigned largestWrite = 0; // Обновляет только writer, читаем после close.
int64_t nowUs() { return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count(); }
int64_t cpuUs() {
    timespec t{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t)) std::abort();
    return t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
}

extern "C" stream_audio_device* __real_stream_audio_device_open_alsa_deadline(ma_backend, const ma_device_id*, intptr_t, int*);
extern "C" stream_audio_device* __wrap_stream_audio_device_open_alsa_deadline(ma_backend backend, const ma_device_id* id,
                                                                               intptr_t wake, int* error) {
    if (realDevice) return __real_stream_audio_device_open_alsa_deadline(backend, id, wake, error);
    auto* out = stream_audio_device_open(ma_backend_null, nullptr, STREAM_ALSA_DEADLINE_RING, wake);
    if (error) *error = out ? 0 : -ENODEV;
    return out;
}

extern "C" struct stream_audio_device_state __real_stream_audio_device_state(stream_audio_device*);
extern "C" struct stream_audio_device_state __wrap_stream_audio_device_state(stream_audio_device* device) {
    ++snapshots;
    auto state = __real_stream_audio_device_state(device);
    if (!realDevice) { state.output_at = nowUs(); state.output_delay = state.queued; }
    return state;
}

extern "C" int __real_stream_audio_device_write(stream_audio_device*, const int16_t*, unsigned);
extern "C" int __wrap_stream_audio_device_write(stream_audio_device* out, const int16_t* pcm, unsigned frames) {
    ++writes;
    largestWrite = std::max(largestWrite, frames);
    return __real_stream_audio_device_write(out, pcm, frames);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    AlsaQueueJitter window;
    if (window.sample(0,100).valid() || window.sample(1000,120).spread()!=20 ||
        window.sample(100000,118).spread()!=20 || window.sample(1999999,119).spread()!=20 ||
        window.sample(2000000,120).spread()!=2 || window.sample(4100000,70).valid() ||
        window.sample(4100100,70).spread()!=0) {
        std::fprintf(stderr, "ALSA jitter history contains expired samples or misses a peak\n");
        return 1;
    }
    realDevice = argc >= 3 && !std::strcmp(argv[1], "--hardware");
    const unsigned seconds = realDevice && argc >= 4 ? std::strtoul(argv[3], nullptr, 10) : 2;
    const bool stall = realDevice && argc > 4 && !std::strcmp(argv[4], "--stall");
    if (!seconds || seconds > 120 || (!realDevice && argc != 1) || (stall && seconds < 2)) return 2;
    debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN); debug_set_category_level(DEBUG_CATEGORY_CALL, DEBUG_LEVEL_INFO);
    ma_context context{};
    const ma_backend backend = realDevice ? ma_backend_alsa : ma_backend_null;
    if (ma_context_init(&backend, 1, nullptr, &context) != MA_SUCCESS) return 1;
    ma_device_id id{};
    if (realDevice) std::snprintf(id.alsa, sizeof(id.alsa), "%s", argv[2]);

    AudioDevice output;
    int error = 0;
    uint64_t frames = 0;
    unsigned xruns = 0, reanchors = 0, initial = 0;
    std::atomic<bool> inject{false};
    std::vector<int64_t> delay;
    delay.reserve(size_t(seconds + 1) * 1700);
    if (!output.initExclusiveOutput(&context, realDevice ? &id : nullptr,
        [&](const void*, void* pcm, unsigned count) {
            std::fill_n(static_cast<float*>(pcm), 2 * count, 0.f);
            if (inject.exchange(false)) std::this_thread::sleep_for(milliseconds(15));
        },
        [&](const int16_t*, unsigned count, int64_t pts, AudioReferenceGap gap) {
            if (!frames) initial = count;
            frames += count;
            xruns += gap == AudioReferenceGap::AlsaUnderrun;
            reanchors += gap == AudioReferenceGap::ClockReanchor;
            if (gap == AudioReferenceGap::None && delay.size() < delay.capacity()) delay.push_back(pts - nowUs());
        }, error)) {
        std::fprintf(stderr, "ALSA writer probe open failed error=%d (%s)\n", error, std::strerror(-error));
        ma_context_uninit(&context); return 1;
    }

    const auto at = nowUs(), cpu = cpuUs();
    if (!output.start()) { output.close(); ma_context_uninit(&context); return 1; }
    if (stall) { std::this_thread::sleep_for(milliseconds(seconds * 500)); inject = true; }
    std::this_thread::sleep_until(steady_clock::time_point(microseconds(at + int64_t(seconds) * 1000000)));
    const bool started = output.started();
    const auto path = output.pathInfo();
    output.close();
    const auto elapsed = nowUs() - at, cpuTime = cpuUs() - cpu;
    ma_context_uninit(&context);

    std::sort(delay.begin(), delay.end());
    const auto p50 = delay.empty() ? 0 : delay[delay.size() / 2];
    const auto p95 = delay.empty() ? 0 : delay[(delay.size() * 95 - 1) / 100];
    std::printf("ALSA writer device=%s duration_us=%lld cpu_us=%lld frames=%llu snapshots=%u writes=%u xruns=%u reanchors=%u "
                "delay_p50_us=%lld delay_p95_us=%lld\n", realDevice ? id.alsa : "null", (long long)elapsed, (long long)cpuTime,
                (unsigned long long)frames, snapshots.load(), writes.load(), xruns, reanchors, (long long)p50, (long long)p95);
    std::printf("ALSA mixer initial_frames=%u largest_write_frames=%u\n", initial, largestWrite);
    std::printf("ALSA DMA ring=%u period=%u target=%u last=%d post_write_frames=%d..%d jitter_ms=%.3f\n",
                path.ring, path.period, path.target, path.queued, path.jitter.low, path.jitter.high, path.jitter.spread()/48.);
    if (!path.jitter.valid() || unsigned(path.jitter.high) > path.ring || path.queued < 0 ||
        output.pathInfo().jitter.valid()) {
        std::fprintf(stderr, "ALSA mixer jitter missing, out of range or still visible after close\n");
        return 1;
    }
    if (!started || frames < uint64_t(seconds) * 45000 || delay.empty() || (stall && !xruns)) return 1;
    if (largestWrite != 30 || (!realDevice && initial != 120)) {
        std::fprintf(stderr, "ALSA low-latency mixer changed quantum or initial fill, repeat the loaded acoustic test\n");
        return 1;
    }
    if (!realDevice && snapshots > writes * 3) {
        std::fprintf(stderr, "ALSA writer polled too often on paced null backend\n"); return 1;
    }
}

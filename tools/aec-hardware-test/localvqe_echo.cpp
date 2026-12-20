#include "localvqe_echo.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <semaphore>
#include <thread>
#include <cmath>

#include "debug_config.h"
#include "timed_aec.h"

#ifdef AEC_TEST_HAVE_LOCALVQE
#include "audio_event_queue.h"
#include "localvqe_api.h"
#include <samplerate.h>
#endif

namespace aec_test {

#ifdef AEC_TEST_HAVE_LOCALVQE

struct LocalVqeEcho::Impl {
    // Три шага модели покрывают накопление блока, вычисление, resampling и фазу такта 10 мс.
    static constexpr unsigned ModelRate = 16000, Hop = 256, Seed = Rate * 48 / 1000;
    localvqe_ctx_t context = 0;
    SRC_STATE* down = nullptr;
    SRC_STATE* up = nullptr;
    bool initialized = false;
    unsigned filled = 0, head = 0, queued = 0;
    std::array<float, 4096> fifo{};
    struct Request {
        uint64_t generation = 0;
        std::array<float, Hop> mic{}, ref{};
    };
    struct Result {
        uint64_t generation = 0;
        int error = 0;
        std::array<float, Hop> pcm{};
    };
    Request input;
    AudioEventQueue<Request, 32> requests;
    AudioEventQueue<Result, 32> results;
    std::counting_semaphore<64> wake{0};
    std::atomic<bool> running{false}, inferenceOverflow{false};
    std::atomic<uint64_t> generation{0}, hops{0};
    std::atomic<int64_t> lastUs{0}, maxUs{0};
    std::thread worker;

    ~Impl() {
        if (worker.joinable()) { running = false; wake.release(); worker.join(); }
        if (context) localvqe_free(context);
        if (down) src_delete(down);
        if (up) src_delete(up);
    }

    bool convert(SRC_STATE* src, const float* in, unsigned n, float* out, unsigned capacity, double ratio,
                 unsigned& produced, const char* stage) {
        SRC_DATA io{};
        io.data_in = in; io.input_frames = n; io.data_out = out; io.output_frames = capacity; io.src_ratio = ratio;
        const int rc = src_process(src, &io);
        if (rc || io.input_frames_used != long(n)) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: SRC %s failed rc=%d (%s) consumed=%ld expected=%u",
                        stage, rc, src_strerror(rc), io.input_frames_used, n);
            return false;
        }
        produced = unsigned(io.output_frames_gen);
        return true;
    }

    void infer() {
        uint64_t applied = 0;
        Request request;
        Result result;
        while (true) {
            wake.acquire();
            if (!running.load(std::memory_order_relaxed)) break;
            if (!requests.pop(request) || request.generation != generation.load(std::memory_order_acquire)) continue;
            if (applied != request.generation) {
                localvqe_reset(context);
                applied = request.generation;
            }
            result.generation = applied;
            const auto start = nowUs();
            result.error = localvqe_process_frame_f32(context, request.mic.data(), request.ref.data(), Hop, result.pcm.data());
            const auto elapsed = nowUs() - start;
            lastUs.store(elapsed, std::memory_order_relaxed);
            maxUs.store(std::max(elapsed, maxUs.load(std::memory_order_relaxed)), std::memory_order_relaxed);
            hops.fetch_add(1, std::memory_order_relaxed);
            if (result.error) {
                DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: inference failed rc=%d detail=%s", result.error, localvqe_last_error(context));
            }
            if (result.generation == generation.load(std::memory_order_acquire) && !results.push(result))
                inferenceOverflow = true;
        }
    }

    bool drain() {
        if (inferenceOverflow.exchange(false)) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: inference output queue overrun");
            return false;
        }
        Result result;
        const auto current = generation.load(std::memory_order_acquire);
        while (results.pop(result)) {
            if (result.generation != current) continue;
            if (result.error) return false;
            std::array<float, 3 * Hop + 64> pcm{};
            unsigned frames = 0;
            if (!convert(up, result.pcm.data(), Hop, pcm.data(), pcm.size(), 3., frames, "48k output")) return false;
            if (frames > fifo.size() - queued) {
                DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: output FIFO overrun queued=%u produced=%u", queued, frames);
                return false;
            }
            for (unsigned i = 0; i < frames; ++i) fifo[(head + queued++) % fifo.size()] = pcm[i];
        }
        return true;
    }
};

bool LocalVqeEcho::available() { return true; }

LocalVqeEcho::LocalVqeEcho(const char* modelPath) : m(std::make_unique<Impl>()) {
    if (!modelPath || !*modelPath) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: missing GGUF model path");
        return;
    }
    m->context = localvqe_new(modelPath);
    if (!m->context) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: cannot load model path=%s detail=%s", modelPath, localvqe_last_error(m->context));
        return;
    }
    const int rate = localvqe_sample_rate(m->context), hop = localvqe_hop_length(m->context);
    if (rate != int(Impl::ModelRate) || hop != int(Impl::Hop)) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: incompatible model rate=%d hop=%d path=%s", rate, hop, modelPath);
        return;
    }
    int error = 0;
    m->down = src_new(SRC_SINC_FASTEST, 2, &error);
    if (m->down) m->up = src_new(SRC_SINC_FASTEST, 1, &error);
    if (!m->down || !m->up) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: cannot create SRC (%s)", src_strerror(error));
        return;
    }
    if (!reset()) return;
    try {
        m->running = true;
        m->worker = std::thread(&Impl::infer, m.get());
    } catch (const std::exception& e) {
        m->initialized = false; m->running = false;
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: failed to start inference worker: %s", e.what());
        return;
    }
    DEBUG_INFO(DEBUG_CATEGORY_AEC, "localvqe-aec: CPU model ready path=%s rate=%d hop=%d render=mono "
               "fifo_delay_ms=48 pcm_offset_frames=%u", modelPath, rate, hop, captureDelayFrames());
}

bool LocalVqeEcho::valid() const { return m->initialized; }

bool LocalVqeEcho::reset() {
    m->initialized = false;
    if (!m->context || !m->down || !m->up) return false;
    m->input.generation = m->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    m->inferenceOverflow.store(false, std::memory_order_relaxed);
    const int down = src_reset(m->down), up = src_reset(m->up);
    if (down || up) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: SRC reset failed down=%d up=%d", down, up);
        return false;
    }
    m->filled = m->head = 0; m->queued = Impl::Seed;
    std::fill_n(m->fifo.begin(), m->queued, 0.f);
    m->initialized = true;
    return true;
}

bool LocalVqeEcho::process(const MumbleMicFrame& mic, const int16_t* stereo, int16_t* clean) {
    if (!valid()) return false;
    std::array<float, MumbleFrame * 2> pcm{};
    for (unsigned i = 0; i < MumbleFrame; ++i) {
        pcm[2 * i] = mic.pcm[i] / 32768.f;
        pcm[2 * i + 1] = (int(stereo[2 * i]) + stereo[2 * i + 1]) / 65536.f;
    }
    std::array<float, Impl::Hop * 2> samples{};
    unsigned produced = 0;
    if (!m->convert(m->down, pcm.data(), MumbleFrame, samples.data(), Impl::Hop, 1. / 3, produced, "16k input")) return false;
    for (unsigned i = 0; i < produced; ++i) {
        m->input.mic[m->filled] = samples[2 * i];
        m->input.ref[m->filled++] = samples[2 * i + 1];
        if (m->filled == Impl::Hop) {
            m->filled = 0;
            if (!m->requests.push(m->input)) {
                DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: inference request queue overrun");
                return false;
            }
            m->wake.release();
        }
    }
    if (!m->drain()) return false;
    if (m->queued < MumbleFrame) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: output FIFO underrun queued=%u needed=%u", m->queued, MumbleFrame);
        return false;
    }
    for (unsigned i = 0; i < MumbleFrame; ++i) {
        const float sample = m->fifo[(m->head + i) % m->fifo.size()];
        clean[i] = std::isfinite(sample) ? int16_t(std::lround(32768 * std::clamp(sample, -1.f, 32767 / 32768.f))) : 0;
    }
    m->head = (m->head + MumbleFrame) % m->fifo.size(); m->queued -= MumbleFrame;
    return true;
}

LocalVqeStats LocalVqeEcho::stats() const {
    return {m->hops.load(std::memory_order_relaxed), m->lastUs.load(std::memory_order_relaxed) / 1000.,
            m->maxUs.load(std::memory_order_relaxed) / 1000.};
}

#else

struct LocalVqeEcho::Impl {};
bool LocalVqeEcho::available() { return false; }
LocalVqeEcho::LocalVqeEcho(const char*) { DEBUG_ERROR(DEBUG_CATEGORY_AEC, "localvqe-aec: profile unavailable (build with LocalVQE)"); }
bool LocalVqeEcho::valid() const { return false; }
bool LocalVqeEcho::reset() { return false; }
bool LocalVqeEcho::process(const MumbleMicFrame&, const int16_t*, int16_t*) { return false; }
LocalVqeStats LocalVqeEcho::stats() const { return {}; }

#endif
LocalVqeEcho::~LocalVqeEcho() = default;

} // namespace aec_test

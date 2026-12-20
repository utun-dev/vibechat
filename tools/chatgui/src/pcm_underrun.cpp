#include "pcm_underrun.h"
#include "../../../src/call/voice_gap.h"
#include "../../../lib/debug_config.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace {
constexpr unsigned hop = VOICE_GAP_HISTORY / 2;
constexpr unsigned end = VOICE_GAP_TAIL;
constexpr float scale = 1.f / 32768.f;

float curve(unsigned i, unsigned frames) {
    if (i >= frames || frames <= 1) return 1.f;
    float t = float(i) / (frames - 1);
    return t * t * (3.f - 2.f * t);
}

int16_t quantize(float value) {
    return int16_t(std::clamp(value * 32768.f, -32768.f, 32767.f));
}
}

// Один спящий поток для всех дорожек. Блокировка списка используется только при подключении,
// отключении и фоновом расчёте. RT публикует задание через один слот и никогда не ждёт FFT.
struct PcmUnderrun::Async {
    struct Worker {
        std::mutex lock;
        std::vector<Async*> tracks;
        std::atomic<unsigned> wake{0};
        std::atomic<bool> stop{false};
        std::thread thread;

        Worker() : thread([this] { run(); }) {}
        ~Worker() { stop = true; signal(); thread.join(); }
        void signal() { wake.fetch_add(1); wake.notify_one(); }
        void run() {
            unsigned seen = 0;
            while (!stop.load()) {
                wake.wait(seen);
                seen = wake.load();
                while (!stop.load()) {
                    std::lock_guard guard(lock);
                    // Новые провалы обслуживаем раньше опережающей подготовки второго блока.
                    const auto first = std::find_if(tracks.begin(), tracks.end(), [](Async* a) { return a->job.load() != 0; });
                    if (first != tracks.end()) (*first)->start();
                    else if (std::none_of(tracks.begin(), tracks.end(), [](Async* a) { return a->generate(); })) break;
                }
            }
        }
        static std::shared_ptr<Worker> acquire() {
            static std::mutex create;
            static std::weak_ptr<Worker> weak;
            std::lock_guard guard(create);
            auto result = weak.lock();
            if (!result) weak = result = std::make_shared<Worker>();
            return result;
        }
    };
    struct Block {
        std::atomic<uint64_t> ready{0}; // Ноль освобождает слот для worker.
        unsigned at = 0;
        int16_t pcm[hop * 2];
    } blocks[2];
    std::shared_ptr<Worker> worker = Worker::acquire();
    voice_gap history{}, snapshot{}, synth{}; // RT, передача RT → worker, только worker.
    std::atomic<uint64_t> job{0}, current{0};
    bool enabled = false;
    uint64_t serial = 0, generating = 0; // serial меняет RT, generating меняет worker.

    Async() {
        history.channels = 2;
        std::lock_guard guard(worker->lock);
        worker->tracks.push_back(this);
        voice_gap_init(&synth, 2);
        enabled = synth.dsp != nullptr;
    }
    ~Async() {
        std::lock_guard guard(worker->lock);
        std::erase(worker->tracks, this);
        voice_gap_destroy(&synth);
    }
    void cancel() {
        current.store(0);
        for (auto& b : blocks) b.ready.store(0);
    }
    bool request() {
        if (!enabled || job.load() || !voice_gap_audible(&history)) return false;
        snapshot = history;
        current.store(++serial);
        job.store(serial);
        worker->signal();
        return true;
    }
    // Только worker. Окно передано целиком, источник вправе сразу продолжить приём новых данных.
    void start() {
        const auto token = job.load();
        if (token != current.load()) { job.store(0); return; }
        // После отмены прежний расчёт мог успеть опубликовать результат. Единственный worker
        // освобождает оба слота до первой публикации нового поколения.
        for (auto& b : blocks) b.ready.store(0);
        auto* dsp = synth.dsp;
        synth = snapshot;
        synth.dsp = dsp;
        generating = token;
        job.store(0);
        voice_gap_begin(&synth);
        generate();
    }
    bool generate() {
        if (!generating || generating != current.load() || synth.offset >= synth.length) return false;
        auto& b = blocks[synth.offset / hop % 2];
        if (b.ready.load()) return false;
        b.at = synth.offset;
        const unsigned n = voice_gap_peek(&synth, b.pcm, hop);
        if (!n) return false;
        voice_gap_commit(&synth, n);
        if (generating == current.load()) b.ready.store(generating);
        return true;
    }

    const int16_t* read(unsigned at) {
        auto& b = blocks[at / hop % 2];
        const auto tag = b.ready.load();
        if (tag != serial) return nullptr;
        if (b.at != at / hop * hop) {
            b.ready.store(0);
            worker->signal();
            return nullptr;
        }
        return b.pcm + 2 * (at % hop);
    }
    void release(unsigned at) {
        blocks[at / hop % 2].ready.store(0);
        worker->signal();
    }
    float past(unsigned back, unsigned ch) const {
        const unsigned index = (history.head + VOICE_GAP_HISTORY - 1 - back) % VOICE_GAP_HISTORY;
        return history.history[index * 2 + ch] * scale;
    }
};

PcmUnderrun::PcmUnderrun(Mode mode, unsigned ramp) : fade(ramp) {
    if (mode == Mode::PaulStretch) {
        try {
            async = std::make_unique<Async>();
        } catch (const std::exception& e) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "PCM gap worker unavailable, using fade to silence: %s", e.what());
        }
    }
}

PcmUnderrun::~PcmUnderrun() {
    if (totals.episodes) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,
        "PCM underrun episodes=%llu mirror_frames=%llu stretch_frames=%llu silence_frames=%llu late=%llu",
        (unsigned long long)totals.episodes, (unsigned long long)totals.mirror, (unsigned long long)totals.stretch,
        (unsigned long long)totals.silence, (unsigned long long)totals.late);
}

void PcmUnderrun::reset(bool newSession) {
    if (newSession) totals = {};
    if (async) {
        if (pending) async->cancel();
        async->history.head = async->history.kept = 0;
    }
    pending = false;
    offset = rise = mirror = 0;
    last[0] = last[1] = 0;
}

float PcmUnderrun::blend(float value, unsigned frame, unsigned channel) const {
    const unsigned left = active() ? fade : rise;
    if (frame >= left) return value;
    const auto base = active() ? last[channel] : from[channel];
    return base + (value - base) * curve(fade - left + frame, fade);
}

float PcmUnderrun::media(int16_t value, unsigned frame, unsigned channel) const {
    return blend(value * scale, frame, channel) * 32768.f;
}

void PcmUnderrun::resume(unsigned frames) {
    if (pending) {
        if (async) {
            async->cancel();
            if (active()) async->history.head = async->history.kept = 0;
        }
        if (active()) {
            rise = fade;
            std::copy_n(last, 2, from);
        }
        pending = false;
        offset = 0;
    }
    rise -= std::min(frames, rise);
}

void PcmUnderrun::commitMedia(const int16_t* pcm, unsigned frames) {
    if (!frames) return;
    float edge[2];
    for (unsigned ch = 0; ch < 2; ++ch) edge[ch] = blend(pcm[2 * (frames - 1) + ch] * scale, frames - 1, ch);
    resume(frames);
    std::copy_n(edge, 2, last);
    if (async) voice_gap_history(&async->history, pcm, frames);
}

unsigned PcmUnderrun::peekLocal(float* out, unsigned frames, unsigned quantum) {
    if (!frames) return 0;
    if (!pending) {
        pending = true;
        std::copy_n(last, 2, fall);
        mirror = async && async->request() ? std::min(async->history.kept, std::max(240u, quantum)) : 0;
        dspAt = end;
        fadeAt = mirror ? end : 0;
    }
    const unsigned n = std::min(frames, hop - offset % hop);
    const int16_t* dsp = nullptr;
    if (mirror && offset < end && fadeAt == end) {
        if (dspAt == end && offset >= 2 * mirror) {
            ++totals.late;
            async->cancel();
            fadeAt = offset;
            fall[0] = fall[1] = 0;
        } else {
            dsp = async->read(offset);
            if (dsp && dspAt == end) dspAt = offset;
            if (!dsp && dspAt != end) {
                ++totals.late;
                async->cancel();
                fadeAt = offset;
                std::copy_n(last, 2, fall);
            }
        }
    }
    for (unsigned i = 0; i < n; ++i) {
        const unsigned at = offset + i;
        for (unsigned ch = 0; ch < 2; ++ch) {
            float value = 0;
            if (at >= end) value = 0;
            else if (at >= fadeAt) value = fall[ch] * (1.f - curve(at - fadeAt, fade));
            else {
                if (at < mirror) value = async->past(at, ch);
                else if (at < 2 * mirror) value = async->past(2 * mirror - at - 1, ch) * (1.f - curve(at - mirror, mirror));
                if (dsp) value += (dsp[2 * i + ch] * scale - value) * curve(at - dspAt, 48);
            }
            out[2 * i + ch] = value;
        }
    }
    return n;
}

void PcmUnderrun::commitLocal(const float* out, unsigned frames) {
    if (!frames) return;
    if (!offset) ++totals.episodes;
    std::copy_n(out + 2 * (frames - 1), 2, last);
    const auto next = std::min(end, offset + frames);
    const auto copied = std::min({next, 2 * mirror, dspAt}) - std::min({offset, 2 * mirror, dspAt});
    const auto until = std::min(next, fadeAt);
    const auto stretched = until - std::min(until, std::max(offset, dspAt));
    totals.mirror += copied;
    totals.stretch += stretched;
    totals.silence += frames - copied - stretched;
    if (mirror && next != offset && next % hop == 0) async->release(offset);
    offset = next;
}

void PcmUnderrun::render(int16_t* pcm, unsigned real, unsigned frames, unsigned quantum) {
    if (real) {
        const unsigned size = std::min(real, active() ? fade : rise);
        // До изменения начала блока сохранить исходную историю.
        const auto previous = active() ? fade : rise;
        float start[2];
        std::copy_n(active() ? last : from, 2, start);
        commitMedia(pcm, real);
        for (unsigned i = 0; i < size; ++i)
            for (unsigned ch = 0; ch < 2; ++ch) {
                auto& v = pcm[2 * i + ch];
                v = quantize(start[ch] + (v * scale - start[ch]) * curve(fade - previous + i, fade));
            }
    }
    float local[2 * 480];
    while (real < frames) {
        const auto n = peekLocal(local, std::min(480u, frames - real), quantum);
        for (unsigned i = 0; i < 2 * n; ++i) pcm[real * 2 + i] = quantize(local[i]);
        commitLocal(local, n);
        real += n;
    }
}

void PcmUnderrun::mixMedia(float* out, const float* pcm, unsigned frames) {
    if (!frames) return;
    float edge[2]{};
    for (unsigned i = 0; i < frames; ++i) {
        for (unsigned ch = 0; ch < 2; ++ch) {
            edge[ch] = blend(pcm[2 * i + ch], i, ch);
            out[2 * i + ch] += edge[ch];
        }
    }
    resume(frames);
    std::copy_n(edge, 2, last);
    if (async) {
        int16_t block[2 * 480];
        while (frames) {
            const unsigned n = std::min(frames, 480u);
            for (unsigned i = 0; i < n * 2; ++i) block[i] = quantize(pcm[i]);
            voice_gap_history(&async->history, block, n);
            pcm += 2 * n;
            frames -= n;
        }
    }
}

void PcmUnderrun::mixLocal(float* out, unsigned frames) {
    float block[2 * 480];
    const unsigned quantum = frames;
    while (frames) {
        const auto n = peekLocal(block, std::min(480u, frames), quantum);
        for (unsigned i = 0; i < 2 * n; ++i) out[i] += block[i];
        commitLocal(block, n);
        out += 2 * n;
        frames -= n;
    }
}

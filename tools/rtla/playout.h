/* Очередь PCM одного источника. Писатель — worker после SRC, читатель — DAW.
 * Обе позиции выражены в кадрах хоста. После старта read движется и без PCM: просроченные кадры не повторяются. */
#pragma once

#include "protocol.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>

namespace rtla {

// Одинаковый короткий линейный переход на входе SRC и при нехватке готового PCM в DAW.
class Declick {
public:
    void reset(unsigned rate) { *this = {}; length = std::max(1u, rate / 1500); }
    void transition() { anchor = last; remaining = length; }
    void missing(bool missing) { if (missing != gap) { gap = missing; transition(); } }
    float sample(unsigned ch, float value) {
        if (remaining) value += (anchor[ch] - value) * (float(remaining - 1) / float(length));
        return last[ch] = value;
    }
    void finishFrame() { if (remaining) --remaining; }

private:
    std::array<float, maxChannels> last{}, anchor{};
    unsigned length = 1, remaining{};
    bool gap{};
};

class Playout {
public:
    struct Push { bool ok; unsigned expired; }; // Часть блока SRC уже выдана DAW как пропуск.
    struct Mix {
        unsigned timeline, missing, trimmed; // Кадры после старта, нехватка PCM, сброс для ограничения задержки.
        float peak{}; // Максимум модуля реально добавленного в выход отсчёта по всем каналам до суммирования источников.
    };

    // Только при остановленном аудиопотоке и worker. min и max применяет владелец, ёмкость здесь физическая.
    void setup(unsigned frames, unsigned ch, unsigned rate) {
        capacity = 1;
        while (capacity < frames) capacity *= 2;
        channels = ch; hostRate = rate; pcm.assign(size_t(capacity) * ch, 0.f);
        read.store(0); write.store(0); fade.reset(rate);
    }

    unsigned depth(unsigned ceiling) const {
        const auto w = write.load(std::memory_order_acquire), r = read.load(std::memory_order_acquire);
        return w > r ? unsigned(std::min<uint64_t>(w - r, ceiling)) : 0;
    }

    // При смене эпохи сначала abandon() у читателя, после его ack — rebase() у писателя.
    void abandon() {
        read.store(std::max(read.load(std::memory_order_relaxed), write.load(std::memory_order_acquire)), std::memory_order_release);
        fade.reset(hostRate);
    }
    void rebase() { write.store(read.load(std::memory_order_acquire), std::memory_order_release); }

    Push push(const float* in, unsigned frames) noexcept {
        auto w = write.load(std::memory_order_relaxed);
        const auto r = read.load(std::memory_order_acquire), end = w + frames;
        if (end > r && end - r > capacity) return {false, 0};
        const unsigned expired = r > w ? unsigned(std::min<uint64_t>(frames, r - w)) : 0;
        w += expired; in += expired * channels; frames -= expired;
        if (frames) {
            const auto first = std::min(frames, capacity - unsigned(w & (capacity - 1)));
            std::memcpy(at(w), in, size_t(first) * channels * sizeof(float));
            if (first < frames) std::memcpy(pcm.data(), in + first * channels, size_t(frames - first) * channels * sizeof(float));
        }
        write.store(end, std::memory_order_release);
        return {true, expired};
    }

    // Первый звук можно начать внутри блока, сохранив min после его выдачи. Дальше пропуск не останавливает шкалу.
    Mix mix(float* const* out, unsigned frames, unsigned min, unsigned ceiling, bool started) noexcept {
        const auto w = write.load(std::memory_order_acquire), old = read.load(std::memory_order_relaxed);
        auto r = std::max(old, w > ceiling ? w - ceiling : 0);
        const unsigned ready = w > r ? unsigned(w - r) : 0, trimmed = unsigned(r - old);
        if (!started && ready <= min) return {0, 0, 0};
        const unsigned n = started ? frames : std::min(frames, ready - min), have = std::min(n, ready);
        if (trimmed) fade.transition();
        if (!started) { fade.missing(true); fade.missing(false); }
        float peak = 0.f;
        for (unsigned i = 0; i < n; ++i) {
            const bool missing = i >= have;
            fade.missing(missing);
            const float* in = missing ? nullptr : at(r + i);
            for (unsigned ch = 0; ch < channels; ++ch) {
                const float value = fade.sample(ch, in ? in[ch] : 0.f);
                if (out[ch]) {
                    out[ch][frames - n + i] += value;
                    peak = std::max(peak, std::abs(value));
                }
            }
            fade.finishFrame();
        }
        read.store(r + n, std::memory_order_release);
        return {n, n - have, trimmed, peak};
    }

private:
    float* at(uint64_t frame) { return pcm.data() + size_t(frame & (capacity - 1)) * channels; }
    std::vector<float> pcm;
    Declick fade;
    unsigned channels{}, capacity{}, hostRate{};
    alignas(64) std::atomic<uint64_t> read{0};
    alignas(64) std::atomic<uint64_t> write{0};
};

} // namespace rtla

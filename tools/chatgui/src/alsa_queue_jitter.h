/* Скользящий размах заполнения кольца ALSA. Один поток на устройство, замер до вычитки или после полного кванта вывода.
 * Время в мкс берём из уже сделанного снимка ALSA. Пересчёт 20 интервалов только раз в 100 мс.
 * После XRUN, смены запаса или остановки начинаем новое окно, не смешивая разные режимы. */
#pragma once
#include "audio_path.h"
#include <array>
#include <cstdint>

class AlsaQueueJitter {
public:
    // Вызывать только в аудиопотоке либо при остановленном устройстве.
    void reset() {
        bins = {};
        window = {};
        latest.store(-1, std::memory_order_relaxed);
        published.store({}, std::memory_order_relaxed);
    }

    // Возвращает минимум и максимум за последние 2 с с точностью до 100 мс, без выделения памяти.
    audio_path::QueueRange sample(int64_t atUs, int frames) {
        const auto tick = atUs / 100000;
        auto& current = bins[tick % bins.size()];
        if (current.tick != tick) {
            current = {tick, {}};
            window = {};
            for (const auto& bin : bins) {
                if (bin.tick >= 0 && tick - bin.tick < int64_t(bins.size())) window.merge(bin.range);
            }
        }
        const Range point{frames, frames, 1};
        current.range.merge(point);
        window.merge(point);
        audio_path::QueueRange range;
        if (window.count >= 2) range = {window.low, window.high};
        latest.store(frames, std::memory_order_relaxed);
        published.store(range, std::memory_order_relaxed);
        return range;
    }

    // GUI и журнал получают обе границы одним атомарным чтением.
    audio_path::QueueRange range() const { return published.load(std::memory_order_relaxed); }
    void describe(audio_path::Device& device) const {
        device.queued = latest.load(std::memory_order_relaxed);
        device.jitter = range();
    }

private:
    struct Range {
        int low = 0, high = 0, count = 0; // Границы и число снимков в данном интервале.
        void merge(const Range& r) {
            if (!r.count) return;
            low = count ? std::min(low, r.low) : r.low;
            high = count ? std::max(high, r.high) : r.high;
            count += r.count;
        }
    };
    struct Bin { int64_t tick = -1; Range range; };
    std::array<Bin,20> bins{};
    Range window;
    static_assert(std::atomic<audio_path::QueueRange>::is_always_lock_free);
    std::atomic<audio_path::QueueRange> published{audio_path::QueueRange{}};
    std::atomic<int> latest{-1}; // Последнее заполнение в той же фазе цикла, -1 пока измерений нет.
};

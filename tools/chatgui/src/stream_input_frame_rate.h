/* FPS на входе кодировщика. Считаем 20 завершённых интервалов по 100 мс, без собственного таймера. */
#pragma once
#include <array>
#include <cstdint>
#include <mutex>

class StreamInputFrameRate {
public:
    // Сброс перед новой публикацией.
    void reset() {
        const std::lock_guard guard(m_lock);
        m_samples = {};
    }

    // Число новых исходных кадров, без учёта числа полос. При чтении IPC их может быть несколько.
    void add(uint64_t nowUs, unsigned frames = 1) {
        const std::lock_guard guard(m_lock);
        const uint64_t tick = nowUs / BucketUs;
        auto& sample = m_samples[tick % m_samples.size()];
        if (sample.tick != tick) sample = {tick, 0};
        sample.frames += frames;
    }

    // Читает скользящее двухсекундное окно, заканчивающееся на последней границе 100 мс.
    double fps(uint64_t nowUs) const {
        const std::lock_guard guard(m_lock);
        const uint64_t end = nowUs / BucketUs;
        uint64_t frames = 0;
        for (const auto& sample : m_samples)
            if (sample.tick < end && end - sample.tick <= CompleteBuckets) frames += sample.frames;
        return frames * 1000000.0 / (CompleteBuckets * BucketUs);
    }

private:
    static constexpr uint64_t BucketUs = 100000, CompleteBuckets = 20;
    struct Sample { uint64_t tick = 0, frames = 0; };
    mutable std::mutex m_lock;
    std::array<Sample, CompleteBuckets + 1> m_samples{}; // Последний интервал ещё заполняется.
};

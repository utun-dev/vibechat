/* Сколько PCM можно убрать догоном перед выводом. Один потребитель вызывает observe перед чтением PCM.
 * Остаток — готовые кадры сверх ближайшей порции, может быть отрицательным. Задержка = время чтения − PTS чтения.
 * Минимум за 2 с приводим к текущей задержке. При паузе прежний запас растёт, при ускорении уменьшается.
 * Если в худший момент до рабочего минимума не хватало 2 мс, а с тех пор добавилось 7 мс задержки, можно снять 5 мс.
 * Храним минимум по 50 мс. Старейший неполный интервал учитываем целиком, чтобы не потерять просадку. */
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

class StreamAudioReserveHistory {
public:
    struct Estimate {
        int64_t minimum; // Худший остаток после ближайшей порции, приведённый к текущей задержке (кадры).
        unsigned gain; // Сколько кадров разрешено убрать с учётом рабочего запаса.
    };
    // now и pts — мкс монотонных часов и позиция PCM. Из пересчитанного минимума один раз вычитается
    // текущий рабочий запас сверх ближайшей порции. Возвращает допустимый выигрыш в целых кадрах 48 кГц.
    Estimate observe(int64_t now, int64_t pts, int64_t remainingFrames, unsigned protectedFrames) {
        const int64_t period = now / bucketUs;
        const int64_t us = now - pts;
        const int64_t delayFrames = us / 1000 * 48 + (us % 1000 * 48 + (us >= 0 ? 500 : -500)) / 1000;
        const int64_t normalized = remainingFrames - delayFrames;
        auto& current = m_buckets[period % m_buckets.size()];
        if (current.period == period) current.minimum = std::min(current.minimum, normalized);
        else current = {period, normalized};
        int64_t minimum = normalized;
        for (const auto& b : m_buckets)
            if (b.period >= 0 && b.period >= period - periods && b.period <= period) minimum = std::min(minimum, b.minimum);
        minimum += delayFrames;
        return {minimum, unsigned(std::max<int64_t>(0, minimum - protectedFrames))};
    }
private:
    static constexpr int64_t bucketUs = 50000, periods = 2000000 / bucketUs;
    struct Bucket { int64_t period = -1, minimum = 0; };
    std::array<Bucket, periods + 1> m_buckets{};
};

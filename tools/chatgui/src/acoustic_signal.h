/* Локальная акустическая метка и оценка задержки по входным отсчётам 48 кГц.
 * makeSweep вызывается до запуска, locate — вне RT по окну interval с начала метки.
 * На выход подаётся только синтетический сигнал. */
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>

namespace acoustic {
constexpr unsigned interval = 9847, window = 48 * 175;
using Sweep = std::array<int16_t, 720>;
static_assert(window + Sweep{}.size() < interval);

// 15 мс с плавным входом и выходом.
inline Sweep makeSweep() {
    Sweep s;
    for (unsigned i = 0; i < s.size(); ++i) {
        const double t = double(i) / s.size();
        const double phase = 2 * 3.141592653589793 * i * (900 + 2400 * t) / 48000;
        const double gain = std::min({1.0, i / 48.0, (s.size() - i - 1) / 48.0});
        s[i] = int16_t(3800 * gain * std::sin(phase));
    }
    return s;
}

struct Peak {
    unsigned frames = 0; // От начала метки до пика корреляции.
    double score = 0; // Нормированная корреляция 0..1.
    bool valid() const { return score >= 0.25; }
};

// Вычитаем низкочастный фон симметричным окном после захвата, не сдвигая метку.
// Нормированная корреляция допускает разную громкость и инверсию фазы микрофона.
inline Peak locate(const Sweep& s, const int16_t* raw) {
    std::array<int, interval> filtered;
    for (unsigned i = 0; i < interval; ++i) {
        const auto radius = std::min({23u, i, interval - 1 - i});
        filtered[i] = raw[i] - std::accumulate(raw + i - radius, raw + i + radius + 1, 0) / int(2 * radius + 1);
    }
    const int* input = filtered.data();
    Peak best;
    const auto energy = std::inner_product(s.begin(), s.end(), s.begin(), int64_t(0));
    int64_t power = 0;
    for (unsigned i = 0; i < s.size(); ++i) power += int64_t(input[i]) * input[i];
    for (unsigned i = 0; i <= window; ++i) {
        if (i) {
            const int last = input[i + s.size() - 1], first = input[i - 1];
            power += int64_t(last) * last - int64_t(first) * first;
        }
        if (!power) continue;
        const auto dot = std::inner_product(s.begin(), s.end(), input + i, int64_t(0));
        const double score = std::abs(double(dot)) / std::sqrt(double(power) * energy);
        if (score > best.score) best = {i, score};
    }
    return best;
}
} // namespace acoustic

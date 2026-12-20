/* Компрессор готового float PCM одного видео. Микшер вызывает process после DSP и склейки,
 * до пользовательской громкости. Один коэффициент на все каналы, без lookahead и выделений памяти. */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

class VideoCompressor {
public:
    static constexpr std::array<int, 6> Options{0, 10, 20, 30, 40, 50}; // 0 отключает обработку, остальные — предел в дБ.

    // Вызывать между блоками под блокировкой микшера. Изменение предела сохраняет текущую огибающую.
    void configure(int db) {
        if (!db) *this = {};
        else {
            ceiling = std::pow(10.f, db / 20.f);
            gain = std::min(gain, ceiling);
        }
    }

    // frames — число кадров на канал, speed — мгновенная скорость со знаком в начале блока.
    void process(float* pcm, uint64_t frames, unsigned rate, unsigned channels, double speed) {
        if (!ceiling || !pcm) return;
        const unsigned block = rate / 50;
        while (frames) {
            const unsigned n = unsigned(std::min<uint64_t>(frames, block - used));
            float peak = 0;
            for (unsigned i = 0; i < n * channels; ++i) {
                const auto x = pcm[i];
                peak = std::max(peak, std::abs(x));
                energy += double(x) * x;
            }
            used += n;
            blockPeak = std::max(blockPeak, peak);
            // Оценка уровня как у рации (RMS + половина пика), история 200 мс и текущие 20 мс.
            levels[index] = std::sqrt(float(energy / (used * channels))) + .5f * blockPeak;
            const auto envelope = *std::max_element(levels.begin(), levels.end());
            const float target = std::min(ceiling, .7079458f / std::max(.0001f, envelope)); // −3 дБFS.
            const float seconds = float(n) / rate;
            const auto previous = gain;
            if (target < gain) gain = std::max(target, gain / std::pow(10.f, seconds));
            else if (std::abs(speed) >= .1 && peak > 0) gain = std::min(target, gain * std::exp2(seconds));
            else held += n;

            // Пока огибающая догоняет резкий пик, ограничиваем оба канала одинаково.
            const float limit = peak > 0 ? 1.f / peak : ceiling;
            if (limit < std::max(previous, gain)) limited += n;
            for (unsigned i = 0; i < n; ++i) {
                const float factor = std::min(limit, previous + (gain - previous) * ((i + 1.f) / n));
                for (unsigned ch = 0; ch < channels; ++ch) *pcm++ *= factor;
            }
            frames -= n;
            processed += n;
            if (used == block) {
                index = (index + 1) % levels.size();
                used = 0;
                energy = blockPeak = 0;
            }
        }
    }

    float gainDb() const { return 20.f * std::log10(gain); } // Текущая огибающая, дБ.
    uint64_t processed = 0, held = 0, limited = 0; // Всего кадров, рост запрещён, сработала защита от пика.
private:
    std::array<float, 11> levels{}; // Кольцо уровней по 20 мс.
    unsigned index = 0, used = 0; // Индекс текущего блока и принятые кадры в нём.
    double energy = 0; // Сумма квадратов по всем каналам блока.
    float blockPeak = 0, gain = 1, ceiling = 0; // Пик блока, текущее усиление и линейный предел.
};

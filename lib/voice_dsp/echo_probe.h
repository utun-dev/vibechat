/* Численная диагностика AEC. В DSP-потоке сравнивает raw/clean с уже выровненным стереореференсом.
 * Хранит только короткую прореженную историю в памяти и не пишет PCM в лог. */
#pragma once

#include "mumble_echo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace voice_dsp {

class EchoProbe {
public:
    struct Match {
        double delayMs; // >0: микрофон отстаёт от выровненного референса. <0: для AEC референс слишком поздний.
        unsigned channel; // 0=L, 1=R.
        double rawCorrelation, cleanCorrelation, correlatedAttenuationDb;
    };

    void reset() { m_count = m_next = 0; m_previous = {}; }

    /* raw/clean указывают на один канал одной пары по времени, stride — число каналов PCM. */
    void append(const int16_t* raw, const int16_t* clean, const int16_t* reference, unsigned frames = Rate / 50, unsigned stride = 1) {
        for (unsigned first = 0; first + Decimation <= frames; first += Decimation) {
            std::array<float, 4> means{};
            for (unsigned i = first; i < first + Decimation; ++i) {
                means[0] += raw[i * stride]; means[1] += clean[i * stride]; means[2] += reference[2 * i]; means[3] += reference[2 * i + 1];
            }
            auto& item = m_history[m_next];
            // Первая разность усреднённых отсчётов убирает DC и ослабляет периодические басы при поиске акустической задержки.
            for (unsigned c = 0; c < means.size(); ++c) {
                means[c] /= Decimation * 32768.f;
                item[c] = means[c] - m_previous[c];
            }
            m_previous = means;
            m_next = (m_next + 1) % m_history.size();
            m_count = std::min(m_count + 1, m_history.size());
        }
    }

    std::optional<Match> measure() const {
        if (m_count != m_history.size()) return std::nullopt;
        auto chronological = m_history;
        std::rotate(chronological.begin(), chronological.begin() + m_next, chronological.end());
        double rawPower = 0, cleanPower = 0;
        for (int i = Past; i < Past + Window; ++i) {
            rawPower += chronological[i][0] * chronological[i][0];
            cleanPower += chronological[i][1] * chronological[i][1];
        }
        Match best{};
        if (rawPower < 1e-8) return std::nullopt;
        for (int delay = -Future; delay <= Past; ++delay) {
            std::array<double, 2> rawDot{}, cleanDot{}, power{};
            for (int i = Past; i < Past + Window; ++i) {
                const auto& mic = chronological[i];
                const auto& reference = chronological[i - delay];
                for (unsigned c = 0; c < 2; ++c) {
                    const double ref = reference[2 + c];
                    power[c] += ref * ref; rawDot[c] += ref * mic[0]; cleanDot[c] += ref * mic[1];
                }
            }
            for (unsigned c = 0; c < 2; ++c) {
                if (power[c] < 1e-8) continue;
                const double corr = std::abs(rawDot[c]) / std::sqrt(power[c] * rawPower);
                if (corr <= best.rawCorrelation) continue;
                best = {delay * 1000. * Decimation / Rate, c, corr,
                        cleanPower > 1e-8 ? std::abs(cleanDot[c]) / std::sqrt(power[c] * cleanPower) : 0.,
                        20 * std::log10(std::abs(rawDot[c]) / std::max(std::abs(cleanDot[c]), 1e-8))};
            }
        }
        return best.rawCorrelation >= 0.15 ? std::optional{best} : std::nullopt;
    }

private:
    static constexpr unsigned Decimation = 24;
    static_assert(MumbleFrame % Decimation == 0);
    static constexpr int Past = 700, Future = 200, Window = 400; // 2 кГц, задержка от -100 до +350 мс.
    std::array<std::array<float, 4>, Past + Future + Window> m_history{};
    std::array<float, 4> m_previous{};
    size_t m_next = 0, m_count = 0;
};

} // namespace voice_dsp

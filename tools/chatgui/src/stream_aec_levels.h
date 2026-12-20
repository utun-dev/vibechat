/* Измеритель трансляции. Разность AEC по одному блоку, вход — над минимумом полного окна 500 мс.
 * Используется одним владельцем, PCM не хранит. clearWindow сохраняет найденный минимум. */
#pragma once

#include "voice_dsp/aec_band_meter.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

class StreamAecLevels {
public:
    static constexpr unsigned WindowUs = 500000;
    static constexpr unsigned Blocks = WindowUs / voice_dsp::AecBandMeter::BlockUs;

    struct Reading {
        int deltaDb10; // После − до по текущему блоку.
        std::optional<int> aboveNoiseDb10; // Нет до заполнения окна.
        std::optional<bool> gateOpen() const {
            if (!aboveNoiseDb10) return std::nullopt;
            return *aboveNoiseDb10 > 100 && deltaDb10 > -50;
        }
    };

    Reading push(voice_dsp::AecBandEnergy energy, bool measureNoise = true) {
        Reading result{int(std::lround(10 * (db(energy.after) - db(energy.before)))), std::nullopt};
        if (!measureNoise) return result;
        if (m_count == Blocks) m_sum -= m_before[m_next];
        else ++m_count;
        m_before[m_next] = energy.before; m_sum += energy.before;
        m_next = (m_next + 1) % Blocks;
        if (m_count == Blocks) {
            const double level = db(m_sum / Blocks);
            if (!m_floor || level < *m_floor) m_floor = level;
            result.aboveNoiseDb10 = int(std::lround(10 * (level - *m_floor)));
        }
        return result;
    }

    void clearWindow() { m_next = m_count = 0; m_sum = 0; }

    void resetNoiseFloor() { clearWindow(); m_floor.reset(); }

    std::optional<double> noiseFloorDb() const { return m_floor; }

private:
    static double db(double power) { return 10 * std::log10(std::clamp(power, 1e-9, 1.0)); }
    std::array<double, Blocks> m_before{};
    unsigned m_next = 0, m_count = 0;
    double m_sum = 0;
    std::optional<double> m_floor;
};

/* Скорость и форма перехода микрофонного гейта. Позиция 0..1, усиление линейно в дБ. */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

enum class StreamGateMode : uint8_t { Off, Silero, Levels };

constexpr unsigned streamGateMs(StreamGateMode mode, bool opening, unsigned levelsOpenMs, unsigned levelsPartialCloseMs) {
    if (mode == StreamGateMode::Levels) return opening ? levelsOpenMs : levelsPartialCloseMs;
    return opening ? 5 : 700;
}

class StreamGateRamp {
public:
    void target(double value, unsigned frames, bool proportional = false) {
        if (value == m_target && (!m_left || (frames == m_frames && proportional == m_proportional))) return;
        m_target = value;
        m_frames = frames; m_proportional = proportional;
        const auto distance = std::abs(value - m_value);
        m_left = proportional ? unsigned(std::max(1.0, std::round(frames * distance))) : std::max(1u, frames);
        m_step = (value - m_value) / m_left;
    }

    double next() {
        if (m_left) {
            if (--m_left) m_value += m_step;
            else m_value = m_target;
        }
        return m_value;
    }

    void settle(double value) { m_value = m_target = value; m_left = 0; }

    bool moving() const { return m_left != 0; }

private:
    double m_value = 1, m_target = 1, m_step = 0;
    unsigned m_left = 0, m_frames = 0;
    bool m_proportional = false;
};

inline double streamGateGain(double attenuationDb) { return std::pow(10.0, -attenuationDb / 20.0); }

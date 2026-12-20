/* Сглаживание границ PCM прямого выхода. Прогресс считает только принятые устройством кадры. */
#pragma once

#include <algorithm>

class StreamAudioEnvelope {
public:
    static constexpr unsigned frames = 96; // 2 мс на канал при 48 кГц.
    void rise() { m_done = 0; }

    bool active() const { return m_done < frames; }

    float gain(unsigned offset) const {
        return curve(std::min(m_done + offset, frames - 1) / float(frames - 1));
    }

    static float tailGain(unsigned remaining, unsigned length) {
        if (remaining <= 1) return 0.0f;
        if (remaining >= length) return 1.0f;
        return curve((remaining - 1) / float(length - 1));
    }

    unsigned commit(unsigned accepted) {
        const unsigned applied = std::min(accepted, frames - m_done);
        m_done += applied;
        return applied;
    }

private:
    static float curve(float t) { return t * t * (3.0f - 2.0f * t); }
    unsigned m_done = frames;
};

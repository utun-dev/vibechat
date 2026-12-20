/* Суммирует готовый PCM для одного пакета WaveRT. Время жизни блока — одна передача в устройство. */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

class WaveRtMixer {
public:
    static constexpr unsigned maxFrames = 256;

    // frames — размер одного аппаратного блока в стереокадрах, не больше maxFrames.
    void clear(unsigned frames) { std::fill_n(m_pcm.data(), 2 * frames, 0.0f); }

    // Добавляет полную громкость каждого источника. offset и frames измеряются в стереокадрах.
    void add(const float* pcm, unsigned frames, unsigned offset = 0) {
        for (unsigned i = 0; i < 2 * frames; ++i)
            if (std::isfinite(pcm[i])) m_pcm[2 * offset + i] += pcm[i];
    }

    // Только итоговая сумма ограничивается диапазоном PCM. Возвращает число ограниченных сэмплов.
    unsigned pcm16(int16_t* out, unsigned frames) const {
        unsigned clipped = 0;
        for (unsigned i = 0; i < 2 * frames; ++i) {
            const float sample = m_pcm[i] * 32768.0f;
            clipped += sample < -32768.0f || sample > 32767.0f;
            out[i] = static_cast<int16_t>(std::clamp(sample, -32768.0f, 32767.0f));
        }
        return clipped;
    }

private:
    std::array<float, 2 * maxFrames> m_pcm{}; // Один рабочий блок, без очереди готовых миксов.
};

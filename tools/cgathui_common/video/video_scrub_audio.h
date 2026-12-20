/* Прослушивание текущего звука при очень медленном ходе, остановке на 0× и движении назад.
 * GUI публикует позицию исходного PCM и скорость. Единственный читатель микшера склеивает
 * участки PCM, читает дорожку с переменным шагом либо растягивает спектр, без блокировок и выделений памяти. PCM живёт дольше читателя. */
#pragma once

#include "video_audio_mode.h"
#include <memory>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

class VideoScrubAudio {
public:
    // Неизменяемый interleaved s16, длина в кадрах на канал, частота в Гц, один или два канала.
    VideoScrubAudio(const int16_t* pcm, int64_t frames, int rate, int channels);
    ~VideoScrubAudio();

    // Только поток render, между блоками. В пополняемом окне нельзя читать за концом готовой части.
    // При повторном заполнении с начала владелец вызывает reset до следующего render.
    void setReadableFrames(int64_t frames) { m_frames = std::clamp<int64_t>(frames, 0, m_capacity); }
    // Только микшер между блоками. Новое перекрывающееся окно той же ёмкости начинается на delta кадров позже.
    // Сохраняем фазу иглы, участки повтора и хвост FFT. До следующего render задать доступную длину и курсор.
    void rebind(const int16_t* pcm, int64_t delta) {
        m_pcm = pcm;
        m_head -= delta;
        for (auto* offset : {&m_current, &m_tail, &m_anchor}) {
            if (*offset >= 0) *offset = std::max<int64_t>(-1, *offset - delta);
        }
    }
    void reset(VideoAudioMode mode); // Только микшер, при входе в режим после сохранения хвоста для склейки.

    // Кадр в координатах исходника. За концом дорожки выдаём тишину до возвращения курсора.
    void moveTo(int64_t frame, bool jog = false) {
        m_jog.store(jog, std::memory_order_relaxed);
        m_target.store(std::clamp<int64_t>(frame, 0, m_frames), std::memory_order_release);
    }
    int64_t position() const { return m_target.load(std::memory_order_acquire); }
    void setSpeed(float speed) { m_speed.store(speed, std::memory_order_relaxed); } // Темп движения курсора. Ноль удерживает звук.

    // Записать count кадров interleaved float. Нулевой output только продвигает источник.
    // Для выбега Scratch можно передать count готовых шагов иглы, по одному на кадр PCM для обоих каналов.
    void render(float* output, uint64_t count, const float* scratchSteps = nullptr) {
        if (m_mode == VideoAudioMode::Scratch) return scratch(output, count, scratchSteps);
        if (m_mode == VideoAudioMode::Stretch) return stretch(output, count);
        while (count) {
            if (m_offset == m_hop) next();
            const int n = int(std::min<uint64_t>(count, m_hop - m_offset));
            if (output) {
                for (int i = m_offset; i < m_offset + n; ++i) {
                    const float u = std::min(1.f, float(i) / m_overlap);
                    const float weight = u * u * (3.f - 2.f * u);
                    for (int ch = 0; ch < m_channels; ++ch) {
                        const float b = sample(m_current, i, ch);
                        const float a = i < m_overlap ? sample(m_tail, i, ch) : b;
                        *output++ = (a + weight * (b - a)) / 32768.f;
                    }
                }
            }
            m_offset += n;
            count -= n;
        }
    }

private:
    std::unique_ptr<struct PaulStretch> m_spectrum; // Планы и память FFT готовятся до запуска микшера.
    VideoAudioMode m_mode = VideoAudioMode::Repeat;
    double m_head = 0, m_step = 0; // Дробная позиция иглы и текущий шаг с учётом направления.
    float m_release[2]{}, m_last[2]{}; // Затухание предыдущего отсчёта при резком переносе иглы.
    float m_level = 0; // Огибающая на остановке и старте.
    int64_t m_anchor = -1; // Последняя обработанная позиция GUI.
    void scratch(float* output, uint64_t count, const float* steps); // Ресемплинг вдоль траектории иглы.
    void stretch(float* output, uint64_t count); // Спектральное растяжение у курсора.
    const int16_t* m_pcm;
    int64_t m_frames;
    const int64_t m_capacity = m_frames;
    const int m_rate, m_channels;
    const int m_overlap, m_hop; // 48 мс звучания, из них 18 мс перекрытия. Обновляем цель каждые 30 мс.
    std::atomic<int64_t> m_target{0}; // Последняя позиция видеочасов в исходных PCM-кадрах.
    std::atomic<bool> m_jog{false}; // Только при ручном движении и выбеге подстраиваем шаг Scratch под курсор.
    std::atomic<float> m_speed{0.f};
    int64_t m_current = -1, m_tail = -1; // Начало нового участка и продолжение старого. −1 означает тишину.
    int m_offset; // Прочитано с начала участка в кадрах.
    int m_part = 0; // Номер участка внутри повтора. Меняет только читатель.

    float sample(int64_t start, int i, int ch) const {
        return start >= 0 && start + i < m_frames ? m_pcm[(start + i) * m_channels + ch] : 0.f;
    }

    // Подгоняем фазу по нормированной корреляции за ±6 мс. Разреженный поиск и точное уточнение
    // ограничивают работу на больших частотах PCM. Оба канала получают один и тот же сдвиг.
    int64_t align(int64_t start, int64_t limit) const {
        if (m_tail < 0 || m_tail + m_overlap > m_frames || !limit) return start;
        const int radius = std::max(1, m_rate * 6 / 1000);
        const int stride = std::max(1, m_rate / 12000);
        const int64_t lo = std::max<int64_t>(0, start - radius), hi = std::min(limit, start + radius);
        int64_t best = start;
        double score = 0.;
        auto check = [&](int64_t candidate) {
            double dot = 0., power = 0.;
            for (int i = 0; i < m_overlap; i += stride) {
                for (int ch = 0; ch < m_channels; ++ch) {
                    const double a = m_pcm[(m_tail + i) * m_channels + ch];
                    const double b = m_pcm[(candidate + i) * m_channels + ch];
                    dot += a * b;
                    power += a * a + b * b;
                }
            }
            const double quality = 2. * dot / (power + 1.) - .04 * std::abs(candidate - start) / radius;
            if (quality > score) { score = quality; best = candidate; }
        };
        for (auto k = lo; k <= hi; k += stride) check(k);
        const auto peak = best;
        for (auto k = std::max(lo, peak - stride + 1); k <= std::min(hi, peak + stride - 1); ++k) check(k);
        return best;
    }

    // На 0× четыре участка проходят 75 мс за 120 мс. При плавном движении ведём каждый
    // участок прямо по курсору. На быстром реверсе группируем их в короткие слоги вперёд,
    // ограничивая смещение между началами повторов 60 мс исходника.
    void next() {
        m_tail = m_current < 0 ? -1 : m_current + m_hop;
        const auto target = position();
        const float speed = m_speed.load(std::memory_order_relaxed);
        m_offset = 0;
        if (target >= m_frames) { m_current = -1; m_part = 0; return; }
        int parts = 1;
        if (speed == 0) parts = 4;
        else if (speed < -.125f) {
            const double fraction = std::min(1., (-speed - .125) / .125); // От одного участка на −⅛× до восьми на −¼×.
            parts = std::clamp(int(std::floor(2. / -speed)), 1, 1 + int(std::lround(7 * fraction)));
        }
        if (m_part >= parts) m_part = 0;
        const int length = m_hop + m_overlap;
        const double step = speed == 0 ? (.075 * m_rate - length) / (parts - 1) : (.150 * m_rate - length) / 7. - speed * m_hop;
        const double shift = (m_part++ - (parts - 1) * .5) * step;
        const auto limit = std::max<int64_t>(0, m_frames - length);
        // При броске вперёд за один шаг вывода берём участок дальше по исходнику.
        // Сами участки читаются при 1×, совмещение по фазе сохраняет высоту голоса и на быстром ходу.
        const auto start = target + int64_t(std::llround(shift - length * .5 * (1. - speed)));
        m_current = align(std::clamp<int64_t>(start, 0, limit), limit);
    }
};

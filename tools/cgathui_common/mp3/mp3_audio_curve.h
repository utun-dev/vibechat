/* Шкала MP3 и огибающие переходов: линейный ход в децибелах, с точной тишиной и единичным усилением на концах. */
#pragma once

#include <algorithm>
#include <cmath>

inline constexpr float Mp3GainLogRange = 4.605170186f; // ln(100), диапазон 40 дБ.

inline float mp3LogGain(float level) {
    if (level <= 0.f) return 0.f;
    if (level >= 1.f) return 1.f;
    return std::expm1(Mp3GainLogRange * level) / 99.f;
}

inline float mp3VolumeGain(int percent) { return mp3LogGain(percent / 100.f); }

/* Ограничитель скорости по шкале громкости 0..1 до преобразования в усиление.
 * Полный ход занимает 150 мс PCM. Микшер вызывает nextGain на кадр, gainAt читает уровень без продвижения. */
class Mp3VolumeSlew {
public:
    static constexpr unsigned FullScaleMs = 150;

    // rate — частота PCM микшера. initialGain — уже преобразованный коэффициент усиления 0..1.
    explicit Mp3VolumeSlew(unsigned rate, float initialGain)
        : m_frames(std::max(1.0, double(rate) * FullScaleMs / 1000)), m_targetGain(std::clamp(initialGain, 0.f, 1.f)),
          m_target(positionFor(m_targetGain)), m_position(m_target) {}

    // Изменить цель без сброса текущего уровня. false, если коэффициент совпал с прежней целью.
    bool setTarget(float gain) {
        gain = std::clamp(gain, 0.f, 1.f);
        if (gain == m_targetGain) return false;
        m_targetGain = gain;
        m_target = positionFor(gain);
        return true;
    }

    void settle() { m_position = m_target; } // Если источник ещё не звучит, применить выбранный уровень сразу.

    bool moving() const { return m_position != m_target; }

    bool muted() const { return m_position == 0.0 && m_target == 0.0; }

    // Усиление через ahead кадров без продвижения ограничителя.
    float gainAt(unsigned ahead = 0) const { return gainFor(positionAt(ahead)); }

    float nextGain() {
        const float gain = gainFor(m_position);
        if (moving()) m_position = positionAt(1);
        return gain;
    }

private:
    double positionFor(float gain) const {
        if (gain == 1.f) return m_frames;
        return m_frames * std::log1p(99.0 * gain) / Mp3GainLogRange;
    }

    double positionAt(unsigned ahead) const {
        if (m_position < m_target) return std::min(m_position + ahead, m_target);
        return std::max(m_position - ahead, m_target);
    }

    float gainFor(double position) const {
        return position == m_target ? m_targetGain : mp3LogGain(float(position / m_frames));
    }

    const double m_frames; // Число кадров между нулём и максимумом на частоте микшера.
    float m_targetGain; // Сохраняет точный коэффициент на полке, даже после округления обратной шкалы.
    double m_target, m_position; // Положения в единицах PCM-кадров полного хода.
};

/* Отдельная огибающая MP3. Меняет gain линейно в дБ, не трогает остальные входы микшера. */
class Mp3VadDuck {
public:
    static constexpr unsigned AttackMs = 100, ReleaseMs = 300;
    static constexpr unsigned AttackFrames = AttackMs * 48, ReleaseFrames = ReleaseMs * 48; // Стереокадры 48 кГц.
    int targetDb() const { return m_db; }

    float gain() const { return float(m_gain); }

    bool moving() const { return m_frames != 0; }

    void target(int db) {
        if (db == m_db) return;
        m_db = db;
        m_target = std::pow(10.0, -db / 20.0);
        m_frames = m_target < m_gain ? AttackFrames : ReleaseFrames;
        m_step = std::pow(m_target / m_gain, 1.0 / m_frames);
    }

    float nextGain() {
        if (m_frames) {
            if (--m_frames) m_gain *= m_step;
            else m_gain = m_target;
        }
        return float(m_gain);
    }
private:
    int m_db = 0;
    unsigned m_frames = 0;
    double m_gain = 1, m_target = 1, m_step = 1;
};

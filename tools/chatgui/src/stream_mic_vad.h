/* Огибающая VAD для микрофона 48 кГц. Один экземпляр на PCM-поток; step вызывается один раз на стереопару. */
#pragma once

#include <cmath>
#include <cstdint>
#include <optional>
#include "stream_gate_ramp.h"

enum class StreamVadState : uint8_t { Off, Unavailable, Speech, Holding, Fading, Reduced, Muted };

struct StreamMicVadSettings {
    static constexpr int DefaultLevelsReleaseHoldDs = 7, MaxLevelsReleaseHoldDs = 30;
    static constexpr int LevelsTimeStepMs = 20, MaxLevelsOpenMs = 80, DefaultLevelsOpenMs = MaxLevelsOpenMs;
    static constexpr int MaxLevelsPartialCloseMs = 160, DefaultLevelsPartialCloseMs = 100;
    static constexpr unsigned MinLevelsFullCloseFrames = 160 * 48;
    StreamGateMode mode = StreamGateMode::Off;
    int attenuationDb = 15, startPercent = 60, holdPercent = 50; // dB и вероятность Silero в процентах.
    int levelsReleaseHoldDs = DefaultLevelsReleaseHoldDs; // Задержка приглушения по уровням в десятых долях секунды.
    int levelsOpenMs = DefaultLevelsOpenMs; // Время полного открытия By levels: 20, 40, 60 или 80 мс.
    int levelsPartialCloseMs = DefaultLevelsPartialCloseMs; // Полный диапазон спада при развороте до открытия: 20..160 мс.
    unsigned levelsReleaseHoldFrames() const { return unsigned(levelsReleaseHoldDs) * 4800; } // 100 мс PCM при 48 кГц.

    unsigned levelsFullCloseFrames() const { return std::max(MinLevelsFullCloseFrames, levelsReleaseHoldFrames() / 3); }
};

struct StreamVadReading {
    int percent = 0; // Одна оценка 0..100 для всех каналов.
    bool speech = false; // Решение до огибающей приглушения.
};

class StreamMicVad {
public:
    static constexpr int DefaultDb = 15, MaxDb = 60;
    static constexpr unsigned RiseFrames = 240, HoldFrames = 96000, FadeFrames = 33600;

    /* Один стереокадр. settings — проверенный снимок параметров. speech == nullopt открывает гейт и отменяет выдержку Levels.
     * Возвращает усиление микрофона 0..1. Разворот с промежуточного уровня пропорционально короче полного перехода. */
    double step(const StreamMicVadSettings& settings, std::optional<bool> speech) {
        const auto mode = settings.mode;
        const bool levels = mode == StreamGateMode::Levels;
        if (mode != m_mode) {
            m_hold = mode == StreamGateMode::Silero ? HoldFrames : 0;
            m_levelsHoldArmed = false; m_levelsQuietFrames = 0; m_levelsFullCloseFrames = 0; m_mode = mode;
        }
        if (mode != StreamGateMode::Off) {
            const double depth = double(settings.attenuationDb) / MaxDb;
            if (!m_depthSet) { m_depth.settle(depth); m_depthSet = true; }
            else m_depth.target(depth, 4800, true);
        }
        bool open;
        if (mode == StreamGateMode::Off || !speech || *speech) {
            m_hold = mode == StreamGateMode::Silero ? HoldFrames : 0;
            m_levelsQuietFrames = 0;
            if (!speech) m_levelsHoldArmed = false;
            m_state = mode == StreamGateMode::Off ? StreamVadState::Off : !speech ? StreamVadState::Unavailable : StreamVadState::Speech;
            open = true;
        } else if (levels && m_levelsHoldArmed && m_levelsQuietFrames < settings.levelsReleaseHoldFrames()) {
            ++m_levelsQuietFrames; m_state = StreamVadState::Holding;
            open = true;
        } else if (m_hold) {
            --m_hold; m_state = StreamVadState::Holding;
            open = true;
        } else {
            if (m_levelsHoldArmed) m_levelsFullCloseFrames = settings.levelsFullCloseFrames();
            m_levelsHoldArmed = false;
            open = false;
        }
        if (open) m_levelsFullCloseFrames = 0;
        const auto frames = m_levelsFullCloseFrames ? m_levelsFullCloseFrames :
            streamGateMs(mode, open, settings.levelsOpenMs, settings.levelsPartialCloseMs) * 48;
        m_ramp.target(open ? 1 : 0, frames, levels);
        const auto level = m_ramp.next();
        if (levels && speech.value_or(false) && level == 1) m_levelsHoldArmed = true;
        if (!open) m_state = m_ramp.moving() ? StreamVadState::Fading : StreamVadState::Reduced;
        const double depthDb = m_depthSet ? MaxDb * m_depth.next() * (1 - level) : 0;
        if (depthDb != m_gainDb) { m_gainDb = depthDb; m_gain = streamGateGain(depthDb); }
        return m_gain;
    }

    StreamVadState state() const { return m_state; }

    StreamGateMode mode() const { return m_mode; } // Активный режим последнего PCM-кадра.

    unsigned levelsFullCloseFrames() const { return m_levelsFullCloseFrames; } // 0, если спад не последовал за полным открытием.

    static int16_t scale(int16_t sample, double gain) { return gain == 1.0 ? sample : int16_t(std::lround(sample * gain)); }

private:
    unsigned m_hold = HoldFrames; // Оставшиеся кадры удержания Silero.
    unsigned m_levelsQuietFrames = 0; // Уже выдержанные тихие кадры. Изменение длительности не запускает отсчёт заново.
    unsigned m_levelsFullCloseFrames = 0; // Длительность выбранного спада после полного открытия, не меняется до разворота.
    bool m_levelsHoldArmed = false; // В последней речи гейт дошёл до 1. Стирается при начале спада или пропаже решения.
    bool m_depthSet = false;
    double m_gainDb = 0, m_gain = 1;
    StreamGateRamp m_ramp, m_depth;
    StreamGateMode m_mode = StreamGateMode::Silero;
    StreamVadState m_state = StreamVadState::Unavailable;
};

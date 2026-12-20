/* Причина границы PCM. Короткий пропуск прямого выхода допускает сохранение адаптации на прежнем устройстве. */
#pragma once

enum class AudioReferenceGap { None, Discontinuity, Start, AlsaUnderrun, WaveRtUnderrun, ClockReanchor, PeriodChange };

inline const char* audioReferenceGapName(AudioReferenceGap gap) {
    switch (gap) {
    case AudioReferenceGap::None: return "none";
    case AudioReferenceGap::Discontinuity: return "discontinuity";
    case AudioReferenceGap::Start: return "start";
    case AudioReferenceGap::AlsaUnderrun: return "alsa_underrun";
    case AudioReferenceGap::WaveRtUnderrun: return "wavert_underrun";
    case AudioReferenceGap::ClockReanchor: return "clock_reanchor";
    case AudioReferenceGap::PeriodChange: return "period_change";
    }
    return "unknown";
}

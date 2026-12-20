/* Номинальная частота и точные UVC-интервалы в единицах 100 нс. В PROBE/COMMIT передаётся сам интервал. */
#pragma once
#include "video_capture_rate.h"
#include <algorithm>
#include <cstdint>
#include <vector>

namespace UsbCamera {
constexpr uint32_t IntervalsPerSecond = 10000000;

inline int nominalFps(uint32_t interval) {
    return interval ? int((uint64_t(IntervalsPerSecond) + interval / 2) / interval) : 0;
}

// Временный приоритет FPS ограничивает выдержку периодом выдачи. Захват может быть быстрее эфира.
inline uint32_t exposureInterval(uint32_t interval, int outputFps) {
    return outputFps > 0 && outputFps < nominalFps(interval) ? IntervalsPerSecond / outputFps : interval;
}

/* Возвращает допустимый default и скоростные интервалы из шага дескриптора. Не перебирает весь диапазон. */
inline std::vector<uint32_t> continuousIntervals(uint32_t preferred, uint32_t minimum, uint32_t maximum, uint32_t step) {
    if (!minimum || minimum > maximum) return {};
    std::vector<uint32_t> result;
    auto add = [&](uint32_t interval) {
        const auto fps = nominalFps(interval);
        if (fps >= 1 && fps <= VideoCaptureRate::High && std::find(result.begin(), result.end(), interval) == result.end())
            result.push_back(interval);
    };
    if (preferred >= minimum && preferred <= maximum && (!step || (preferred - minimum) % step == 0)) add(preferred);
    if (!step || nominalFps(minimum) <= VideoCaptureRate::Standard) return result;
    add(minimum);
    for (const int fps : VideoCaptureRate::HighModes) {
        const uint64_t ideal = (IntervalsPerSecond + fps / 2) / fps;
        if (ideal < minimum || ideal > maximum) continue;
        const uint64_t last = (maximum - minimum) / step;
        const uint64_t index = std::min(last, (ideal - minimum + step / 2) / step);
        const uint32_t interval = uint32_t(minimum + index * step);
        if (nominalFps(interval) == fps) add(interval);
    }
    return result;
}
}

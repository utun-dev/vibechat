/* Общая шкала запаса для VST и ChatGUI. Ноль виден на графике, ползунки допускают 1–250 мс. */
#pragma once

#include "protocol.h"
#include <algorithm>
#include <cmath>

namespace rtla {
inline constexpr std::array delayTicksMs{0, 1, 2, 5, 10, 20, 50, 100, 250};
inline constexpr double delayScaleLead = .075;

inline double delayPosition(double ms) {
    if (ms < 1.) return delayScaleLead * std::max(0., ms);
    return delayScaleLead + (1. - delayScaleLead) * std::log(std::min(ms, double(maxDelayMs))) / std::log(maxDelayMs);
}

inline unsigned delayAtPosition(double fraction) {
    return unsigned(std::lround(std::pow(maxDelayMs, (std::clamp(fraction, delayScaleLead, 1.) - delayScaleLead) / (1. - delayScaleLead))));
}
}

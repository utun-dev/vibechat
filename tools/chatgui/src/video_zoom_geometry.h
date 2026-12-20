/* Геометрия зума трансляции для Qt, EGL и D3D11. Область и масштаб заданы в физических пикселях,
 * размеры и pan — в пикселях кадра после поворота. */
#pragma once

#include <algorithm>
#include <cmath>

namespace video_zoom {
struct Limits {
    double widthMatch = 0, heightMatch = 0; // Масштабы точного совпадения по каждой оси.
    double minimum = 0, maximum = 0;
    double scale(double requested) const { return requested > 0 ? std::clamp(requested, minimum, maximum) : minimum; }
};

inline Limits limits(int width, int height, int frameWidth, int frameHeight, bool upscaleToFit) {
    if (width <= 0 || height <= 0 || frameWidth <= 0 || frameHeight <= 0) return {};
    const double x = double(width) / frameWidth, y = double(height) / frameHeight, fit = std::min(x, y);
    return {x, y, upscaleToFit ? fit : std::min(fit, 1.0), fit >= 1 ? std::max(x, y) : 1.0};
}

inline bool sameScale(double a, double b) { return std::abs(a - b) <= 1e-9 * std::max({1.0, std::abs(a), std::abs(b)}); }

/* Выбирает первый пересечённый порог. Уже выбранный порог не задерживает следующий щелчок. */
inline double wheelScale(const Limits& range, double previous, double requested, bool snap) {
    const double next = range.scale(requested);
    if (!snap || sameScale(previous, next)) return next;
    const bool increasing = next > previous;
    const double first = increasing ? std::min(range.widthMatch, range.heightMatch) : std::max(range.widthMatch, range.heightMatch);
    const double second = increasing ? std::max(range.widthMatch, range.heightMatch) : std::min(range.widthMatch, range.heightMatch);
    for (double match : {first, second}) {
        if (match < range.minimum || match > range.maximum || sameScale(match, previous)) continue;
        if (increasing ? match > previous && (match <= next || sameScale(match, next)) :
                         match < previous && (match >= next || sameScale(match, next))) return match;
    }
    return next;
}

struct Axis {
    double origin, size; // Координаты отображаемого прямоугольника.
    double pan, limit; // Сдвиг и предел сдвига в пикселях кадра.
};

inline Axis axis(int area, int frame, double scale, double requestedPan) {
    if (area <= 0 || frame <= 0 || scale <= 0) return {};
    if (sameScale(scale, double(area) / frame)) return {0, double(area), 0, 0};
    const double size = frame * scale;
    const double limit = std::max(0.0, (frame - area / scale) / 2);
    const double pan = std::clamp(requestedPan, -limit, limit);
    const double origin = (area - size) / 2 + pan * scale;
    return {sameScale(scale, 1) ? std::round(origin) : origin, size, pan, limit};
}
}

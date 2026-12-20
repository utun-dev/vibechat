/* Номинальная частота захвата может превышать предел выдачи кадров трансляции. */
#pragma once
#include <array>

namespace VideoCaptureRate {
constexpr int Standard = 60;
constexpr int High = 480;
constexpr std::array StreamModes{15, 24, 25, 30, 50, Standard};
constexpr std::array HighModes{75, 90, 100, 120, 144, 165, 180, 200, 240, 300, 360, 400, High};

/* Звонок, запись, экран и кодировщик оставляют прежний максимум. */
constexpr int output(int captureFps) { return captureFps > Standard ? Standard : captureFps; }
}

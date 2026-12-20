/* Общие параметры независимых энкодеров Low Latency для Direct USB и обычного источника.
 * Границы [top,bottom) берутся из проверенной раскладки полного кадра. stripes=0 сохраняет обычный режим. */
#pragma once
#include "live_video_encoder.h"
#include "../../../src/stream/stream_media.h"

namespace StreamVideoStripes {
constexpr int MinBitrate = 64000; // Минимум на один энкодер, бит/с.

// Доля общего target в бит/с. Разность накопленных долей даёт точную сумму даже при разной высоте полос.
inline int bitrate(int target, unsigned stripes, int height, int top, int bottom) {
    if (!stripes) return target;
    const int64_t rest = target - MinBitrate * int(stripes);
    return MinBitrate + rest*bottom/height - rest*top/height;
}

// Из настроек полного кадра получить настройки одной полосы. Каждый кодер получает KEY по общему расписанию.
inline void configure(LiveVideoConfig& video, unsigned stripes, int top, int bottom) {
    if (!stripes) return;
    video.bitrate = bitrate(video.bitrate, stripes, video.height, top, bottom);
    video.height = bottom - top;
    video.rotation = 0;
    video.manualKeyframes = true;
}
}

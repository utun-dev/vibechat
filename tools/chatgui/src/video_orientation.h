/* Ориентация файлового видео для превью и плеера. Читаем один раз при открытии потока.
 * Передаём AVStream выбранной дорожки. Результат — угол Qt по часовой стрелке, без матрицы — 0. */
#pragma once

#ifdef HAVE_FFMPEG
#include <cmath>
#include "debug_config.h"
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/display.h>
}

inline int video_stream_rotation(const AVStream* stream) {
#if LIBAVFORMAT_VERSION_MAJOR >= 61
    const auto* parameters = stream->codecpar;
    const auto* side = av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (!side) return 0;
    const auto* matrix = side->data;
    const auto size = side->size;
#else
    size_t size = 0;
    const auto* matrix = av_stream_get_side_data(stream, AV_PKT_DATA_DISPLAYMATRIX, &size);
#endif
    if (!matrix) return 0;
    if (size >= 9 * sizeof(int32_t)) {
        const double angle = -av_display_rotation_get(reinterpret_cast<const int32_t*>(matrix));
        if (std::isfinite(angle)) return (int(std::lround(angle)) % 360 + 360) % 360;
    }
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Invalid video display matrix stream=%d bytes=%zu", stream->index, size);
    return 0;
}
#endif

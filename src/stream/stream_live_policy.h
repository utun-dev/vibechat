/* Профиль догона воспроизведения трансляции. PCM-модуль получает готовую команду. */
#pragma once

#include "stream_catchup.h"
#include "stream_playback_audio.h"

namespace stream_live_policy {
inline stream_playback_catchup_command audio(int64_t excessUs) {
    if (excessUs <= 0) return {1000, 1000, 240};
    return {stream_catchup::tempo(excessUs), 1020, 240}; // Линейный разгон за 5 мс при 48 кГц.
}
}

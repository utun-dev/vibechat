package com.utun.chat.data

/** Одна настройка для всех плееров. Автовыбор делается отдельно для каждого источника. */
enum class StreamPlaybackPolicy(val saved: Boolean?) {
    AUTO(null), LOW_LATENCY(true), STABLE(false);

    fun lowLatency(stripes: Int) = saved ?: (stripes in 1..4)

    companion object {
        fun fromSaved(value: Boolean?) = when (value) {
            null -> AUTO
            true -> LOW_LATENCY
            false -> STABLE
        }
    }
}

// Значения audio_codec из stream_media.h.
internal const val STREAM_AUDIO_OPUS_STEREO = 2
internal const val STREAM_AUDIO_LC3PLUS_STEREO = 3

/** Только начальное подключение к живому эфиру. Старые KEY и зависимые кадры декодируются
 * для прогрева. С начала воспроизведения позиция полностью принадлежит прежним часам.
 * Как в playback_buffer_ms, берём три периода микшера для LC3plus или три пакета Opus. */
internal fun streamJoinPts(key: Long, video: Long, audio: Long?, live: Boolean, fast: Boolean, codec: Int = STREAM_AUDIO_OPUS_STEREO): Long {
    if (!live || !fast || video <= key) return key
    val reserveUs = if (codec == STREAM_AUDIO_LC3PLUS_STEREO) 30_000L else 60_000L
    val target = if (audio == null) video else minOf(video, audio - reserveUs)
    return maxOf(key, target)
}

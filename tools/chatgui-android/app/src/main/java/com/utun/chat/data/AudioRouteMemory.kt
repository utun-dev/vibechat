package com.utun.chat.data

import android.content.Context
import android.os.Build
import com.utun.chat.ChatApplication

/** Память только для пары встроенный микрофон → основной динамик в режиме связи.
 * Ключ описывает фактический тракт. Запрещено переносить числовой deviceId между подключениями. */
internal class AudioRouteMemory(private val path: AudioPath, track: CallAudioOutput) {
    private val key = listOf(Build.FINGERPRINT, "phone-speaker", path.input, track.rate, track.burst, track.shared).joinToString("/")
    private val store = ChatApplication.instance.getSharedPreferences("call_audio_routes", Context.MODE_PRIVATE)
    private var preferred = store.getInt(key, 2).coerceIn(1, 4)
    val start get() = if (path.periods != 0) path.periods else preferred
    private var lastFrames = 0
    private var since = 0L
    private var previousHead = -1L
    private var previousErrors = -1

    /** Один вызов из reporter. Сохраняем уменьшение только после 30 с исправного хода. */
    fun observe(now: Long, track: CallAudioOutput, played: Long) {
        if (path.periods != 0) return
        val frames = track.bufferSizeInFrames
        val errors = track.underrunCount
        val failed = previousErrors >= 0 && errors > previousErrors
        if (frames != lastFrames || played <= previousHead || errors < 0 || errors != previousErrors || played < 0) since = now
        previousHead = played
        lastFrames = frames
        previousErrors = errors
        val periods = (frames + track.burst - 1) / track.burst
        val next = when {
            failed && periods <= preferred -> (periods + 1).coerceAtMost(4)
            now - since >= 30_000L && errors >= 0 && played >= 0 -> periods.coerceIn(1, 4)
            else -> return
        }
        if (next != preferred) {
            store.edit().putInt(key, next).apply()
            LogManager.addLog("INFO", "CallAudio", "Speaker reserve $preferred -> $next periods rate=${track.rate} " +
                "burst=${track.burst} shared=${track.shared} underrun=$failed")
            preferred = next
        }
    }
}

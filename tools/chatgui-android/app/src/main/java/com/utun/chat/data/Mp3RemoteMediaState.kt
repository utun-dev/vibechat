package com.utun.chat.data

import kotlin.math.roundToInt
import kotlin.math.roundToLong

/** Снимок для системного контроллера. Позиция протокола задана в десятитысячных длительности. */
internal class Mp3RemoteMediaState(val player: Mp3Remote.Player) {
    val durationMs = if (player.duration.isFinite() && player.duration > 0) (player.duration * 1000).roundToLong() else 0
    val positionMs = player.position * durationMs / 10_000
    val hasTrack = player.active.isNotEmpty()
    val canPlay = player.count > 0
    val canNext = hasTrack && player.canNext
    val canSeek = hasTrack && durationMs > 0

    data class Command(val op: String, val id: String = "", val value: Int = 0)

    fun command(activeToken: String?, token: String, op: String, value: Long = 0): Command? {
        if (activeToken != token || !canPlay) return null
        return when (op) {
            "play" -> Command(op)
            "pause" -> Command(op).takeIf { hasTrack }
            "next" -> Command(op).takeIf { canNext }
            "seek" -> if (!canSeek) null else Command(op, player.active,
                (value.coerceIn(0, durationMs).toDouble() / durationMs * 10_000).roundToInt())
            "volume" -> Command(op, value = value.coerceIn(0, 100).toInt())
            "adjustVolume" -> if (value == -1L || value == 1L) Command(op, value = value.toInt()) else null
            else -> null
        }
    }
}

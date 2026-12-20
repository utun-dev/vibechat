package com.utun.chat.data

/** Снимок движения на монотонной оси времени. Курсор и путь в мкс исходника.
 * Смена жеста замещает снимок сразу. Очередь AudioTrack учитываем только при выборе времени вывода. */
internal class FilePlaybackClock(val ns: Long, val us: Double, val rate: Float,
                                 val curve: FileTempoReturn? = null, val elapsedUs: Double = 0.0) {
    fun deltaUs(atNs: Long) = (atNs - ns).coerceAtLeast(0L) / 1000.0
    fun positionAt(atNs: Long): Double {
        val dt = deltaUs(atNs)
        return us + (curve?.distanceUs(elapsedUs, dt) ?: dt * rate)
    }
    fun speedAt(atNs: Long) = curve?.speed(elapsedUs + deltaUs(atNs)) ?: rate
}

/** Реагируем на долю времени без кадра, а не на единичный промах. Заданное значение ползунка не меняем. */
internal class FileSpeedLimit {
    private var window = 0.0
    private var missing = 0.0
    private var target = 1.0
    private var scale = 1.0

    fun reset() {
        window = 0.0
        missing = 0.0
        target = 1.0
        scale = 1.0
    }

    fun speed(rate: Float, late: Boolean, dtUs: Double): Float {
        window += dtUs
        if (late) missing += dtUs
        if (window >= 200_000) {
            if (missing > window * .2) target *= .85
            else if (missing < window * .05) target += .05
            target = target.coerceIn(1.0 / kotlin.math.abs(rate), 1.0)
            missing = 0.0
            window = 0.0
        }
        scale += (target - scale).coerceIn(-dtUs / 500000, dtUs / 1000000)
        return (rate * scale).toFloat()
    }
}

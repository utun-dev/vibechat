package com.utun.chat.data

/** Общая кривая видео и Scratch после отпускания джога. Скорость меняется равномерно
 * первые 540 мс, за последние 60 мс ускорение плавно падает до нуля. Время в мкс. */
internal class FileTempoReturn(start: Float, val target: Float) {
    companion object {
        const val DURATION_US = 600_000.0
        private const val TAIL_US = 60_000.0
    }

    private val slope = (start.toDouble() - target) / (DURATION_US - TAIL_US / 2)

    fun speed(elapsed: Double): Float {
        val left = (DURATION_US - elapsed).coerceAtLeast(0.0)
        val weight = if (left < TAIL_US) left * left / (2 * TAIL_US) else left - TAIL_US / 2
        return (target + slope * weight).toFloat()
    }

    // Первообразная веса по оставшемуся времени. Учитываем проход через ноль внутри блока.
    private fun area(elapsed: Double): Double {
        val left = (DURATION_US - elapsed).coerceAtLeast(0.0)
        return if (left < TAIL_US) left * left * left / (6 * TAIL_US)
            else left * (left - TAIL_US) / 2 + TAIL_US * TAIL_US / 6
    }

    fun distanceUs(elapsed: Double, duration: Double) =
        target * duration + slope * (area(elapsed) - area(elapsed + duration))
}

/** Первый блок учитывает очередь AudioTrack. Дальше отсчитываем время по сэмплам,
 * чтобы пакетное обновление playbackHeadPosition не модулировало высоту тона. */
internal class FileScratchReturn(sampleRate: Int) {
    val steps = FloatArray(sampleRate / 100)
    private val sampleUs = 1e6 / sampleRate
    private var active: FileTempoReturn? = null
    private var nextUs = 0.0

    fun reset() { active = null }

    fun next(curve: FileTempoReturn, elapsed: Double, leadUs: Double): Float {
        if (active !== curve) {
            active = curve
            nextUs = elapsed + leadUs
        }
        // Шаг иглы равен пройденному пути за один выходной отсчёт в единицах входных отсчётов.
        // Среднее по блоку используется только для часов и диагностики.
        val blockUs = steps.size * sampleUs
        for (i in steps.indices) {
            steps[i] = (curve.distanceUs(nextUs + i * sampleUs, sampleUs) / sampleUs).toFloat()
        }
        val mean = curve.distanceUs(nextUs, blockUs) / blockUs
        nextUs += blockUs
        return mean.toFloat()
    }
}

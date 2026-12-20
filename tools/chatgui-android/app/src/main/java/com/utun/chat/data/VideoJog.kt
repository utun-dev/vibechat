package com.utun.chat.data

import kotlin.math.abs
import kotlin.math.floor
import kotlin.math.roundToInt

/** Связный участок исходных кадров. Координата ленты измеряется в кадрах, включая дробную фазу VFR. */
internal class FrameStrip(val times: List<Int>, val keys: List<Boolean>, val left: Boolean, val right: Boolean,
                          val phase: Int = 0) { // Номер первого кадра относительно первой страницы, сохраняет сетку на всех масштабах.

    fun index(ms: Double): Double {
        if (times.size < 2) return 0.0
        val found = times.binarySearch(floor(ms).toInt())
        val i = (if (found < 0) -found - 2 else found).coerceIn(0, times.size - 2)
        return i + (ms - times[i]) / (times[i + 1] - times[i])
    }

    fun time(index: Double): Double {
        if (times.size < 2) return times.firstOrNull()?.toDouble() ?: 0.0
        val i = floor(index).toInt().coerceIn(0, times.size - 2)
        return times[i] + (index - i) * (times[i + 1] - times[i])
    }

    // За пределами загруженного участка продолжаем деления до известных границ файла.
    fun ticks(center: Double, radius: Int): IntRange {
        val base = floor(index(center)).toInt()
        val first = if (left) maxOf(0, base - radius) else base - radius
        val last = if (right) minOf(times.lastIndex, base + radius) else base + radius
        return first..last
    }

    fun covers(ms: Double) = (left || ms >= times.first()) && (right || ms <= times.last())

    // Склеиваем только по общему PTS. Из нового окна берём уточнённые ключи и интервалы VFR.
    fun merge(page: FrameStrip): FrameStrip {
        val start = times.binarySearch(page.times.first())
        val end = times.binarySearch(page.times.last())
        if (start < 0 && end < 0) return page
        val before = if (start < 0 || page.left) 0 else start
        val after = if (end < 0 || page.right) times.size else end + 1
        // Оставляем до 512 кадров по сторонам нового окна.
        val from = (before - 512).coerceAtLeast(0)
        val until = (after + 512).coerceAtMost(times.size)
        fun <T> join(old: List<T>, next: List<T>) = old.subList(from, before) + next + old.subList(after, until)
        val shift = if (start >= 0) start - (before - from) else end - page.times.lastIndex
        return FrameStrip(join(times, page.times), join(keys, page.keys),
            page.left || start >= 0 && left && from == 0, page.right || end >= 0 && right && until == times.size, phase + shift)
    }

    // Запрашиваем следующее перекрывающееся окно раньше выхода указателя за видимую область.
    fun request(center: Double, radius: Int, speed: Double, duration: Int): Int? {
        if (!covers(center) || (times.size < 2 && !(left && right))) return center.roundToInt()
        val i = index(center)
        val forecast = index((center + speed * 180).coerceIn(0.0, duration.toDouble()))
        val margin = (radius + 12).coerceAtMost(400)
        val needLeft = !left && minOf(i, forecast) < margin
        val needRight = !right && maxOf(i, forecast) > times.lastIndex - margin
        // Центрируем ответ на известном краю. Даже при скачке FPS окна имеют общий PTS.
        return when {
            needRight && (!needLeft || speed > 0 || speed == 0.0 && i >= times.lastIndex / 2.0) -> times.last()
            needLeft -> times.first()
            else -> null
        }
    }
}

/** Риски ленты на одном масштабе. Считаем по всей странице, чтобы выбор ключей не менялся при движении курсора. */
internal class JogTicks(strip: FrameStrip?, private val scale: Int) {
    enum class Kind { Minor, Major, Key }

    private val phase = strip?.phase ?: 0
    private fun regular(i: Int): Kind? {
        val frame = i + phase
        if (frame % scale != 0) return null
        return if (frame / scale % 5 == 0) Kind.Major else Kind.Minor
    }

    // Ключ у края страницы вытесняет и те риски, которые дорисовываем до прихода соседней страницы.
    private val margin = scale - 1
    private val ticks = Array((strip?.times?.size ?: 0) + 2 * margin) { regular(it - margin) }

    init {
        var last = -scale
        val keys = strip?.keys.orEmpty()
        for (i in keys.indices) {
            if (!keys[i] || i - last < scale) continue
            // Среди частых ключей предпочитаем стоящий на сетке. Её фаза сохраняется при склейке страниц.
            val next = i + (-i - phase).mod(scale)
            if (next != i && keys.getOrNull(next) == true) continue
            val at = i + margin
            ticks.fill(null, at - margin, at + margin + 1)
            ticks[at] = Kind.Key
            last = i
        }
    }

    operator fun get(i: Int): Kind? {
        val at = i + margin
        return if (at in ticks.indices) ticks[at] else regular(i)
    }
}

/** Координаты жеста задаются в шагах исходной ленты. Дрожание до первого сдвига не перематывает. */
internal class JogDrag(private val strip: FrameStrip, initialScale: Int, private val duration: Int) {
    companion object {
        const val DefaultScale = 4
        private val scales = listOf(1, 2, 4, 6, 8)
    }

    private var level = scales.indexOf(initialScale)
    private val scale get() = scales[level]
    private var excursion = 0 // Сколько порогов пройдено за один выход из блока, со знаком направления.
    private var originX = 0f
    private var originMs = 0
    private var delta: Int? = null // null до первого горизонтального движения, 0 при возврате к началу.

    fun move(dx: Float, pitch: Float, slop: Float, anchor: Double): Int? {
        val shift = dx - originX
        if (delta == null && abs(shift) <= slop) return null
        val start = anchor + originMs
        val ms = strip.time(strip.index(start) + shift / pitch)
        delta = (originMs + (ms - start) * scale).coerceIn(-duration.toDouble(), duration.toDouble()).roundToInt()
        return delta
    }

    // Вверх за блок — увеличить масштаб, вниз — уменьшить. Возврат внутрь разрешает новый выход.
    // dx и outside в пикселях. Смена масштаба сохраняет уже выбранную позицию.
    fun zoom(dx: Float, outside: Float, slop: Float, step: Float): Int {
        if (outside == 0f) excursion = 0
        if (abs(outside) <= slop) return scale
        val direction = if (outside > 0) 1 else -1
        val levels = 1 + ((abs(outside) - slop) / step).toInt()
        val passed = (direction * excursion).coerceAtLeast(0)
        if (levels <= passed) return scale
        excursion = direction * levels
        val next = (level + direction * (levels - passed)).coerceIn(scales.indices)
        if (next != level) {
            originX = dx
            originMs = delta ?: 0
            level = next
        }
        return scale
    }
}

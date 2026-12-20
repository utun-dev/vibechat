package com.utun.chat.data

import java.nio.ByteBuffer
import kotlin.math.max

/** PCM16 в координатах исходника. Короткая дорожка целиком, иначе два окна по 10 с с перекрытием 2 с.
 * Ссылки меняет только микшер между вызовами DSP. Декодер дописывает хвост и публикует неизменяемый префикс. */
internal class FilePcmCache(val rate: Int, val channels: Int, durationUs: Long) {
    val stride = channels * 2
    private val frames = if (durationUs in 1..Long.MAX_VALUE / rate) durationUs * rate / 1_000_000 else Long.MAX_VALUE
    // Оставляем место под последний пакет и возможную неточность метаданных.
    val whole = frames <= 16 * 1024 * 1024 / stride - rate
    val capacity = if (whole) frames.toInt() + rate else 10 * rate
    private val overlap = 2L * rate
    private val step = capacity - overlap
    private val buffers = Array(if (whole) 1 else 2) { ByteBuffer.allocateDirect(capacity * stride) }

    class Window(val pcm: ByteBuffer, val start: Long) {
        var base = start // Абсолютный номер первого PCM-кадра по PTS декодера, публикуется через end.
        @Volatile var end = 0
        @Volatile var complete = false
    }

    var front = Window(buffers.first(), 0)
        private set
    private var other: Window? = null
    @Volatile var wanted = front
        private set

    private fun load(start: Long): Window {
        val w = Window(if (front.pcm === buffers[0]) buffers[1] else buffers[0], start)
        wanted = w
        return w
    }

    // Не вытесняем текущее окно до входа в область перекрытия. При скачке отменяем старый запрос единственной записью.
    fun select(frame: Long, speed: Float): Window {
        if (whole) return front
        val relative = frame - front.start
        val direction = when {
            relative < 0 && front.start > 0 -> -1
            relative >= capacity -> 1
            speed < 0 && relative < capacity - overlap / 2 && front.start > 0 -> -1
            speed > 0 && relative >= capacity - 2 * overlap && front.start + capacity < frames -> 1
            else -> return front
        }
        val adjacent = max(0, front.start + direction * step)
        val outside = relative < 0 || relative >= capacity
        val cached = other
        val next = when {
            outside && cached != null && frame in cached.start until cached.start + capacity -> cached.start
            outside && frame !in adjacent until adjacent + capacity -> max(0, frame - if (speed < 0) step else overlap)
            else -> adjacent
        }
        if (other?.start != next) {
            if (!outside && !front.complete) return front
            other = load(next)
        }
        val candidate = checkNotNull(other)
        val nearEdge = if (direction > 0) relative >= capacity - overlap / 2 else relative <= overlap / 2
        if (outside || nearEdge && candidate.end > 0 && frame + rate / 3 < candidate.base + candidate.end) {
            other = front.takeIf { it.complete }
            front = candidate
        }
        return front
    }
}

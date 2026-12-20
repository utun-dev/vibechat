package com.utun.chat.data

import kotlin.math.log10

/** Пиковый L/R индикатор. Блоки становятся видимыми по часам аудиовыхода, затухание — 60 дБ/с. */
internal class Mp3LevelMeter {
    companion object {
        const val FLOOR = -60f
        val silent = Level(FLOOR, FLOOR)
        private const val RELEASE_PER_US = 60f / 1_000_000
        private const val CLIP_HOLD_US = 200_000L
        private const val MAX_BLOCKS = 128 // Запас на оценку аппаратной очереди до секунды, по 10 мс на блок.
    }

    data class Level(val left: Float, val right: Float, val clipLeft: Boolean = false, val clipRight: Boolean = false)
    private data class Block(val playedUs: Long, val left: Float, val right: Float)
    private val pending = ArrayDeque<Block>()
    private var lastUs = 0L
    private var left = FLOOR
    private var right = FLOOR
    private var clipLeftUntil = 0L
    private var clipRightUntil = 0L

    fun queue(playedUs: Long, left: Float, right: Float) {
        if (pending.size == MAX_BLOCKS) pending.removeFirst()
        pending.addLast(Block(maxOf(playedUs, pending.lastOrNull()?.playedUs ?: playedUs), left, right))
    }

    fun sample(nowUs: Long): Level {
        while (pending.firstOrNull()?.playedUs?.let { it <= nowUs } == true) {
            val block = pending.removeFirst()
            decay(block.playedUs)
            left = maxOf(left, db(block.left))
            right = maxOf(right, db(block.right))
            if (block.left >= 1f) clipLeftUntil = block.playedUs + CLIP_HOLD_US
            if (block.right >= 1f) clipRightUntil = block.playedUs + CLIP_HOLD_US
        }
        decay(nowUs)
        return if (left == FLOOR && right == FLOOR) silent else Level(left, right, nowUs < clipLeftUntil, nowUs < clipRightUntil)
    }

    fun reset() { pending.clear(); lastUs = 0L; left = FLOOR; right = FLOOR; clipLeftUntil = 0L; clipRightUntil = 0L }

    private fun db(peak: Float) = if (peak > 0) (20f * log10(peak)).coerceIn(FLOOR, 0f) else FLOOR

    private fun decay(nowUs: Long) {
        val delta = (nowUs - lastUs).coerceAtLeast(0)
        left = (left - RELEASE_PER_US * delta).coerceAtLeast(FLOOR)
        right = (right - RELEASE_PER_US * delta).coerceAtLeast(FLOOR)
        lastUs = maxOf(lastUs, nowUs)
    }
}

package com.utun.chat.data

/** Поток захвата. Считаем полные кадры до публикации независимо от очереди отправки и ожидания KEY.
 * Интервал 2 с, кодерам даём ещё 500 мс на выдачу последней полосы. */
internal class StreamEncoderDrops(private val lanes: Int, private val directCamera: Boolean = false, private val fixedFps: Int = 0) {
    data class Sample(val encoded: Int, val submitted: Int, val expected: Int) {
        val lost get() = expected - encoded
        val overload get() = lost * 20 > expected
        val encoderLost get() = submitted - encoded
    }

    private class Frame(val started: Long, val number: Long) { var mask = 0 }
    private val pending = java.util.TreeMap<Long, Frame>()
    private val complete = (1 shl lanes) - 1
    private var startNs = -1L
    private var unmatched = 0

    fun input(pts: Long, now: Long, number: Long = -1) {
        if (startNs < 0) startNs = now
        pending[pts] = Frame(now, number)
    }

    fun cameraLost(number: Long) {
        if (directCamera) pending.entries.removeAll { it.value.number == number }
    }

    fun output(pts: Long, lane: Int) {
        // При прямой передаче Camera2 → Surface погрешность перевода BOOTTIME в MONOTONIC меньше периода кадра.
        val frame = pending[pts] ?: if (directCamera)
            pending.ceilingEntry(pts - 1000)?.takeIf { it.key <= pts + 1000 }?.value else null
        if (frame == null) {
            if (++unmatched == 1) LogManager.addLog("WARN", "video", "encoder output without input pts=$pts lane=$lane direct=$directCamera")
            return
        }
        frame.mask = frame.mask or (1 shl lane)
    }

    fun poll(now: Long, report: (Sample) -> Unit) {
        if (startNs < 0 || now - startNs < 2_500_000_000L) return
        var total = 0
        var lost = 0
        val missing = IntArray(lanes)
        var firstPts = 0L
        var lastPts = 0L
        val iterator = pending.entries.iterator()
        while (iterator.hasNext()) {
            val (pts, frame) = iterator.next()
            if (frame.started >= startNs + 2_000_000_000L) break
            iterator.remove()
            if (total == 0) firstPts = pts
            lastPts = pts
            total++
            if (frame.mask == complete) continue
            lost++
            for (lane in missing.indices) if (frame.mask and (1 shl lane) == 0) missing[lane]++
        }
        startNs = if (pending.isEmpty()) -1L else startNs + 2_000_000_000L
        val reliable = !directCamera || unmatched == 0
        // Если очередь Surface тормозит GPU, кадры могут отсутствовать уже на входе.
        // Оцениваем дефицит по исходным PTS только для фиксированной частоты после деления 120 → 60.
        val expected = if (fixedFps > 0 && total > 1) 1 + (((lastPts - firstPts) * fixedFps + 500_000L) / 1_000_000L).toInt() else total
        val sample = Sample(total - lost, total, maxOf(total, expected))
        LogManager.addLog("DEBUG", "video",
            "encoder $sample missingPerLane=${missing.toList()} unmatched=$unmatched pending=${pending.size} reliable=$reliable")
        unmatched = 0
        if (total > 0 && reliable) report(sample)
    }
}

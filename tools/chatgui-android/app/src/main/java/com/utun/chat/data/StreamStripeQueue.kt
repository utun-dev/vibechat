package com.utun.chat.data

import java.nio.ByteBuffer

/** Поток подачи в Surface. Период и порядок совпадают с desktop StreamKeySchedule.
 * Первый кадр и запрос восстановления сбрасывают фазу, после паузы не догоняем старые сроки. */
internal class StreamStripeKeys(private val count: Int) {
    private var next = -1L
    private var lane = 0
    val started get() = next >= 0

    fun begin(pts: Long, force: Boolean): Int {
        val full = force || next < 0
        if (!full && pts < next) return 0
        val mask = if (full) (1 shl count) - 1 else 1 shl lane
        lane = if (full) 0 else (lane + 1) % count
        next = pts + 1_000_000L / count
        return mask
    }
}

/** Только поток захвата. Резервируем PTS перед отправкой первой полосы в MediaCodec.
 * Готовый префикс публикуется сразу. Медленный кодер удерживает только последующие полосы.
 * После отказа весь зависимый хвост недействителен, возобновление с общего KEY. */
internal class StreamStripeQueue(
    private val count: Int,
    private val send: (Long, Int, Boolean, Boolean, ByteBuffer) -> Boolean,
    private val recover: (String) -> Unit
) {
    private class Frame(val pts: Long, val start: Long, count: Int, val requested: Int) {
        val parts = arrayOfNulls<ByteBuffer>(count)
        var ready = 0
        var keys = 0
        var next = 0
    }
    private val all = (1 shl count) - 1
    private val pending = linkedMapOf<Long, Frame>()
    private var last = -1L
    private var waitingKey = true
    private var missedRequests = 0

    private fun reset(reason: String) {
        pending.clear()
        waitingKey = true
        recover(reason)
    }

    fun begin(pts: Long, now: Long, requested: Int = -1) {
        check(pts > last) { "Non-monotonic stripe input pts=$pts last=$last" }
        last = pts
        if (pending.size >= 16) reset("stripe queue full pts=$pts")
        pending[pts] = Frame(pts, now, count, requested)
    }

    fun checkTimeout(now: Long) {
        val head = pending.values.firstOrNull() ?: return
        if (now - head.start >= 500_000_000L) reset("encoder timeout pts=${head.pts} missing=${head.next}")
    }

    fun output(pts: Long, lane: Int, key: Boolean, bytes: ByteArray) =
        enqueue(pts, lane, key, ByteBuffer.wrap(bytes), null)

    /** Слот кодировщика заимствован только до возврата метода. Если полоса ждёт предыдущую,
     * оставляем в очереди собственный AU. JNI распознаёт length-prefixed при прямой отправке. */
    fun delta(pts: Long, lane: Int, buffer: ByteBuffer, codec: StreamVideoCodec) {
        check(buffer.isDirect)
        enqueue(pts, lane, false, buffer, codec)
    }

    private fun enqueue(pts: Long, lane: Int, key: Boolean, bytes: ByteBuffer, codec: StreamVideoCodec?) {
        val frame = pending[pts]
        if (frame == null) {
            LogManager.videoTrace("discard late encoder output pts=$pts lane=$lane")
            return
        }
        check(lane >= frame.next && frame.parts[lane] == null) { "Duplicate stripe pts=$pts lane=$lane" }
        frame.parts[lane] = bytes
        frame.ready = frame.ready or (1 shl lane)
        if (key) frame.keys = frame.keys or (1 shl lane)
        try {
            drain()
        } finally {
            if (codec != null && pending[pts] === frame && frame.parts[lane] != null) {
                frame.parts[lane] = null
                val copy = ByteArray(bytes.remaining()).also { bytes.get(it) }
                frame.parts[lane] = ByteBuffer.wrap(codec.normalizeOwned(copy))
                LogManager.videoTrace("stripe deferred pts=$pts lane=$lane bytes=${copy.size}")
            }
        }
    }

    private fun drain() {
        while (pending.isNotEmpty()) {
            val head = pending.values.first()
            val i = head.next
            val data = head.parts[i] ?: return
            // Пока все готовые полосы KEY, ещё неизвестен общий флаг. Первая дельта снимает ожидание.
            if (head.ready == head.keys && head.ready != all) return
            val full = head.keys == all
            if (waitingKey && !full) {
                pending.remove(head.pts)
                recover("waiting for common KEY pts=${head.pts}")
                continue
            }
            val laneKey = head.keys and (1 shl i) != 0
            if (i == count - 1 && head.requested >= 0) {
                if (head.requested != head.keys) {
                    val reason = "stripe KEY mismatch pts=${head.pts} requested=${head.requested} actual=${head.keys} lanes=$count"
                    LogManager.addLog("WARN", "video", reason)
                    check(++missedRequests < 3) { reason }
                } else if (head.keys != 0) {
                    missedRequests = 0
                    LogManager.addLog("DEBUG", "video", "stripe KEY pts=${head.pts} mask=${head.keys} lanes=$count")
                }
            }
            if (!send(head.pts, i, laneKey, full, data)) {
                reset("publisher refused pts=${head.pts} lane=$i")
                return
            }
            head.parts[i] = null
            if (++head.next == count) {
                waitingKey = false
                pending.remove(head.pts)
            }
        }
    }
}

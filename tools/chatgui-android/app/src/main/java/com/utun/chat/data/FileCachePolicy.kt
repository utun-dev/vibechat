package com.utun.chat.data

import java.util.TreeMap
import kotlin.math.abs

/** Первая дырка ограничивает движение даже при наличии более далёких кадров. */
internal inline fun FileFrameIndex.readyTime(from: Int, requested: Long, origin: Long = pts[from], ready: (Int) -> Boolean): Long {
    val to = frame(requested)
    val step = to.compareTo(from)
    var id = from
    if (!ready(id)) return origin
    while (id != to) {
        if (!ready(id + step)) return if (id == from) origin else pts[id]
        id += step
    }
    return requested
}

/** Храним JPEG и после восстановления, чтобы не накапливать потери при повторном джоге. */
internal class FileHistory {
    private val entries = TreeMap<Int, ByteArray>()
    var used = 0L
        private set
    val count get() = entries.size
    var limit = 0L
        private set
    operator fun get(id: Int) = entries[id]

    fun resize(bytes: Long, cursor: Int) {
        limit = bytes
        while (used > limit || count > 8192) {
            val first = entries.firstKey()
            val last = entries.lastKey()
            val drop = if (abs(first - cursor) > abs(last - cursor)) first else last
            used -= entries.remove(drop)!!.size
        }
    }

    fun add(id: Int, data: ByteArray, cursor: Int) {
        if (data.size > limit || entries.containsKey(id)) return
        entries[id] = data
        used += data.size
        resize(limit, cursor)
    }
}

/** Глубина упреждения по PTS на ближайшие 100 мс. Учитываем разворот при возврате к ползунку. */
internal fun FileFrameIndex.forwardDepth(id: Int, clock: FilePlaybackClock, limit: Int): Int {
    val predicted = frame(clock.positionAt(clock.ns + 100_000_000L).toLong())
    return (predicted - id).coerceIn(2, limit)
}

/** Резервируем память под дополнительные оригиналы за счёт кеша, сохраняя горячую историю в обе стороны. */
internal fun extraOriginals(bytes: Long, fullBytes: Long, scaled: Boolean): Int =
    if (scaled) minOf(10L, bytes / 4 / fullBytes).toInt() else 0

internal inline fun nextOriginal(id: Int, last: Int, depth: Int, original: (Int) -> Boolean): Int {
    for (frame in id + 1..minOf(last, id + depth)) if (!original(frame)) return frame
    return -1
}

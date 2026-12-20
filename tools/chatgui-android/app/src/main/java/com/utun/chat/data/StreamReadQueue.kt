package com.utun.chat.data

import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Ближайшие записи viewer: порядок каждого трека независим, EOF не ждёт чужой трек.
 * GAP/CLOSED отменяют прежние данные. add принимает до 16 BE записей (header 28 bytes, полосы +4, затем payload)
 * и проверяет всю пачку до изменения очереди; при ошибке очередь сохраняется.
 * take разрешает EOF обойти другой трек, сохраняя порядок собственного. Только player worker;
 * ограничение общей очереди/backpressure задаёт caller, он же логирует исключения. */
internal class StreamReadQueue {
    private val records = mutableListOf<ByteBuffer>()
    val size: Int get() = records.size
    val videos: Int get() = records.count { it[0].toInt() == 1 }
    val audios: Int get() = records.count { it[0].toInt() == 2 }
    fun clear() = records.clear()

    fun add(batch: ByteArray): Int {
        val input = ByteBuffer.wrap(batch).order(ByteOrder.BIG_ENDIAN)
        val parsed = mutableListOf<ByteBuffer>()
        while (input.hasRemaining()) {
            check(input.remaining() >= 28) { "Truncated stream record header" }
            val start = input.position()
            val kind = batch[start].toInt()
            val length = input.getInt(start + 16)
            val stripeTag = batch[start + 25].toInt() and 255
            val header = if (stripeTag == 0) 28 else {
                val count = stripeTag ushr 4
                check(kind == 1 && count in 1..4 && (stripeTag and 15) < count) { "Invalid stripe tag=$stripeTag" }
                32
            }
            check(kind in 1..8 && length >= 0 && length <= input.remaining() - header) { "Invalid stream record kind=$kind length=$length" }
            check(kind != 2 || batch[start + 1].toInt() in 0..1) { "Invalid audio VAD flag=${batch[start + 1]}" }
            check(parsed.size < 16) { "Stream batch exceeds record budget" }
            // Пачка JNI остаётся неизменной. slice ограничивает чтение границами одной записи.
            parsed.add(ByteBuffer.wrap(batch, start, header + length).slice().order(ByteOrder.BIG_ENDIAN))
            input.position(start + header + length)
        }
        for (record in parsed) {
            val kind = record[0].toInt()
            if (kind == 3 || kind == 6) records.clear()
            records.add(record)
        }
        return parsed.size
    }

    fun take(video: Boolean, audio: Boolean): ByteBuffer? {
        var videoBefore = false
        var audioBefore = false
        for (i in records.indices) {
            val eligible = when (records[i][0].toInt()) {
                1 -> video.also { videoBefore = true }
                2 -> audio.also { audioBefore = true }
                7 -> !videoBefore
                8 -> !audioBefore
                else -> i == 0
            }
            if (eligible) return records.removeAt(i)
        }
        return null
    }
}

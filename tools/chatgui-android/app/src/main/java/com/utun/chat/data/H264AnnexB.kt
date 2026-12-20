package com.utun.chat.data

import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer

/** AVC NAL framing: Annex B со start code 3/4 байта либо big-endian length[4] перед каждым NAL.
 * normalize копирует/конвертирует целый access unit <=2 MiB и проверяет границы/forbidden bit;
 * это не SPS/декодерная проверка bitstream. Ошибки аргументов бросаются владельцу для диагностики.
 * keyFrame возвращает обычный Annex B с SPS/PPS/IDR, без uAV2 config length из StreamVideoCodec. */
object H264AnnexB {
    const val MAX_FRAME = 2 * 1024 * 1024
    private val start = byteArrayOf(0, 0, 0, 1)

    fun normalize(bytes: ByteArray): ByteArray = normalize(bytes, false)

    /** MediaCodec уже скопирован в собственный массив. При Annex B возвращаем его после проверки. */
    internal fun normalizeOwned(bytes: ByteArray): ByteArray = normalize(bytes, true)

    private fun normalize(bytes: ByteArray, owned: Boolean): ByteArray {
        require(bytes.isNotEmpty() && bytes.size <= MAX_FRAME)
        if (startSize(bytes, 0) != 0) {
            scan(bytes) { _, _, _ -> }
            return if (owned) bytes else bytes.copyOf()
        }
        val out = ByteArrayOutputStream()
        val b = ByteBuffer.wrap(bytes)
        while (b.hasRemaining()) {
            require(b.remaining() >= 4)
            val length = b.int
            require(length > 0 && length <= b.remaining())
            require((bytes[b.position()].toInt() and 0x80) == 0)
            out.write(start); out.write(bytes, b.position(), length); b.position(b.position() + length)
        }
        require(out.size() <= MAX_FRAME)
        return out.toByteArray()
    }

    private fun startSize(data: ByteArray, at: Int, limit: Int = data.size): Int {
        if (at + 3 <= limit && data[at] == 0.toByte() && data[at + 1] == 0.toByte()) {
            if (data[at + 2] == 1.toByte()) return 3
            if (at + 4 <= limit && data[at + 2] == 0.toByte() && data[at + 3] == 1.toByte()) return 4
        }
        return 0
    }

    /** Полные NAL вместе со start code; SPS/PPS можно использовать как MediaCodec csd-0/csd-1. */
    fun nals(bytes: ByteArray): List<Pair<Int, ByteArray>> {
        val result = mutableListOf<Pair<Int, ByteArray>>()
        scan(bytes) { header, at, end -> result += (bytes[header].toInt() and 31) to bytes.copyOfRange(at, end) }
        return result
    }

    /** Вызывает visit(заголовок, начало NAL со start code, конец) в пределах одного AU. */
    internal inline fun scan(bytes: ByteArray, from: Int = 0, limit: Int = bytes.size, visit: (Int, Int, Int) -> Unit) {
        require(from in 0..limit && limit <= bytes.size)
        var at = from
        while (at < limit) {
            val prefix = startSize(bytes, at, limit)
            require(prefix != 0 && at + prefix < limit)
            var end = at + prefix + 1
            while (end < limit && startSize(bytes, end, limit) == 0) end++
            require((bytes[at + prefix].toInt() and 0x80) == 0)
            visit(at + prefix, at, end)
            at = end
        }
    }

    fun keyFrame(frame: ByteArray, config: ByteArray): ByteArray {
        val normalized = normalize(frame)
        val types = nals(normalized).map { it.first }.toSet()
        require(5 in types)
        val output = if (7 in types && 8 in types) normalized else config + normalized
        val all = nals(output).map { it.first }.toSet()
        require(7 in all && 8 in all && output.size <= MAX_FRAME)
        return output
    }
}

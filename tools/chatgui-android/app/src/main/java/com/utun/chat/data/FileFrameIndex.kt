package com.utun.chat.data

import java.io.RandomAccessFile
import java.nio.ByteBuffer

/** Порядок показа по PTS. На границе кадра не округляем время через миллисекунды или FPS. */
internal class FileFrameIndex(val pts: LongArray) {
    init {
        require(pts.isNotEmpty())
        pts.sort()
        require(pts[0] >= 0 && (1 until pts.size).all { pts[it] > pts[it - 1] })
    }

    fun frame(us: Long): Int {
        val n = pts.binarySearch(us)
        return if (n >= 0) n else (-n - 2).coerceAtLeast(0)
    }

    fun position(us: Long): Double {
        val n = frame(us)
        if (n == pts.lastIndex) return n.toDouble()
        return n + (us - pts[n]).coerceAtLeast(0).toDouble() / (pts[n + 1] - pts[n])
    }

    fun time(frame: Double): Long {
        val x = frame.coerceIn(0.0, pts.lastIndex.toDouble())
        val i = x.toInt()
        return if (i == pts.lastIndex) pts[i] else pts[i] + ((pts[i + 1] - pts[i]) * (x - i)).toLong()
    }
}

/** Быстрый путь обычного MP4. Сложный монтаж, фрагментация и нестандартные таблицы остаются MediaExtractor. */
internal object FileMp4Index {
    const val MAX_FRAMES = 1_000_000

    private fun ByteBuffer.box(type: String, optional: Boolean = false): ByteBuffer? {
        val id = ByteBuffer.wrap(type.toByteArray()).int
        val b = slice()
        while (b.hasRemaining()) {
            val size = b.int
            val tag = b.int
            require(size >= 8 && size - 8 <= b.remaining())
            if (tag == id) return b.slice().apply { limit(size - 8) }
            b.position(b.position() + size - 8)
        }
        require(optional) { "Missing MP4 box $type" }
        return null
    }

    private fun ByteBuffer.child(type: String) = checkNotNull(box(type))

    private fun readMoov(file: RandomAccessFile): ByteBuffer {
        val length = file.length()
        var pos = 0L
        while (pos < length) {
            file.seek(pos)
            val len = file.readInt().toLong() and 0xffffffffL
            val type = file.readInt()
            val size = if (len == 1L) file.readLong() else len
            val header = file.filePointer - pos
            require(size in header..(length - pos))
            if (type == 0x6d6f6f76) {
                require(size <= 16L * 1024 * 1024)
                return ByteBuffer.wrap(ByteArray((size - header).toInt()).also { file.readFully(it) })
            }
            pos += size
        }
        error("No moov")
    }

    private inline fun unpack(b: ByteBuffer, count: Int, sample: (Int, Int) -> Unit) {
        b.position(4)
        val rows = b.int
        require(rows in 1..count)
        var i = 0
        repeat(rows) {
            val n = b.int
            val value = b.int
            require(n in 1..(count - i))
            repeat(n) { sample(i++, value) }
        }
        require(i == count)
    }

    fun read(path: String): FileFrameIndex {
        val moov = RandomAccessFile(path, "r").use(::readMoov)
        require(moov.box("mvex", true) == null)
        var track = moov.child("trak")
        while (track.child("mdia").child("hdlr").getInt(8) != 0x76696465) {
            moov.position(track.arrayOffset() + track.limit())
            track = moov.child("trak")
        }
        val media = track.child("mdia")
        val header = media.child("mdhd")
        require(header.get(0).toInt() == 0)
        val scale = header.getInt(12)
        require(scale > 0)
        val origin = track.box("edts", true)?.child("elst")?.let {
            require(it.get(0).toInt() == 0 && it.getInt(4) == 1 && it.getInt(16) == 65536 && it.getInt(12) >= 0)
            it.getInt(12)
        } ?: 0
        val table = media.child("minf").child("stbl")
        val count = table.child("stsz").getInt(8)
        require(count in 1..MAX_FRAMES)
        val pts = LongArray(count)
        var time = -origin.toLong()
        unpack(table.child("stts"), count) { i, dt ->
            require(dt > 0)
            pts[i] = time
            time += dt
        }
        table.box("ctts", true)?.let { composition ->
            require(composition.get(0).toInt() in 0..1)
            unpack(composition, count) { i, delta -> pts[i] += delta.toLong() }
        }
        for (i in pts.indices) pts[i] = Math.multiplyExact(pts[i], 1_000_000L) / scale
        return FileFrameIndex(pts)
    }
}

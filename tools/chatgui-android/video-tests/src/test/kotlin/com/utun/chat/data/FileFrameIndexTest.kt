package com.utun.chat.data

import java.io.File
import java.nio.ByteBuffer
import org.junit.Assert.*
import org.junit.Test

class FileFrameIndexTest {
    private fun words(vararg data: Int) = ByteBuffer.allocate(data.size * 4).apply { data.forEach { putInt(it) } }.array()
    private fun box(type: String, data: ByteArray) = words(8 + data.size) + type.toByteArray() + data

    @Test fun nonUniformFrameIntervals() {
        val x = FileFrameIndex(longArrayOf(12345, 70_000, 30_000, 0))
        assertEquals(1, x.frame(29_999))
        assertEquals(2, x.frame(30_000))
        assertEquals(3, x.frame(999_999))
        assertEquals(50_000L, x.time(2.5))
        assertEquals(2.5, x.position(50_000), 0.00001)
        assertEquals(0, x.frame(-1))
    }

    @Test fun bFramesWithEditAndAudioFirst() {
        val audio = box("trak", box("mdia", box("hdlr", words(0,0,0x736f756e))))
        val head = box("hdlr", words(0,0,0x76696465)) + box("mdhd", words(0,0,0,15360))
        val edit = box("edts", box("elst", words(0,1,100,1024,65536)))
        val tables = box("stsz", words(0,0,3,8301,940,380)) + box("stts", words(0,1,3,512)) +
            box("ctts", words(0,3,1,1024,1,1536,1,512))
        val video = box("trak", edit + box("mdia", head + box("minf", box("stbl", tables))))
        val file = File.createTempFile("index", ".mp4")
        try {
            file.writeBytes(box("mdat", ByteArray(150)) + box("moov", audio + video))
            val index = FileMp4Index.read(file.path)
            assertArrayEquals(longArrayOf(0,33333,66666), index.pts)
            assertEquals(2, index.frame(66667))
            file.writeBytes(words(1,0x6d6f6f76,0,0))
            assertThrows(IllegalArgumentException::class.java) { FileMp4Index.read(file.path) }
        } finally { file.delete() }
    }
}

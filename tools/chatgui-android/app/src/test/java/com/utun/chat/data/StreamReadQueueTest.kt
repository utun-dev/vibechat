package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test
import java.nio.ByteBuffer

class StreamReadQueueTest {
    private fun assertArrayEquals(expected: ByteArray, actual: ByteBuffer?) {
        assertEquals(ByteBuffer.wrap(expected), actual)
    }

    @Test fun slicesRetainTheBatchWithIndependentBounds() {
        val queue = StreamReadQueue()
        val audio = record(2, 20, byteArrayOf(1))
        val batch = audio + record(1, 21, byteArrayOf(2, 3))
        queue.add(batch)
        val video = queue.take(true, false)!!
        assertSame(batch, video.array())
        assertEquals(audio.size, video.arrayOffset())
        assertEquals(30, video.capacity())
        assertEquals(21L, video.getLong(8))
        assertEquals(20L, queue.take(false, true)!!.getLong(8))
    }

    private fun record(kind: Int, pts: Long = 0, bytes: ByteArray = byteArrayOf()): ByteArray =
        ByteBuffer.allocate(28 + bytes.size).apply {
            put(0, kind.toByte()); putLong(8, pts); putInt(16, bytes.size); position(28); put(bytes)
        }.array()

    @Test fun videoEndPassesBlockedAudioButPreservesVideoOrder() {
        val queue = StreamReadQueue()
        queue.add(record(2, 20) + record(1, 40) + record(7) + record(8) + record(5))
        assertNull(queue.take(video = false, audio = false))
        assertEquals(1, queue.take(video = true, audio = false)!![0].toInt())
        assertEquals(7, queue.take(video = false, audio = false)!![0].toInt())
        assertNull(queue.take(video = false, audio = false))
        assertEquals(2, queue.take(video = false, audio = true)!![0].toInt())
        assertEquals(8, queue.take(video = false, audio = false)!![0].toInt())
        assertEquals(5, queue.take(video = false, audio = false)!![0].toInt())
        assertEquals(0, queue.size)
    }

    @Test fun audioEndPassesBlockedVideo() {
        val queue = StreamReadQueue()
        queue.add(record(1) + record(2) + record(8) + record(7) + record(5))
        assertEquals(2, queue.take(video = false, audio = true)!![0].toInt())
        assertEquals(8, queue.take(video = false, audio = false)!![0].toInt())
        assertNull(queue.take(video = false, audio = false))
        assertEquals(1, queue.take(video = true, audio = false)!![0].toInt())
        assertEquals(7, queue.take(video = false, audio = false)!![0].toInt())
        assertEquals(5, queue.take(video = false, audio = false)!![0].toInt())
    }

    @Test fun gapAndCloseImmediatelyCancelBlockedTracks() {
        for (kind in listOf(3, 6)) {
            val queue = StreamReadQueue()
            queue.add(record(1) + record(2))
            queue.add(record(kind))
            assertEquals(kind, queue.take(video = false, audio = false)!![0].toInt())
            assertEquals(0, queue.size)
        }
    }

    @Test fun variablePayloadsKeepRecordBoundaries() {
        val queue = StreamReadQueue()
        val video = record(1, 42, byteArrayOf(1, 2, 3))
        val audio = record(2, 43, byteArrayOf(4))
        assertEquals(2, queue.add(video + audio))
        assertArrayEquals(audio, queue.take(video = false, audio = true))
        assertArrayEquals(video, queue.take(video = true, audio = false))
    }

    @Test fun stripeExtensionDoesNotConsumeAnotherRecord() {
        val queue = StreamReadQueue()
        val stripe = ByteBuffer.allocate(35).apply {
            put(0, 1); putInt(16, 3); put(25, 0x41); putShort(28, 176); putShort(30, 176)
            position(32); put(byteArrayOf(12, 13, 14))
        }.array()
        val end = record(7)
        assertEquals(2, queue.add(stripe + end))
        assertArrayEquals(stripe, queue.take(video = true, audio = false))
        assertArrayEquals(end, queue.take(video = false, audio = false))
        assertThrows(IllegalStateException::class.java) { queue.add(stripe.copyOf(31)) }
        val whole = stripe.copyOf().also { ByteBuffer.wrap(it).put(25, 0x10).putShort(28, 0).putShort(30, 720) }
        assertEquals(1, queue.add(whole))
        assertArrayEquals(whole, queue.take(video = true, audio = false))
        assertThrows(IllegalStateException::class.java) { queue.add(whole.copyOf().also { it[25] = 0x11 }) }
    }

    @Test fun malformedTailCannotApplyItsEarlierGapOrReplacePendingData() {
        val queue = StreamReadQueue(); val original = record(1, 42)
        queue.add(original)
        for (invalid in listOf(record(3) + byteArrayOf(1), record(6) + record(9),
            record(2) + record(1).also { ByteBuffer.wrap(it).putInt(16, 100) })) {
            assertThrows(IllegalStateException::class.java) { queue.add(invalid) }
            assertEquals(1, queue.size)
        }
        assertArrayEquals(original, queue.take(video = true, audio = true))
    }

    @Test fun excessiveRecordCountIsRejectedBeforeAnyChange() {
        val queue = StreamReadQueue(); val original = record(2, 123)
        queue.add(original)
        val invalid = List(17) { record(3) }.fold(byteArrayOf()) { bytes, next -> bytes + next }
        assertThrows(IllegalStateException::class.java) { queue.add(invalid) }
        assertEquals(1, queue.size); assertArrayEquals(original, queue.take(video = true, audio = true))
    }
}

package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test
import java.nio.ByteBuffer

class StreamStripeQueueTest {
    @Test fun plannedKeysRotateAndFullRequestsRestartWithoutCatchUp() {
        for (n in 1..4) {
            val schedule = StreamStripeKeys(n)
            val all = (1 shl n) - 1
            val step = 1_000_000L / n
            var pts = 100L
            assertEquals(all, schedule.begin(pts, false))
            repeat(n + 1) {
                assertEquals(0, schedule.begin(pts + step - 1, false))
                pts += step
                assertEquals(1 shl (it % n), schedule.begin(pts, false))
            }
            assertEquals(all, schedule.begin(++pts, true))
            pts += 4_000_000
            assertEquals(1, schedule.begin(pts, false))
            assertEquals(0, schedule.begin(pts + 1, false))
        }
    }

    @Test fun repeatedKeyMismatchRejectsEncoderInsteadOfClaimingAFullKey() {
        val sent = mutableListOf<Boolean>()
        val queue = StreamStripeQueue(2, { _, _, _, full, _ -> sent.add(full) }, { fail(it) })
        fun input(pts: Long, actual: Int) {
            queue.begin(pts, pts, 3)
            for (lane in 1 downTo 0) queue.output(pts, lane, actual and (1 shl lane) != 0, byteArrayOf(1))
        }
        input(1, 3)
        input(2, 1)
        input(3, 2)
        assertThrows(IllegalStateException::class.java) { input(4, 0) }
        assertEquals(2, sent.count { it })
    }

    @Test fun delayedEncoderDoesNotBlockReadyPrefixOrMixFrames() {
        for (n in 1..4) {
            val sent = mutableListOf<Pair<Long, Int>>()
            val queue = StreamStripeQueue(n, { pts, index, key, full, _ ->
                assertEquals(key, full)
                assertEquals(pts == 1L, key)
                sent += pts to index
                true
            }, { fail(it) })
            queue.begin(1, 0)
            queue.begin(2, 1)
            for (i in 0 until n) {
                queue.output(1, i, true, byteArrayOf(1))
                assertEquals(if (i + 1 == n) n + i else 0, sent.size)
                queue.output(2, i, false, byteArrayOf(2))
            }
            assertEquals((1L..2L).flatMap { pts -> (0 until n).map { pts to it } }, sent)
        }
    }

    @Test fun asynchronousKeysDoNotInvalidateDeltaFrames() {
        val sent = mutableListOf<Pair<Boolean, Boolean>>()
        val queue = StreamStripeQueue(2, { _, _, key, full, _ -> sent.add(key to full) }, { fail(it) })
        for (pts in 1L..3L) {
            queue.begin(pts, pts)
            queue.output(pts, 0, pts != 3L, byteArrayOf(1))
            if (pts == 3L) assertEquals(5, sent.size)
            queue.output(pts, 1, pts != 2L, byteArrayOf(1))
        }
        assertEquals(listOf(true to true, true to true, true to false, false to false, false to false, true to false), sent)
    }

    @Test fun directOutputIsBorrowedOnlyUntilEncoderCallbackReturns() {
        val sent = mutableListOf<Pair<Int, Boolean>>()
        val queue = StreamStripeQueue(2, { _, _, key, _, buffer ->
            if (!key) sent += buffer.get().toInt() to buffer.isDirect
            true
        }, { fail(it) })
        queue.begin(1, 0)
        for (i in 0..1) queue.output(1, i, true, byteArrayOf(1))
        queue.begin(2, 0)
        queue.begin(3, 0)
        val slot = ByteBuffer.allocateDirect(8)
        fun output(pts: Long, lane: Int, value: Int) {
            slot.clear().position(3)
            slot.put(value.toByte()).flip().position(3)
            queue.delta(pts, lane, slot, StreamVideoCodec.VP9)
            slot.put(3, 99) // Кодировщик тут же переиспользовал тот же слот.
        }
        output(2, 1, 21)
        output(3, 0, 30)
        assertTrue(sent.isEmpty())
        output(2, 0, 20)
        output(3, 1, 31)
        assertEquals(listOf(20 to true, 21 to false, 30 to false, 31 to true), sent)
    }

    @Test fun reverseCallbacksTimeoutAndRecovery() {
        val sent = mutableListOf<Long>()
        val issues = mutableListOf<String>()
        val queue = StreamStripeQueue(2, { pts, _, _, _, _ -> sent.add(pts) }, { issues.add(it) })
        queue.begin(1, 0)
        queue.output(1, 1, true, byteArrayOf(1))
        assertTrue(sent.isEmpty())
        queue.checkTimeout(500_000_000)
        assertTrue(issues.single().contains("timeout"))
        queue.output(1, 0, true, byteArrayOf(1))
        for (pts in 2L..3L) {
            queue.begin(pts, 500_000_001)
            for (i in 1 downTo 0) queue.output(pts, i, pts == 3L, byteArrayOf(1))
        }
        assertEquals(listOf(3L, 3L), sent)
    }

    @Test fun stripeLayoutMatchesPublisher() {
        assertEquals(listOf(0, 112, 240, 352, 480), (0..4).map { stripeBoundary(480, it) })
        assertEquals(listOf(0, 176, 352, 544, 720), (0..4).map { stripeBoundary(720, it) })
        assertEquals(listOf(0, 272, 544, 816, 1080), (0..4).map { stripeBoundary(1080, it) })
    }
}

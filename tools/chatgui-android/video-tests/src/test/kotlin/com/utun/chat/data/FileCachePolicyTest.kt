package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class FileCachePolicyTest {
    private val index = FileFrameIndex(longArrayOf(0, 10, 25, 30, 60, 100))

    @Test fun jogStopsAtFirstGapInEitherDirection() {
        assertEquals(10L, index.readyTime(0, 100) { it != 2 })
        assertEquals(30L, index.readyTime(5, 0) { it != 2 })
        assertEquals(100L, index.readyTime(5, 0) { it != 4 })
        assertEquals(17L, index.readyTime(1, 100, 17) { it != 2 })
        assertEquals(25L, index.readyTime(2, 60) { false })
    }

    @Test fun jogTracksRefillWithoutDelayedJump() {
        for (i in 0..4) assertEquals(index.pts[i + 1], index.readyTime(i, 100) { it <= i + 1 })
        assertEquals(35L, index.readyTime(2, 35) { true })
        assertEquals(17L, index.readyTime(3, 17) { true })
    }

    @Test fun historyKeepsNearestWithoutReencoding() {
        val history = FileHistory()
        history.resize(9, 4)
        val data = ByteArray(3)
        history.add(4, data, 4)
        history.add(4, ByteArray(5), 4)
        for (i in listOf(1, 2, 5, 8)) history.add(i, ByteArray(3), 4)
        assertSame(data, history[4])
        assertNull(history[1])
        assertNull(history[8])
        assertEquals(9L, history.used)
        history.resize(3, 5)
        assertNotNull(history[5])
        history.resize(0, 5)
        assertEquals(0, history.count)
        assertEquals(0L, history.used)
    }

    @Test fun forwardPlaybackNeverSkipsAnOriginalOrRewindsForReducedFrames() {
        for (depth in listOf(2, 3, 5, 12)) {
            var next = 1
            for (id in 0..50) {
                while (true) {
                    val goal = nextOriginal(id, 50, depth) { it < next }
                    if (goal < 0) break
                    assertEquals(next++, goal)
                }
                assertEquals(minOf(50, id + depth), next - 1)
            }
        }
        assertEquals(14, nextOriginal(12, 100, 3) { it != 14 })
    }
}

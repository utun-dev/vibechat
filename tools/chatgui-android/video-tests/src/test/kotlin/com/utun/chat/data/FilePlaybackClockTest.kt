package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class FilePlaybackClockTest {
    @Test fun trajectorySurvivesInterruptAndRebase() {
        val coast = FileTempoReturn(-8.19f, 1.1f)
        val clock = FilePlaybackClock(900_000, 4e6, -8.19f, coast)
        val touch = clock.ns + 270_000_000L
        val resumed = FilePlaybackClock(touch, clock.positionAt(touch), clock.speedAt(touch), coast, clock.deltaUs(touch))
        for (dt in listOf(0L, 30_000_000L, 300_000_000L, 510_000_000L)) {
            assertEquals(clock.positionAt(touch + dt), resumed.positionAt(touch + dt), 1e-6)
            assertEquals(clock.speedAt(touch + dt), resumed.speedAt(touch + dt))
        }
        val changed = FilePlaybackClock(touch, resumed.us, 3f)
        assertEquals(resumed.us + 90000, changed.positionAt(touch + 30_000_000L), 1e-6)
    }

    @Test fun originalHorizonUsesTimestampsAndBudget() {
        val index = FileFrameIndex(LongArray(120) { it * 1_000_000L / 30 })
        assertEquals(3, index.forwardDepth(0, FilePlaybackClock(0, 0.0, 1f), 12))
        assertEquals(9, index.forwardDepth(0, FilePlaybackClock(0, 0.0, 3f), 12))
        assertEquals(4, index.forwardDepth(0, FilePlaybackClock(0, 0.0, 3f), 4))
        assertEquals(2, index.forwardDepth(0, FilePlaybackClock(0, 0.0, -3f), 12))
        assertEquals(0, extraOriginals(32, 12, true))
        assertEquals(10, extraOriginals(512, 8, true))
        assertEquals(0, extraOriginals(512, 8, false))
    }

    @Test fun limitNeedsPersistentDeficitAndRecovers() {
        val flow = FileSpeedLimit()
        repeat(20) { assertEquals(-3f, flow.speed(-3f, it == 2, 10000.0)) }
        repeat(200) { assertTrue(flow.speed(-3f, true, 10000.0) in -3f..-1f) }
        assertEquals(-1f, flow.speed(-3f, true, 10000.0))
        repeat(400) { flow.speed(-3f, false, 10000.0) }
        assertEquals(-3f, flow.speed(-3f, false, 10000.0))
    }

    @Test fun shortPcmStaysInOneBuffer() {
        val cache = FilePcmCache(48000, 2, 56_710_000)
        assertTrue(cache.whole)
        val first = cache.front
        assertTrue(first.pcm.capacity() < 16 * 1024 * 1024)
        assertSame(first, cache.select(55 * 48000L, -3f))
        assertSame(first, cache.select(0, 1f))
    }

    @Test fun windowOverlapPreservesAbsolutePositionAndAllowsImmediateReversal() {
        val cache = FilePcmCache(8000, 1, 2000_000_000)
        val first = cache.front
        first.end = cache.capacity
        first.complete = true
        assertSame(first, cache.select(6 * 8000, 3f))
        val second = cache.wanted
        assertEquals(64000L, second.start)
        assertNotSame(first.pcm, second.pcm)
        assertSame(first, cache.select(9 * 8000, 3f))
        second.end = cache.capacity
        second.complete = true
        assertSame(second, cache.select(9 * 8000, 3f))
        assertSame(first, cache.select(9 * 8000, -3f))
        assertSame(second, cache.select(9 * 8000, 3f))
        val seek = cache.select(100 * 8000, -3f)
        assertEquals(92 * 8000L, seek.start)
        assertSame(first.pcm, seek.pcm)
        assertSame(second, cache.select(12 * 8000, 1f))
    }
}

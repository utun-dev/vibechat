package com.utun.chat.data

import android.media.MediaCodec
import android.view.Surface
import org.junit.Assert.*
import org.junit.Test

class StreamStripedPlaybackTest {
    private fun waitFor(condition: () -> Boolean) {
        val deadline = System.nanoTime() + 2_000_000_000L
        while (!condition() && System.nanoTime() < deadline) Thread.sleep(2)
        assertTrue(condition())
    }

    private fun part(count: Int, index: Int, pts: Long, key: Boolean, revision: Long = 1) =
        StreamVideoPlayback.Frame(pts, key, 1280, count * 176, 90, revision, StreamVideoCodec.H264,
            byteArrayOf(), byteArrayOf(1), StreamStripe(index, count, index * 176, 176))

    @Test fun firstStripeStartsBeforeRestAndRollingKeysOnlyComposeMatchingPts() {
        for (count in 1..4) {
            MediaCodec.created.clear(); StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
            val player = StreamStripedPlayback(1, Surface(), null, {}, {})
            player.start()
            try {
                player.update(Long.MAX_VALUE, -1, 0); player.anchor(count * 1000L)
                player.offer(part(count, 0, 1000, true))
                waitFor { MediaCodec.created.size == 1 && player.state.inputs == 1L }
                if (count > 1) assertTrue(StreamStripeGraphics.composed.isEmpty())
                for (frame in 0 until count) {
                    for (i in (if (frame == 0) 1 else 0) until count) {
                        waitFor { player.wantsInput }
                        player.offer(part(count, i, (frame + 1) * 1000L, frame == i))
                    }
                }
                player.finish()
                waitFor { player.failure != null || player.state.ended }
                assertNull(player.failure)
                assertEquals(listOf(List(count) { count * 1000L }), StreamStripeGraphics.composed.toList())
                assertEquals(count * 1000L, player.state.decodedPts)
                assertFalse(player.state.waitingDecoder)
            } finally { player.close() }
            assertTrue(MediaCodec.created.all { it.released })
        }
    }

    @Test fun overlappedTexturesCanArriveBackwardsButCannotCrossPts() {
        StreamStripeGraphics.composed.clear()
        StreamStripeGraphics.writes.clear()
        val window = StreamViewerWindow().apply { holdTextures = true }
        val player = StreamStripedPlayback(10, Surface(), StreamVideoSurfaceGate().apply { viewer = window }, {}, {})
        player.start()
        try {
            player.update(Long.MAX_VALUE, -1, 0)
            for (lane in 0..3) {
                player.offer(part(4, lane, 1000, true))
                waitFor { window.callbacks.size == lane + 1 }
            }
            for (lane in 0..3) player.offer(part(4, lane, 2000, false).copy(rotation = 180))
            waitFor { player.state.inputs == 8L }
            val first = List(4) { window.callbacks.remove() }
            for (i in 3 downTo 1) {
                first[i]()
                waitFor { StreamStripeGraphics.writes.size == 4 - i }
                assertTrue(StreamStripeGraphics.composed.isEmpty())
                assertTrue(window.callbacks.isEmpty())
            }
            window.holdTextures = false
            first[0]()
            player.finish()
            waitFor { player.state.ended || player.failure != null }
            assertNull(player.failure)
            assertEquals(listOf(List(4) { 1000L }, List(4) { 2000L }), StreamStripeGraphics.composed.toList())
            assertEquals(180, window.rotation)
        } finally { player.close() }
    }

    @Test fun queuedTurnsKeepEachFramesAngleAndAllFourDecoders() {
        for (buffered in listOf(false, true)) {
            MediaCodec.created.clear()
            val gate = if (buffered) StreamVideoSurfaceGate().apply { viewer = StreamViewerWindow() } else null
            val player = StreamStripedPlayback(10, Surface(), gate, {}, {})
            player.start()
            try {
                player.update(0, 2000, 0)
                for (i in 0..3) player.offer(part(4, i, 1000, true))
                for (i in 0..3) player.offer(part(4, i, 2000, false).copy(rotation = 180))
                waitFor { player.state.inputs == 8L }
                player.update(1000, 2000, 0)
                waitFor { player.state.shownPts == 1000L }
                assertEquals(90, player.state.shownRotation)
                if (buffered) assertEquals(90, gate?.viewer?.rotation)
                player.update(2000, 2000, 0)
                waitFor { player.state.shownPts == 2000L }
                assertEquals(180, player.state.shownRotation)
                if (buffered) assertEquals(180, gate?.viewer?.rotation)
                assertEquals(4, MediaCodec.created.size)
                assertNull(player.failure)
            } finally { player.close() }
        }
    }

    @Test fun resetDropsPartialFrameAndReopensTheLanesOnKey() {
        MediaCodec.created.clear(); StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
        val player = StreamStripedPlayback(2, Surface(), null, {}, {})
        player.start()
        try {
            player.update(Long.MAX_VALUE, -1, 0)
            player.offer(part(4, 0, 1000, true))
            waitFor { player.state.inputs == 1L }
            val old = MediaCodec.created.single()
            player.reset()
            for (i in 0..3) player.offer(part(4, i, 2000, true, revision = 2))
            player.finish()
            waitFor { player.failure != null || player.state.ended }
            assertNull(player.failure); assertTrue(old.released)
            assertEquals(listOf(List(4) { 2000L }), StreamStripeGraphics.composed.toList())
        } finally { player.close() }
    }

    @Test fun abortPreviousKeepsReferencesAndShowsTheFollowingDelta() {
        MediaCodec.created.clear()
        StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
        val player = StreamStripedPlayback(4, Surface(), null, {}, {})
        player.start()
        try {
            player.update(Long.MAX_VALUE, -1, 0)
            for (i in 0..3) player.offer(part(4, i, 1000, true))
            waitFor { player.state.shown == 1L }
            player.offer(part(4, 0, 2000, false))
            waitFor { player.state.inputs == 5L }
            for (i in 0..3) player.offer(part(4, i, 3000, false).copy(abortPrevious = i == 0))
            player.finish()
            waitFor { player.failure != null || player.state.ended }
            assertNull(player.failure)
            assertEquals(9L, player.state.inputs)
            assertEquals(4, MediaCodec.created.size)
            assertEquals(listOf(List(4) { 1000L }, List(4) { 3000L }), StreamStripeGraphics.composed.toList())
        } finally { player.close() }
    }

    @Test fun endWithAnIncompleteFrameDoesNotSubmitIt() {
        MediaCodec.created.clear(); StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
        val player = StreamStripedPlayback(3, Surface(), null, {}, {})
        player.start()
        try {
            player.update(Long.MAX_VALUE, -1, 0)
            player.offer(part(4, 0, 1000, true)); player.finish()
            waitFor { player.failure != null || player.state.ended }
            assertNull(player.failure); assertTrue(StreamStripeGraphics.composed.isEmpty())
        } finally { player.close() }
    }

    @Test fun writesEachStripeButOnlyPresentsCompleteFrames() {
        for (count in 1..4) {
            StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
            val player = StreamStripedPlayback(5, Surface(), StreamVideoSurfaceGate().apply { viewer = StreamViewerWindow() }, {}, {})
            player.start()
            try {
                player.update(Long.MAX_VALUE, -1, 0)
                for (i in 0 until count) player.offer(part(count, i, 1000, true))
                waitFor { player.state.shown == 1L }
                for (i in 0 until count) {
                    player.offer(part(count, i, 2000, false))
                    waitFor { StreamStripeGraphics.writes.size == count + i + 1 }
                    if (i + 1 < count) assertEquals(1, StreamStripeGraphics.composed.size)
                    if (i + 1 < count) assertEquals(1000L, player.state.shownPts)
                }
                player.finish()
                waitFor { player.state.ended }
                assertEquals(2000L, player.state.shownPts)
                assertEquals(2L, player.state.shown)
                assertEquals(List(count) { 2000L }, StreamStripeGraphics.composed.last())
                assertNull(player.failure)
            } finally { player.close() }
        }
    }

    @Test fun bufferedRecoversAfterAnIncompleteFrameWithoutReopeningDecoders() {
        MediaCodec.created.clear(); StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
        val player = StreamStripedPlayback(7, Surface(), StreamVideoSurfaceGate().apply { viewer = StreamViewerWindow() }, {}, {})
        player.start()
        try {
            player.update(Long.MAX_VALUE, -1, 0)
            for (i in 0..1) player.offer(part(2, i, 1000, true))
            waitFor { player.state.shown == 1L }
            player.offer(part(2, 0, 2000, false))
            waitFor { StreamStripeGraphics.writes.size == 3 }
            for (i in 0..1) player.offer(part(2, i, 3000, false).copy(abortPrevious = i == 0))
            player.finish()
            waitFor { player.state.ended }
            assertNull(player.failure)
            assertEquals(2, MediaCodec.created.size)
            assertEquals(3000L, player.state.shownPts)
            assertEquals(listOf(List(2) { 1000L }, List(2) { 3000L }), StreamStripeGraphics.composed.toList())
        } finally { player.close() }
    }

    @Test fun bufferedWithClockStillWaitsForPtsAndAllStripes() {
        StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
        val player = StreamStripedPlayback(6, Surface(), StreamVideoSurfaceGate().apply { viewer = StreamViewerWindow() }, {}, {})
        player.start()
        try {
            player.update(1000, 3000, 0)
            for (i in 0..1) player.offer(part(2, i, 1000, true))
            waitFor { player.state.shown == 1L }
            for (i in 0..1) player.offer(part(2, i, 2000, false))
            waitFor { player.state.inputs == 4L && player.state.inflight == 0 && StreamStripeGraphics.writes.size == 4 }
            assertEquals(1, StreamStripeGraphics.composed.size)
            player.update(2000, 3000, 0)
            waitFor { player.state.shown == 2L }
            assertEquals(listOf(2000L, 2000L), StreamStripeGraphics.composed.last())
        } finally { player.close() }
    }

    @Test fun clockJumpDiscardsPreparedBufferBeforeItCanBeDisplayed() {
        StreamStripeGraphics.composed.clear(); StreamStripeGraphics.writes.clear()
        val player = StreamStripedPlayback(6, Surface(), StreamVideoSurfaceGate().apply { viewer = StreamViewerWindow() }, {}, {})
        player.start()
        try {
            player.update(0, 300000, 0)
            player.offer(part(1, 0, 1000, true))
            waitFor { player.state.decodedPts == 1000L }
            player.update(300000, 300000, 0)
            player.offer(part(1, 0, 300000, false))
            waitFor { player.state.shown == 1L }
            assertEquals(listOf(300000L), StreamStripeGraphics.composed.single())
        } finally { player.close() }
    }

    @Test fun viewerTimingSeparatesPtsFromDisplayAndReportsMissingLanes() {
        val frame = StreamViewerTrace.Frame(123, 1_000_000, 2, false)
        frame.lanes[1].decoded = 3_000_000
        assertTrue(frame.summary(1).contains("allDecoded=-"))
        frame.lanes[0].decoded = 4_000_000
        frame.waiting = 5_000_000
        frame.due = 9_000_000
        frame.submit = 10_000_000
        frame.latch = 11_000_000
        frame.present = 16_000_000
        val report = frame.summary(1)
        assertTrue(report, report.contains("allDecoded=3000 ptsWait=4000 submit=9000 latch=10000 present=15000"))
        assertTrue(report, report.contains("submitToLatch=1000 latchToPresent=5000"))
    }

    @Test fun resetDropsBothReadyAndPartiallyDrawnFrame() {
        StreamStripeGraphics.composed.clear()
        StreamStripeGraphics.writes.clear()
        val window = StreamViewerWindow().apply { blocked = true }
        val player = StreamStripedPlayback(9, Surface(), StreamVideoSurfaceGate().apply { viewer = window }, {}, {})
        player.start()
        try {
            player.update(Long.MAX_VALUE, -1, 0)
            for (i in 0..1) player.offer(part(2, i, 1000, true))
            waitFor { player.state.decoded == 1L }
            player.offer(part(2, 0, 2000, false))
            waitFor { StreamStripeGraphics.writes.size == 3 }
            player.reset()
            window.blocked = false
            for (i in 0..2) player.offer(part(3, i, 3000, true, revision = 2))
            player.finish()
            waitFor { player.state.ended }
            assertNull(player.failure)
            assertEquals(listOf(List(3) { 3000L }), StreamStripeGraphics.composed.toList())
        } finally { player.close() }
    }

    @Test fun delayedCommitKeepsOnlyLatestCompleteFrame() {
        StreamStripeGraphics.composed.clear()
        val window = StreamViewerWindow()
        val player = StreamStripedPlayback(8, Surface(), StreamVideoSurfaceGate().apply { viewer = window }, {}, {})
        player.start()
        try {
            player.update(Long.MAX_VALUE, -1, 0)
            for (pts in 1L..4L) {
                for (i in 0..3) player.offer(part(4, i, pts, pts == 1L))
                waitFor { player.state.decoded == pts }
                window.blocked = true
            }
            assertEquals(1L, player.state.shownPts)
            player.finish()
            window.blocked = false
            window.wake!!()
            waitFor { player.state.ended }
            assertNull(player.failure)
            assertEquals(listOf(List(4) { 1L }, List(4) { 4L }), StreamStripeGraphics.composed.toList())
        } finally { player.close() }
    }
}

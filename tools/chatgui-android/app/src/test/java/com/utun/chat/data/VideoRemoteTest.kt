package com.utun.chat.data

import com.utun.chat.ui.screens.PendingMarkMove
import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Test
import java.nio.ByteBuffer
import java.util.Base64

class VideoRemoteTest {
    private fun state() = JSONObject("""{
        "session":"abc","stamp":1,"seq":1784000012345123,"duration":60000,"position":12000,"display":12000.25,
        "playing":true,"speed":-0.6,"rate":-60,"mode":2,"smooth":false,"audio":1,"volume":75,"compressor":0,
        "start":11000,"stop":13200,"frame":300,"exact":true,"selected":3000,"rev":2,"count":3
    }""")
    private fun encode(b: ByteBuffer) = Base64.getEncoder().encodeToString(b.array())

    @Test fun presenceBeforeFirstProbeAndLateReplies() {
        val sources = VideoPresence()
        val pc = VideoRemote.Target("group", "desktop")
        val other = VideoRemote.Target("group", "laptop")
        assertTrue(sources.observe(pc, "first", 1))
        assertEquals("first", sources.available.value[pc]?.session)
        sources.observe(other, "first", 2)
        sources.observe(pc, "second", 3)
        sources.close(pc, "first", 4)
        assertFalse(sources.observe(pc, "first", 5))
        assertEquals("second", sources.available.value[pc]?.session)
        sources.close(pc, "second", 6)
        assertFalse(sources.observe(pc, "second", 7))
        assertEquals(setOf(other), sources.available.value.keys)
        sources.clear()
        assertTrue(sources.available.value.isEmpty())
    }

    @Test fun videoHistoryBelongsToOneSession() {
        val chat = VideoState.read(state().put("history", true), null, 0)
        assertTrue(chat.history)
        assertTrue(VideoState.read(state(), chat, 10).history)
        assertFalse(VideoState.read(state().put("session", "other"), chat, 20).history)
    }

    @Test fun compressorLimits() {
        for (db in listOf(0, 10, 20, 30, 40, 50)) {
            val p = VideoState.read(state().put("compressor", db), null, 0)
            assertEquals(db, p.compressorDb)
            assertEquals(75, p.volume)
        }
        assertThrows(IllegalArgumentException::class.java) { VideoState.read(state().put("compressor", 15), null, 0) }
    }

    @Test fun vfrCoordinates() {
        val frames = ByteBuffer.allocate(15).putInt(0).put(1).putInt(40).put(0).putInt(110).put(0)
        val r = state().put("frames", encode(frames)).put("left", true).put("right", true)
        val strip = VideoState.read(r, null, 0).strip!!
        assertEquals(1.5, strip.index(75.0), 0.00001)
        assertEquals(75.0, strip.time(1.5), 0.00001)
        assertEquals(listOf(true, false, false), strip.keys)
        assertNull(strip.request(40.0, 80, 16.0, 150))
    }

    @Test fun ticksWhileLoading() {
        val times = listOf(400, 440, 480)
        val strip = FrameStrip(times, listOf(false, true, false), false, false)
        assertEquals(-12..-8, strip.ticks(0.0, 2))
        assertEquals(8..12, strip.ticks(800.0, 2))
        assertEquals(800, strip.request(800.0, 18, 0.0, 1000))
        val full = FrameStrip(times, strip.keys, true, true)
        assertEquals(0..2, full.ticks(440.0, 8))
    }

    @Test fun holdAndScaledJog() {
        val strip = FrameStrip(listOf(0, 40, 110, 150), listOf(true, false, false, false), true, false)
        val p = VideoState.read(state().put("grab", 1001L).put("anchor", 40.25), null, 0)
        assertEquals(1001L, p.grab)
        assertEquals(40.25, p.anchor, 0.0)
        for (scale in listOf(1, 2, 4, 6, 8)) {
            val jog = JogDrag(strip, scale, 60000)
            for (dx in listOf(0f, .5f, -1.5f, 0f)) assertNull(jog.move(dx, 9f, 2f, p.anchor))
            assertEquals(70 * scale, jog.move(9f, 9f, 2f, 40.0))
            assertEquals(-40 * scale, jog.move(-9f, 9f, 2f, 40.0))
            assertEquals(0, jog.move(0f, 9f, 2f, 40.0))
        }
    }

    @Test fun verticalZoomKeepsTheGrabAndPosition() {
        val strip = FrameStrip(List(128) { it * 40 }, List(128) { false }, true, true)
        val jog = JogDrag(strip, 1, 5120)
        fun zoom(dx: Int, outside: Int) = jog.zoom(dx.toFloat(), outside.toFloat(), 8f, 48f)
        fun move(dx: Int) = jog.move(dx.toFloat(), 9f, 8f, 2000.0)
        assertEquals(1, zoom(0, 7))
        assertEquals(2, zoom(0, 10))
        assertNull(move(1))
        assertEquals(2, zoom(0, 25))
        assertEquals(80, move(9))
        assertEquals(4, zoom(9, 60))
        assertEquals(80, move(9))
        assertEquals(240, move(18))
        assertEquals(4, zoom(18, 30))
        assertEquals(4, zoom(18, 0))
        assertEquals(2, zoom(18, -12))
        assertEquals(240, move(18))
        assertEquals(160, move(9))
        assertEquals(1, zoom(9, -60))
        assertEquals(120, move(0))
        assertEquals(1, zoom(0, 0))
        assertEquals(4, zoom(0, 60))
    }

    @Test fun jogZoomUsesAllStepsWithoutMovingSelectedFrame() {
        val strip = FrameStrip(List(128) { it * 40 }, List(128) { false }, true, true)
        val jog = JogDrag(strip, JogDrag.DefaultScale, 5120)
        fun zoom(dx: Float, y: Float) = jog.zoom(dx, y, 8f, 48f)
        fun move(dx: Float) = jog.move(dx, 9f, 8f, 2000.0)
        assertEquals(4, zoom(0f, 0f))
        assertEquals(160, move(9f))
        assertEquals(6, zoom(9f, 10f))
        assertEquals(160, move(9f))
        assertEquals(400, move(18f))
        assertEquals(8, zoom(18f, 56f))
        assertEquals(400, move(18f))
        assertEquals(720, move(27f))
        assertEquals(8, zoom(27f, 500f))
        assertEquals(8, zoom(27f, 0f))
        assertEquals(6, zoom(27f, -10f))
        assertEquals(4, zoom(27f, -56f))
        assertEquals(2, zoom(27f, -104f))
        assertEquals(1, zoom(27f, -152f))
        assertEquals(720, move(27f))
        assertEquals(8, zoom(27f, 152f))
    }

    @Test fun scaledTicksKeepSparseKeysAndLimitDenseKeys() {
        val indices = 0..127
        val keys = listOf(7, 33, 54, 80, 119)
        fun strip(key: (Int) -> Boolean) = FrameStrip(indices.map { it * 40 }, indices.map(key), true, true)
        for (scale in listOf(1, 2, 4, 6, 8)) {
            val ticks = JogTicks(strip { it in keys }, scale)
            assertEquals(keys, indices.filter { ticks[it] == JogTicks.Kind.Key })
            val shown = indices.filter { ticks[it] != null }
            assertTrue(shown.zipWithNext().all { it.second - it.first >= scale })
            if (scale == 1) assertEquals(indices.toList(), shown)
            val dense = JogTicks(strip { true }, scale)
            assertEquals((indices step scale).toList(), indices.filter { dense[it] == JogTicks.Kind.Key })
            val grid = JogTicks(null, scale)
            assertEquals((indices step scale).toList(), indices.filter { grid[it] != null })
            assertEquals(JogTicks.Kind.Major, grid[5 * scale])
            assertEquals(JogTicks.Kind.Minor, grid[-scale])
        }
    }

    @Test fun ticksAcrossPageEdges() {
        fun page(start: Int, key: (Int) -> Boolean) = FrameStrip(List(128) { (it + start) * 40 }, List(128, key), false, false)
        val strip = page(100) { true }
        val extended = strip.merge(page(37) { true })
        for (scale in listOf(2, 4, 6, 8)) {
            val edge = JogTicks(page(100) { it == 127 }, scale)
            assertEquals(JogTicks.Kind.Key, edge[127])
            for (i in 128 until 127 + scale) assertNull(edge[i])
            val before = JogTicks(strip, scale)
            val after = JogTicks(extended, scale)
            for (i in strip.times.indices) assertEquals(before[i], after[i + 63])
        }
    }

    @Test fun prefetchAndMerge() {
        fun page(start: Int) = FrameStrip(List(128) { (it + start) * 40 }, List(128) { (it + start) % 10 == 0 }, start == 0, false)
        val strip = page(100)
        val at = 164 * 40.0
        assertNull(strip.request(at, 20, 1.0, 60000))
        assertEquals(strip.times.last(), strip.request(at, 20, 16.0, 60000))
        assertEquals(strip.times.first(), strip.request(at, 20, -16.0, 60000))
        assertNotNull(strip.request(at, 80, 0.0, 60000))
        val both = strip.merge(page(180)).merge(page(20))
        assertNull(both.request(at, 80, 0.0, 60000))
        assertEquals((20..307).map { it * 40 }, both.times)
        assertEquals((20..307).map { it % 10 == 0 }, both.keys)
        assertTrue(both.merge(page(0)).left)
        val extended = strip.merge(page(37))
        for (scale in listOf(1, 2, 4, 6, 8)) {
            val before = JogTicks(strip, scale)
            val after = JogTicks(extended, scale)
            for (i in scale..strip.times.lastIndex) assertEquals(before[i], after[i + 63])
        }
        val jumped = both.merge(page(500))
        assertEquals(page(500).times, jumped.times)
        assertFalse(jumped.covers(at))
        var cached = page(0)
        for (start in 80..8000 step 80) cached = cached.merge(page(start))
        assertFalse(cached.left)
        assertTrue(cached.times.size <= 1152)
        assertEquals(8127 * 40, cached.times.last())
    }

    @Test fun pagesAndSessionChange() {
        val page = state().put("first", 0).put("marks", encode(ByteBuffer.allocate(8).putInt(100).putInt(250)))
        val p = VideoState.read(page, null, 40)
        assertEquals(1784000012345123L, p.seq)
        val rest = state().put("first", 2).put("marks", encode(ByteBuffer.allocate(4).putInt(3000)))
        val complete = VideoState.read(rest, p, 60)
        assertEquals(listOf(100, 250, 3000), complete.marks)
        assertTrue(VideoState.read(rest.put("rev", 3), p, 80).marks.isEmpty())
        assertTrue(VideoState.read(state().put("session", "xyz"), complete, 90).marks.isEmpty())
    }

    @Test fun bookmarkMoveKeepsOtherMarksUntilLastPage() {
        val before = VideoState.read(state(), null, 0).copy(marks = listOf(100, 250, 3000))
        val seq = before.seq + 1
        val move = PendingMarkMove(before, 250, 450, seq)
        assertEquals(listOf(100, 450, 3000), move.marks)
        assertTrue(move.waiting(before))
        assertFalse(move.waiting(before.copy(seq = seq, rejected = seq)))
        val reply = state().put("seq", seq).put("rev", 3).put("selected", 450)
        val ack = VideoState.read(reply, before, 10)
        assertTrue(move.waiting(ack))
        val first = VideoState.read(reply.put("first", 0).put("marks", encode(ByteBuffer.allocate(8).putInt(100).putInt(450))), ack, 20)
        assertTrue(move.waiting(first))
        val last = VideoState.read(reply.put("first", 2).put("marks", encode(ByteBuffer.allocate(4).putInt(3000))), first, 30)
        assertFalse(move.waiting(last))
        assertEquals(move.marks, last.marks)
    }

    @Test fun freeCoastNeverSnapsBackOnRefresh() {
        for (sign in listOf(-1.0, 1.0)) {
            val speed = sign * 12.0
            val base = 12000.0
            val r = state().put("playing", false).put("speed", speed).put("display", base)
                .put("coast", JSONObject().put("decay", 300))
            var p = VideoState.read(r, null, 0)
            assertEquals(base + speed * 300 * (1 - kotlin.math.exp(-1.0)), p.projected(300), .001)
            var last = base
            for (t in 1..1300) {
                if (t % 100 == 0) {
                    // Неравномерная доставка снимков относительно локальной развёртки.
                    val age = t - if (t % 200 == 0) 12 else 0
                    val factor = kotlin.math.exp(-age / 300.0)
                    r.put("display", base + speed * 300 * (1 - factor)).put("speed", speed * factor)
                    val refreshed = VideoState.read(r, p, t.toLong())
                    assertEquals(p.projected(t.toLong()), refreshed.projected(t.toLong()), .001)
                    p = refreshed
                }
                val next = p.projected(t.toLong())
                assertTrue("t=$t sign=$sign from=$last to=$next", sign * (next - last) >= 0)
                last = next
            }
            assertNull(VideoState.read(state(), p, 1350).coast)
        }
    }

    @Test fun jogReturnsToSliderAndMayChangeDirection() {
        val coast = JSONObject("""{"start":10,"target":-1,"elapsed":100,"scale":0.8}""")
        val p = VideoState.read(state().put("coast", coast), null, 0)
        val curve = FileTempoReturn(10f, -1f)
        for (dt in listOf(0L, 50L, 200L, 500L, 600L)) {
            val expected = p.display + .8 * curve.distanceUs(100000.0, dt * 1000.0) / 1000
            assertEquals(expected, p.projected(dt), .00001)
        }
        assertTrue(p.projected(200) > p.display)
        assertTrue(p.projected(600) < p.projected(500))
    }

    @Test fun rampEventsAndRecovery() {
        val p = VideoState.read(state(), null, 0)
        val ramp = JSONObject("""{"start":12000,"factor":1,"stop":12100,"duration":300,"elapsed":0}""")
        val event = JSONObject("""{"session":"abc","event":"ramp","stamp":2,"playing":false,"speed":1}""").put("ramp", ramp)
        val brake = VideoState.read(event, p, 100)
        assertEquals(p.seq, brake.seq)
        assertEquals(12087.5, brake.projected(250), 0.0001)
        assertEquals(12100.0, brake.projected(400), 0.0001)
        val snapshot = state().put("playing", false).put("speed", 1).put("ramp", ramp.put("elapsed", 150))
        assertEquals(brake.projected(300), VideoState.read(snapshot, p, 250).projected(300), 0.0001)
        val delayed = VideoState.read(snapshot, brake, 280)
        assertEquals(brake.projected(300), delayed.projected(300), 0.0001)
        assertNull(VideoState.read(state(), brake, 500).ramp)
    }

    @Test fun reverseRampAndDirectionChange() {
        val ramp = PlaybackRamp(12000.0, 0.0, -1.0, 300.0, 0.0)
        assertEquals(11962.5, ramp.position(150.0, true, -1.0), 0.0001)
        assertEquals(11750.0, ramp.position(400.0, true, -1.0), 0.0001)
        val brake = ramp.copy(start = 11962.5, factor = 0.5)
        assertEquals(11925.0, brake.position(200.0, false, -1.0), 0.0001)
    }

    @Test fun reverseZeroAndPause() {
        val p = VideoState.read(state(), null, 100)
        assertEquals(11940.25, p.projected(200), 0.0001)
        assertEquals(11760.25, p.projected(1000), 0.0001)
        assertEquals(p.display, p.copy(speed = 0.0).projected(200), 0.0001)
        assertEquals(p.display, p.copy(playing = false).projected(200), 0.0001)
    }

    @Test(expected = IllegalArgumentException::class)
    fun invalidMap() {
        VideoState.read(state().put("keys", "AAAA"), null, 0)
    }
}

package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class StreamStartupDecodeTest {
    private fun delivery(age: Long = 0, handle: Long = 1) = longArrayOf(0, 0, 0, 0, 0, 0, 0, 0, age, handle, 1, 1, 0)
    private fun viewer(id: Long, codec: StreamVideoCodec, width: Int, stripes: Int = 0) = StreamStartupDecode(id).apply {
        format(codec, width, width * 9 / 16, stripes)
        delivery(delivery(), 100)
    }

    private fun feed(d: StreamStartupDecode, range: IntRange, busy: Boolean = true, step: Long = 33_333, lag: Long = 300_000) {
        for (i in range) {
            val now = i * 50_000L
            d.observe(now, now + lag, StreamVideoPlayback.State(decoded = i.toLong(), decodedPts = i * step, shown = 1, waitingDecoder = busy))
        }
    }

    @Test fun onlyOneSlowViewerStopsThenAllOthersMustBeMeasuredAgain() {
        val light = viewer(1, StreamVideoCodec.H264, 1920)
        val heavy = viewer(2, StreamVideoCodec.H265, 1920, 4)
        val healthy = viewer(3, StreamVideoCodec.AV1, 3840)
        val all = listOf(light, healthy, heavy)
        feed(light, 0..40); feed(heavy, 10..40); feed(healthy, 0..40, busy = false)
        StreamStartupDecode.checkGrid(all, 2_000_000)
        assertTrue(all.none { it.stopped })
        feed(heavy, 41..50)
        StreamStartupDecode.checkGrid(all, 2_500_000)
        assertEquals(listOf(heavy), all.filter { it.stopped })
        StreamStartupDecode.checkGrid(all, 2_750_000)
        assertFalse(light.stopped)
        feed(light, 51..91)
        StreamStartupDecode.checkGrid(all, 4_550_000)
        assertTrue(light.stopped); assertFalse(healthy.stopped)
    }

    @Test fun largeH264OutranksSmallerHevcAndStaleSamplesDoNotCount() {
        val hd = viewer(1, StreamVideoCodec.H265, 1280, 1)
        val big = viewer(2, StreamVideoCodec.H264, 1920)
        feed(hd, 0..40); feed(big, 0..40)
        StreamStartupDecode.checkGrid(listOf(hd, big), 2_000_000)
        assertTrue(big.stopped); assertFalse(hd.stopped)
        feed(hd, 50..90)
        assertFalse(hd.stopIfConfirmed(6_500_000))
    }

    @Test fun changedHopWaitsForFreshEvidenceAndFormatResetsTheWindow() {
        val d = viewer(4, StreamVideoCodec.VP9, 1920)
        feed(d, 0..20)
        d.delivery(delivery(age = 5000, handle = 2), 1200)
        feed(d, 21..70); assertFalse(d.stopIfConfirmed(3_500_000))
        d.delivery(delivery(handle = 2), 3500)
        feed(d, 71..91)
        d.format(StreamVideoCodec.AV1, 1280, 720, 1)
        feed(d, 92..112); assertFalse(d.stopIfConfirmed(5_600_000))
        feed(d, 113..132); assertTrue(d.stopIfConfirmed(6_600_000))
    }

    @Test fun catchingUpOrAlreadyPlayingCannotTriggerAStop() {
        val d = viewer(5, StreamVideoCodec.H264, 640)
        feed(d, 0..40, step = 55_000, lag = 500_000)
        assertFalse(d.stopIfConfirmed(2_000_000))
        feed(d, 41..42, step = 55_000, lag = 250_000)
        assertFalse(d.active)
        feed(d, 43..90)
        assertFalse(d.stopIfConfirmed(4_500_000))
    }
}

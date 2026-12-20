package com.utun.chat.data

import org.junit.Assert.assertTrue
import org.junit.Test

class StreamFrameTraceTest {
    @Test fun previewCountsWholeFramesWithStatisticsClosedAndIgnoresFenceReports() {
        val stats = StreamStats()
        stats.previewFrame(StreamStats.Output.TEXTURE)
        stats.previewFrame(StreamStats.Output.SUBMIT)
        stats.previewFrame(StreamStats.Output.COMMIT)
        stats.frame(StreamStats.Output.PRESENT, 1)
        org.junit.Assert.assertEquals(3L, stats.previewed.get())
        org.junit.Assert.assertEquals(0L, stats.shown.get())
        stats.enabled = true
        stats.previewFrame(StreamStats.Output.TEXTURE)
        org.junit.Assert.assertEquals(4L, stats.previewed.get())
        org.junit.Assert.assertEquals(1L, stats.shown.get())
    }

    @Test fun panelCountsOnlyDistinctPresentTimesWhileVisible() {
        val stats = StreamStats()
        stats.frame(StreamStats.Output.PRESENT, 1)
        stats.enabled = true
        for (t in listOf(2L, 3L, 3L, 2L, 4L)) stats.frame(StreamStats.Output.PRESENT, t)
        stats.enabled = false
        stats.frame(StreamStats.Output.TEXTURE)
        org.junit.Assert.assertEquals(3L, stats.shown.get())
        org.junit.Assert.assertEquals(StreamStats.Output.PRESENT, stats.output)
    }

    @Test fun panelGetsOnlyCurrentViewerFrameAfterReset() {
        val stats = StreamStats()
        val trace = StreamViewerTrace(7).apply { this.stats = stats }
        val frame = StreamVideoPlayback.Frame(100, true, 720, 1280, 0, 1, StreamVideoCodec.H264, byteArrayOf(), byteArrayOf())
        trace.offer(frame, true)
        trace.reset()
        trace.offer(frame.copy(pts = 200), true)
        android.os.Looper.getMainLooper().advanceBy(1000)
        org.junit.Assert.assertEquals(200L, (stats.sample as StreamViewerTrace.Frame).pts)
    }

    @Test fun summaryTracksSlowestLaneAndDisplayIntervals() {
        val frame = StreamFrameTrace.Frame(1100, "raw", 4, 1_000_000)
        frame.submit = 2_000_000
        frame.latch = 4_000_000
        frame.present = 7_000_000
        frame.lanes.forEachIndexed { index, lane -> lane.encoded = 3_000_000L - index * 1000 }
        frame.lanes[0].feed = 3_100_000
        val report = frame.summary()
        assertTrue(report, report.contains("latch=3000 present=6000 submitToLatch=2000 latchToPresent=3000"))
        assertTrue(report, report.contains("allEncoded=2000 allFed=-"))
    }

    @Test fun missingSensorAndPresentationAreExplicit() {
        val report = StreamFrameTrace.Frame(1000, "raw", 0, 0).apply { acquired = 1_100_000 }.summary()
        assertTrue(report, report.contains("sensorMonoNs=- from=pts us acquired=100"))
        assertTrue(report, report.contains("present=- submitToLatch=- latchToPresent=-"))
        assertTrue(report, report.contains("allEncoded=- allFed=-"))
    }
}

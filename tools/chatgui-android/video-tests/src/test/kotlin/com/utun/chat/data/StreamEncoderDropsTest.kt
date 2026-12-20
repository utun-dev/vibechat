package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class StreamEncoderDropsTest {
    @Test fun thresholdCountsFramesOnceAndAllowsLateLanes() {
        for (missing in 0..7) {
            val monitor = StreamEncoderDrops(4)
            for (i in 0L until 100L) {
                monitor.input(i, i * 20_000_000L)
                for (lane in 0..2) if (lane == 0 || i >= missing) monitor.output(i, lane)
            }
            monitor.poll(2_499_999_999L) { fail("premature loss") }
            for (i in 0L until 100L) monitor.output(i, 3)
            val reports = mutableListOf<StreamEncoderDrops.Sample>()
            monitor.poll(2_500_000_000L) { reports.add(it) }
            val result = reports.single()
            assertEquals(missing, result.lost)
            assertEquals(missing > 5, result.overload)
        }
    }

    @Test fun dividedInputAndRecoveryUseOutputCadence() {
        val monitor = StreamEncoderDrops(1, fixedFps = 60)
        val results = mutableListOf<StreamEncoderDrops.Sample>()
        for (i in 0L until 240L) {
            if (i in 10L..20L) continue
            val pts = i * 1_000_000 / 60
            monitor.input(pts, pts * 1000)
            monitor.output(pts, 0)
        }
        monitor.poll(2_500_000_000L) { results.add(it) }
        monitor.poll(4_500_000_000L) { results.add(it) }
        assertEquals(11, results.first().lost)
        assertEquals(0, results.first().encoderLost)
        assertTrue(results.first().overload)
        assertFalse(results.last().overload)
    }

    @Test fun cameraFailureAndTimestampRoundingAreNotEncoderDrops() {
        val monitor = StreamEncoderDrops(1, directCamera = true)
        monitor.input(10000, 0, 1)
        monitor.input(20000, 1, 2)
        monitor.cameraLost(1)
        monitor.output(20001, 0)
        val results = mutableListOf<StreamEncoderDrops.Sample>()
        monitor.poll(2_500_000_000L) { results.add(it) }
        assertEquals(StreamEncoderDrops.Sample(1, 1, 1), results.single())
    }
}

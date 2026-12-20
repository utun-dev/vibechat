package com.utun.chat.data

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class Mp3OutputClockTest {
    @Test fun aNewDeviceRejectsTimestampsFromThePreviousOutputEpoch() {
        val clock = Mp3OutputClock()
        clock.reset(nowUs = 8_000_000)
        assertFalse(clock.timestamp(480, 7_950_000_000, 0, 960, 8_010_000))
        assertFalse(clock.timestamp(480, 8_010_000_000, 0, 960, 8_020_000))
        assertFalse(clock.measured)
        assertTrue(clock.timestamp(960, 8_020_000_000, 0, 1440, 8_030_000))
        assertEquals(8_030_000L, clock.presentationUs(1440, 8_030_000))
    }

    @Test fun baseAdvanceAppliesToAllOutputs() {
        assertEquals(2_020_000L, Mp3OutputClock.correctedUs(2_000_000, bluetooth = false, 0))
        assertEquals(2_020_000L, Mp3OutputClock.correctedUs(2_000_000, bluetooth = false, 200))
        assertEquals(2_020_000L, Mp3OutputClock.correctedUs(2_000_000, bluetooth = true, 0))
    }

    @Test fun bluetoothAdvanceIsAddedToBaseAndClamped() {
        assertEquals(2_070_000L, Mp3OutputClock.correctedUs(2_000_000, bluetooth = true, 50))
        assertEquals(2_220_000L, Mp3OutputClock.correctedUs(2_000_000, bluetooth = true, 200))
        assertEquals(2_220_000L, Mp3OutputClock.correctedUs(2_000_000, bluetooth = true, 400))
        assertEquals(2_020_000L, Mp3OutputClock.correctedUs(2_000_000, bluetooth = true, -1))
    }

    @Test fun timestampUsesBootClockAndActualQueueAndCanBeReset() {
        val clock = Mp3OutputClock()
        val bridgeNs = 8_000_000_000L
        clock.updateHead(480)
        assertEquals(10_010_000L, clock.presentationUs(960, 10_000_000))
        assertFalse(clock.timestamp(480, 2_100_000_000, bridgeNs, 960, 10_000_000))
        clock.updateHead(960)
        assertTrue(clock.timestamp(960, 2_110_000_000, bridgeNs, 1440, 10_010_000))
        assertEquals(10_120_000L, clock.presentationUs(1440, 10_010_000))
        assertFalse(clock.timestamp(960, 2_110_000_000, bridgeNs, 1440, 10_015_000))
        assertTrue(clock.measured)
        clock.reset()
        assertFalse(clock.measured)
        assertEquals(12_020_000L, clock.presentationUs(960, 12_000_000))
    }

    @Test fun audioTrackFrameCountersWrapWithoutChangingTimebase() {
        val clock = Mp3OutputClock()
        for (raw in listOf(0x7fff_ff00L, 0xffff_fe00L, 0xffff_ff00L, 0x20L)) clock.updateHead(raw)
        assertEquals(0x1_0000_0020L, clock.head)
        assertFalse(clock.timestamp(0x20, 1_000_000_000, 0, clock.head + 480, 1_000_000))
        assertTrue(clock.timestamp(0x40, 1_001_000_000, 0, clock.head + 480, 1_001_000))
        assertEquals(1_011_000L, clock.presentationUs(clock.head + 512, 1_001_000))
    }
}

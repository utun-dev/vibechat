package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class Mp3LevelMeterTest {
    @Test fun queuedStereoPeaksWaitForOutputAndReleaseInDb() {
        val meter = Mp3LevelMeter()
        meter.queue(100_000, 0.5f, 0.25f)
        assertEquals(Mp3LevelMeter.silent, meter.sample(99_999))
        val peak = meter.sample(100_000)
        assertEquals(-6.02f, peak.left, 0.01f)
        assertEquals(-12.04f, peak.right, 0.01f)
        val decay = meter.sample(150_000)
        assertEquals(peak.left - 3f, decay.left, 0.01f)
        assertEquals(peak.right - 3f, decay.right, 0.01f)
        assertEquals(Mp3LevelMeter.silent, meter.sample(1_200_000))
    }

    @Test fun shortClipsAreHeldPerChannelAndResetOnOutputChange() {
        val meter = Mp3LevelMeter()
        meter.queue(100_000, 1.05f, 0f)
        val peak = meter.sample(133_000)
        assertTrue(peak.clipLeft)
        assertFalse(peak.clipRight)
        assertEquals(-60f, peak.right, 0.01f)
        assertFalse(meter.sample(300_000).clipLeft)
        meter.queue(400_000, 0f, 1f)
        meter.reset()
        assertEquals(Mp3LevelMeter.silent, meter.sample(400_000))
    }
}

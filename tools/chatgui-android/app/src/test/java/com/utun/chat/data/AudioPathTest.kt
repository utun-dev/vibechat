package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class AudioPathTest {
    @Test fun inputSizeRequestAffectsOnlyTheCaptureCapacity() {
        for (request in listOf(-1, 0, 4096, 4800, 8192, 16384, 64000)) {
            val value = AudioPath.capacitySetting(request)
            val path = AudioPath(inputCapacity = value)
            assertEquals(if (request in listOf(4096, 8192, 16384)) request else 0, value)
            assertEquals(if (value == 0) 16384 else value, path.requestedFrames)
            assertEquals(2, path.startPeriods)
            assertEquals(6, path.reserveMs)
        }
    }

    @Test fun captureKeepsHardwareAndReaderFramesSeparate() {
        val meta = longArrayOf(0, 0, 0, 96, 352, 2, 8256, 16416, 96, 7200)
        val cap = AudioPath.capture(meta, 9, true, null, 2200, -22, 0, 16384)
        meta.fill(0)
        assertEquals(AudioPath.Buffer(8256, 16416, 96, 2), cap.buffer)
        assertEquals(16384, cap.requested)
        assertEquals(352L, cap.readerFrames)
        assertEquals(96, cap.burst)
        assertEquals(false, cap.systemEcho)
        val record = AudioPath.capture(null, 7, false, true, 2500, -34, 1920, 4096)
        assertEquals(0, record.requested)
        assertEquals(true, record.systemEcho)
        assertEquals(1920, record.buffer.capacity)
        assertEquals(-1, record.buffer.xruns)
        assertNull(record.buffer.available)
    }

    @Test fun missingOrInconsistentCountersAreDifferentFromAnEmptyBuffer() {
        assertNull(AudioPath.Buffer(96, 192, -1).available)
        assertNull(AudioPath.Buffer(96, 192, 193).available)
        assertNull(AudioPath.Buffer(0, 0, 0).available)
        assertEquals(0L, AudioPath.Buffer(96, 192, 0).available)
        assertEquals(192L, AudioPath.Buffer(96, 192, 192).available)
    }

    private fun block(index: Int, generation: Long = 1, prepared: Boolean = true) =
        MicrophoneCapture.Frame(ShortArray(480) { index.toShort() }, 1000000000L + index * 10000000L, 480L * index,
            generation = generation, prepared = prepared)

    @Test fun delayedHalfKeepsItsOwnTimeAndExactUnmuteBoundary() {
        val packet = CallPacket()
        assertFalse(packet.append(block(0), true, 0))
        assertTrue(packet.append(block(1), false, 1_015_000))
        assertEquals(1_000_000L, packet.ptsUs)
        assertArrayEquals(ByteArray(960) { if (it < 720) 1 else 0 }, packet.mask)
        assertArrayEquals(ShortArray(960) { if (it < 480) 0 else 1 }, packet.pcm)
    }

    @Test fun neverSpliceDifferentRoutesSkippedBlocksOrEchoModes() {
        val packet = CallPacket()
        assertFalse(packet.append(block(0), false, 0))
        assertFalse(packet.append(block(2), false, 0))
        assertFalse(packet.append(block(3, 2), false, 0))
        assertFalse(packet.append(block(4, 2, false), false, 0))
        assertTrue(packet.append(block(5, 2, false), false, 0))
        assertEquals(3, packet.discarded)
        assertEquals(1_040_000L, packet.ptsUs)
        assertEquals(4, packet.pcm.first().toInt())
    }

    @Test fun minimumAppliesInPhysicalBurstsWithoutSuppressingGrowth() {
        val buffer = CallPlaybackBuffer(96, 2)
        buffer.reset(0, 192, 768, 0)
        repeat(200) { assertNull(buffer.sample(it * 200L, 0, it * 9600L)) }
        assertEquals(288, buffer.sample(40_000, 1, 200 * 9600L)?.frames)
    }

    @Test fun meterTakesSnapshotOfNativeBlock() {
        val values = floatArrayOf(-25f, -14f, 11f, 1f)
        AudioPath.publish(values)
        values.fill(0f)
        val sample = requireNotNull(AudioPath.meter.value)
        assertTrue(sample.speech)
        assertEquals(-25f, sample.input, 0f)
        assertEquals(-14f, sample.output, 0f)
        assertEquals(11f, sample.gain, 0f)
        AudioPath.meter.value = null
    }

    @Test fun mixerReserveRoundsUpAndGrowsOnlyOnNewShortages() {
        val reserve = CallPcmReserve(6)
        assertFalse(reserve.sample(44100, 480, 0, 0))
        assertEquals(523, reserve.frames)
        assertTrue(reserve.sample(44100, 480, 100, 100))
        assertEquals(1046, reserve.frames)
        assertFalse(reserve.sample(44100, 480, 200, 200))
        assertFalse(reserve.sample(44100, 480, 200, 2200))
        assertTrue(reserve.sample(44100, 480, 201, 2300))
        assertTrue(reserve.sample(44100, 480, 202, 4500))
        assertEquals(1920, reserve.frames)
        assertFalse(reserve.sample(44100, 480, 203, 6800))
    }
}

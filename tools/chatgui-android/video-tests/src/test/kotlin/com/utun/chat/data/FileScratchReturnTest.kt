package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test
import kotlin.math.abs

class FileScratchReturnTest {
    @Test fun queuedBlocksFollowAudioTimeDespiteRepeatedVideoTicks() {
        for (start in listOf(-1.5f, 0f, 2.4f)) {
            val curve = FileTempoReturn(start, 1f)
            val audio = FileScratchReturn(48000)
            var previous = start
            for (i in 0 until 80) {
                val lead = if (i % 3 == 0) 30000.0 else 0.0
                val speed = audio.next(curve, 0.0, lead)
                assertTrue(if (start < 1f) speed >= previous else speed <= previous)
                if (i < 51) assertEquals(curve.speed(35000.0 + i * 10000), speed, .000001f)
                if (i >= 57) assertEquals(1f, speed)
                previous = speed
            }
        }
    }

    @Test fun reachesExactTargetAndStaysThereInBothDirections() {
        for (target in listOf(-1f, 0f, .5f, 1f, 3f)) {
            val curve = FileTempoReturn(-2f, target)
            assertEquals(-2f, curve.speed(0.0))
            assertEquals(curve.speed(100000.0) + curve.speed(400000.0), -2f + curve.speed(500000.0), .00001f)
            assertTrue(abs(curve.speed(540000.0) - target) > abs(curve.speed(590000.0) - target))
            assertEquals(target, curve.speed(600000.0))
            assertEquals(target * 20000.0, curve.distanceUs(600000.0, 20000.0), .001)
            val pieces = (0..60).sumOf { curve.distanceUs(it * 10000.0, 10000.0) }
            assertEquals(curve.distanceUs(0.0, 610000.0), pieces, .001)
        }
    }

    @Test fun newGestureStartsFromItsOwnSpeed() {
        val audio = FileScratchReturn(48000)
        audio.next(FileTempoReturn(2f, 1f), 0.0, 20000.0)
        assertTrue(audio.next(FileTempoReturn(-2f, 1f), 0.0, 20000.0) < -1f)
    }

    @Test fun integratedSamplesMatchVideoAcrossZeroAndTail() {
        for (rate in listOf(8000, 22050, 44100, 48000, 192000)) {
            val curve = FileTempoReturn(-1.5f, 1f)
            val audio = FileScratchReturn(rate)
            var position = 0.0
            var previous = -1.5f
            repeat(65) {
                audio.next(curve, 0.0, 1234.0)
                for (step in audio.steps) {
                    assertTrue(step >= previous)
                    previous = step
                    position += step
                }
                val time = (it + 1) * audio.steps.size * 1e6 / rate
                assertEquals(curve.distanceUs(1234.0, time) * rate / 1e6, position, .001)
            }
            assertEquals(1f, previous)
        }
    }
}

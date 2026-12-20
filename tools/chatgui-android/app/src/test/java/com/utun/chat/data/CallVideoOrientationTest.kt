package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class CallVideoOrientationTest {
    @Test fun cameraIconsStayUprightRelativeToLockedDisplay() {
        for (display in listOf(0, 90, 180, 270)) for (device in listOf(0, 90, 180, 270)) {
            val rotation = captureIconRotation(device, display, 0f)
            assertEquals(0, (rotation.toInt() + device + display) % 360)
            assertTrue(rotation in -180f..180f)
        }
        assertEquals(-90f, captureIconRotation(90, 0, 0f))
        assertEquals(90f, captureIconRotation(270, 0, 0f))
        assertEquals(0f, captureIconRotation(270, 90, 0f))
    }

    @Test fun cameraAnimationUsesShortestArcAcrossZeroAndDuringAnotherTurn() {
        var angle = 0f
        for (sensor in listOf(270, 180, 90, 0, 270)) {
            val next = captureIconRotation(sensor, 0, angle)
            assertEquals(angle + 90f, next)
            angle = next
        }
        assertEquals(360f, captureIconRotation(0, 0, 322.5f))
        assertEquals(-90f, captureIconRotation(90, 0, -22.5f))
    }

    @Test fun sensorAnglesUseOppositeDirectionToDisplayAngles() {
        for (sensor in listOf(0, 90, 180, 270)) for (angle in listOf(0, 90, 180, 270)) {
            val orientation = CallVideoOrientation()
            assertTrue(orientation.observe(angle, 0))
            assertEquals((sensor + angle) % 360, orientation.rotation(sensor, false))
            assertEquals((sensor - angle + 360) % 360, orientation.rotation(sensor, true))
        }
    }

    @Test fun boundaryJitterDoesNotTurnFrames() {
        val orientation = CallVideoOrientation()
        orientation.observe(0, 0)
        for (angle in listOf(44, 46, 55, 46, 44)) { orientation.observe(angle, 100); assertFalse(orientation.confirm(1000)) }
        orientation.observe(65, 1000)
        assertFalse(orientation.confirm(1249))
        assertTrue(orientation.confirm(1250))
        assertEquals(90, orientation.degrees)
        orientation.observe(40, 1300)
        assertFalse(orientation.confirm(2000))
    }

    @Test fun flatPositionAndCancelledTurnKeepLastDirection() {
        val orientation = CallVideoOrientation()
        orientation.observe(270, 0)
        orientation.observe(350, 100)
        orientation.observe(-1, 200)
        assertFalse(orientation.confirm(500))
        assertEquals(270, orientation.degrees)
        orientation.observe(350, 600)
        assertTrue(orientation.confirm(850))
        assertEquals(0, orientation.degrees)
        orientation.observe(180, 900)
        orientation.resetPending()
        assertFalse(orientation.confirm(1200))
    }
}

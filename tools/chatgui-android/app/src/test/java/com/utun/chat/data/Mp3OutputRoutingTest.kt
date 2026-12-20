package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class Mp3OutputRoutingTest {
    private val speaker = Mp3OutputDevice(2, 2, "Phone", Mp3OutputKind.Speaker)
    private val wired = Mp3OutputDevice(5, 3, "Wired", Mp3OutputKind.Wired)
    private val bluetooth = Mp3OutputDevice(8, 8, "Bluetooth", Mp3OutputKind.Bluetooth)

    @Test fun autoFollowsPlugAndUnplugAndManualUsesExactDevice() {
        val secondBluetooth = bluetooth.copy(id = 9)
        assertEquals(speaker, mp3PreferredOutput(listOf(speaker), null))
        assertEquals(bluetooth, mp3PreferredOutput(listOf(speaker, bluetooth), null))
        assertEquals(wired, mp3PreferredOutput(listOf(speaker, wired, bluetooth), null))
        assertEquals(speaker, mp3PreferredOutput(listOf(speaker, wired, bluetooth), speaker.id))
        assertEquals(secondBluetooth, mp3PreferredOutput(listOf(speaker, bluetooth, secondBluetooth), null, secondBluetooth.id))
        assertEquals(bluetooth, mp3PreferredOutput(listOf(speaker, bluetooth), wired.id))
        assertEquals(speaker, mp3PreferredOutput(listOf(speaker), bluetooth.id))
    }

    @Test fun routeRequestIsNotConfirmationAndTransientNullDoesNotReapply() {
        val router = Mp3TrackRouting()
        val calls = mutableListOf<Int?>()
        val apply: (Int?) -> Boolean = { calls.add(it); true }
        val wanted = Mp3TrackRouting.Target(wired.id, 0, 1)
        assertTrue(router.update(wanted, speaker.id, 1_000_000, apply).waiting)
        assertTrue(router.update(wanted, null, 1_400_000, apply).waiting)
        assertFalse(router.update(wanted, wired.id, 1_500_000, apply).waiting)
        assertEquals(listOf(wired.id), calls)
        val unplugged = Mp3TrackRouting.Target(bluetooth.id, 0, 2)
        assertTrue(router.update(unplugged, null, 1_700_000, apply).waiting)
        assertFalse(router.update(unplugged, bluetooth.id, 1_800_000, apply).waiting)
        assertEquals(listOf(wired.id, bluetooth.id), calls)
    }

    @Test fun refusedOrUnconfirmedRouteFallsBackOnceAndCanBeRetried() {
        val router = Mp3TrackRouting()
        val calls = mutableListOf<Int?>()
        val apply: (Int?) -> Boolean = { calls.add(it); it != bluetooth.id }
        val wanted = Mp3TrackRouting.Target(wired.id, 0, 1)
        assertTrue(router.update(wanted, speaker.id, 1_000_000, apply).waiting)
        assertTrue(router.update(wanted, speaker.id, 3_000_000, apply).fallback)
        assertTrue(router.update(wanted, speaker.id, 3_100_000, apply).fallback)
        assertEquals(listOf(wired.id, null), calls)
        assertFalse(router.update(wanted.copy(request = 1), wired.id, 3_200_000, apply).fallback)
        assertTrue(router.update(wanted.copy(id = bluetooth.id), wired.id, 3_300_000, apply).fallback)
        assertEquals(listOf(wired.id, null, wired.id, bluetooth.id, null), calls)
    }
}

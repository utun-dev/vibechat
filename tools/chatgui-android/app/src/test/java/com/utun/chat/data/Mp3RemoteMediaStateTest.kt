package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class Mp3RemoteMediaStateTest {
    private val player = Mp3Remote.Player("5", 42, count = 3, active = "track", duration = 32.5, position = 2500, canNext = true)

    @Test fun seekUsesMillisecondsAndRetainsTheTrackId() {
        val state = Mp3RemoteMediaState(player)
        assertEquals(32_500L, state.durationMs)
        assertEquals(8125L, state.positionMs)
        assertEquals(Mp3RemoteMediaState.Command("seek", "track", 5000), state.command("a", "a", "seek", 16_250))
        assertEquals(0, state.command("a", "a", "seek", -1)?.value)
        assertEquals(10_000, state.command("a", "a", "seek", Long.MAX_VALUE)?.value)
        assertNull(Mp3RemoteMediaState(player.copy(duration = 0.0)).command("a", "a", "seek", 1000))
    }

    @Test fun capabilitiesAndTokenMustMatch() {
        val state = Mp3RemoteMediaState(player)
        assertEquals("play", state.command("a", "a", "play")?.op)
        assertEquals("pause", state.command("a", "a", "pause")?.op)
        assertEquals("next", state.command("a", "a", "next")?.op)
        assertNull(state.command("a", "old", "next"))
        assertNull(state.command(null, "old", "next"))
        assertNull(Mp3RemoteMediaState(player.copy(canNext = false)).command("a", "a", "next"))
        val idle = Mp3RemoteMediaState(player.copy(active = ""))
        assertEquals("play", idle.command("a", "a", "play")?.op)
        assertNull(idle.command("a", "a", "pause"))
        assertNull(idle.command("a", "a", "seek"))
        assertNull(Mp3RemoteMediaState(player.copy(count = 0)).command("a", "a", "play"))
    }

    @Test fun remoteVolumeIsClampedAndRelativeKeysStayRelative() {
        val state = Mp3RemoteMediaState(player)
        assertEquals(100, state.command("a", "a", "volume", 105)?.value)
        assertEquals(-1, state.command("a", "a", "adjustVolume", -1)?.value)
        assertEquals(1, state.command("a", "a", "adjustVolume", 1)?.value)
        assertNull(state.command("a", "a", "adjustVolume", 0))
    }
}

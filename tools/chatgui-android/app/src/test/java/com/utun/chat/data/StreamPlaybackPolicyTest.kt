package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class StreamPlaybackPolicyTest {
    @Test fun autoOnlyAcceleratesStripedSourcesAndHonoursExplicitPreferences() {
        for (n in 0..5) {
            assertEquals(n in 1..4, StreamPlaybackPolicy.fromSaved(null).lowLatency(n))
            assertTrue(StreamPlaybackPolicy.fromSaved(true).lowLatency(n))
            assertFalse(StreamPlaybackPolicy.fromSaved(false).lowLatency(n))
        }
        StreamPlaybackPolicy.entries.forEach { assertEquals(it, StreamPlaybackPolicy.fromSaved(it.saved)) }
    }

    @Test fun joinStaysWithinAvailableTracksAndKeepsKeyForRecovery() {
        assertEquals(940_000L, streamJoinPts(100, 990_000, 1_000_000, true, true))
        assertEquals(970_000L, streamJoinPts(100, 990_000, 1_000_000, true, true, STREAM_AUDIO_LC3PLUS_STEREO))
        assertEquals(100L, streamJoinPts(100, 990_000, 1_000_000, false, true, STREAM_AUDIO_LC3PLUS_STEREO))
        assertEquals(500_000L, streamJoinPts(100, 500_000, 1_000_000, true, true))
        assertEquals(500_000L, streamJoinPts(100, 500_000, null, true, true))
        assertEquals(100L, streamJoinPts(100, 990_000, 50_000, true, true))
        assertEquals(100L, streamJoinPts(100, 990_000, 1_000_000, false, true))
        assertEquals(100L, streamJoinPts(100, 990_000, 1_000_000, true, false))
    }
}

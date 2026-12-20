package com.utun.chat.data

import android.media.MediaExtractor
import android.media.MediaFormat
import android.os.Handler
import android.os.Looper
import org.junit.After
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test

class VideoFileTracksTest {
    @Before fun prepare() { Handler.rejectDelayed = false; MediaExtractor.created.clear(); MediaExtractor.nextFailures = emptySet() }
    @After fun release() {
        Handler.rejectDelayed = false; MediaExtractor.created.forEach { it.failures = emptySet() }
        Looper.getMainLooper().advanceBy(30_000)
        assertTrue(MediaExtractor.created.all { it.released })
    }
    @Test fun recordedCodecMismatchCannotBeAcceptedAndStillReleasesTheReader() {
        val failure = runCatching { VideoFileTracks().use { it.verify("file.mp4", "video/hevc") } }.exceptionOrNull()!!
        assertTrue(failure.message!!.contains("codec mismatch")); assertTrue(MediaExtractor.created.single().released)
    }
    @Test fun missingVideoTrackAndInvalidGeometryCannotBeReportedAsVerified() {
        for (missing in listOf(true, false)) {
            val reader = VideoFileTracks(); val sdk = MediaExtractor.created.last()
            if (missing) sdk.formats = emptyList() else sdk.formats.first().values[MediaFormat.KEY_WIDTH] = 0
            assertTrue(runCatching { reader.use { it.verify("file.mp4", "video/avc") } }.isFailure)
            assertTrue(sdk.released)
        }
    }
    @Test fun recordedVideoMustNotRequireRotationFromPlayer() {
        for (rotation in listOf(null, 0, 90, 180, 270)) {
            val reader = VideoFileTracks(); val sdk = MediaExtractor.created.last()
            val format = sdk.formats.first().values
            if (rotation == null) format.remove(MediaFormat.KEY_ROTATION) else format[MediaFormat.KEY_ROTATION] = rotation
            val result = runCatching { reader.use { it.verify("file.mp4", "video/avc") } }
            if (rotation == null || rotation == 0) assertTrue(result.getOrThrow().endsWith("rotation=0"))
            else assertTrue(result.exceptionOrNull()?.message?.contains("needs metadata rotation=$rotation") == true)
            assertTrue(sdk.released)
        }
    }
    @Test fun missingAacTrackCannotBeAccepted() {
        val reader = VideoFileTracks(); val sdk = MediaExtractor.created.single()
        sdk.formats = sdk.formats.take(1)
        val failure = runCatching { reader.use { it.verify("file.mp4", "video/avc") } }.exceptionOrNull()
        assertTrue(failure?.message?.contains("no AAC audio track") == true); assertTrue(sdk.released)
    }
    @Test fun readFailurePreservesTheCauseAndRetainsAnUnreleasedExtractor() {
        MediaExtractor.nextFailures = setOf("source", "release")
        val failure = runCatching { VideoFileTracks().use { it.verify("file.mp4", "video/avc") } }.exceptionOrNull()!!
        assertEquals("Track source rejected", failure.message); assertEquals(1, failure.suppressed.size)
        val sdk = MediaExtractor.created.single(); assertFalse(sdk.released)
        sdk.failures = emptySet(); Looper.getMainLooper().advanceBy(250); assertTrue(sdk.released)
    }
    @Test fun rejectedTimerDoesNotLoseTheExtractorAndAllowsExplicitRetry() {
        val reader = VideoFileTracks(); val sdk = MediaExtractor.created.single().also { it.failures = setOf("release") }
        Handler.rejectDelayed = true; assertTrue(runCatching { reader.close() }.isFailure)
        assertTrue(runCatching { reader.verify("file.mp4", "video/avc") }.isFailure)
        sdk.failures = emptySet(); reader.close(); assertTrue(sdk.released)
    }
}

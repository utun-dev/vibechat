package com.utun.chat.data

import org.junit.Assert.*
import org.junit.Test

class StreamCameraModesTest {
    private fun mode(camera: String, width: Int, height: Int, fps: Int) =
        StreamCaptureMode(camera, width, height, fps, fps, fps >= 120, "codec", 2_000_000)

    @Test fun lowLatencyChoicesAndSavedSettingsUseOnlyWholeFramesOrFourStripes() {
        assertEquals(listOf(0, 1, 4), StreamCaptureLatency.entries.map { it.stripes })
        val camera = mode("main", 640, 480, 30).copy(singleStripeCapable = true, stripeInput = StreamStripeInput.GPU)
        val saved = StreamCaptureSettings(camera = "main", width = 640, height = 480)
        for ((old, expected) in listOf(0 to 0, 1 to 1, 2 to 1, 3 to 1, 4 to 4, 5 to 0, -1 to 0)) {
            val selected = saved.copy(stripes = old).restore(listOf(camera))!!
            assertEquals(expected, selected.stripeCount)
            assertEquals(expected == 1, selected.singleStripe)
            assertEquals(expected == 4, selected.gpuInput)
        }
        val single = camera.copy(stripeInput = null)
        assertEquals(1, saved.copy(stripes = 4).restore(listOf(single))!!.stripeCount)
        assertEquals(0, saved.copy(stripes = 4).restore(listOf(single.copy(singleStripeCapable = false)))!!.stripeCount)
    }

    @Test fun softwareCodecAndLayoutAreRestoredTogether() {
        for (codec in listOf(StreamVideoCodec.VP9, StreamVideoCodec.AV1)) {
            val regular = mode("main", 1280, 720, 30).copy(videoCodec = codec, singleStripeCapable = true)
            val software = regular.copy(regular = false, software = true, singleStripeCapable = false,
                stripeInput = StreamStripeInput.GPU)
            val modes = listOf(regular, software)
            val saved = StreamCaptureSettings(camera = "main", codec = codec.id)
            assertEquals(regular, saved.copy(stripes = 1).restore(modes)!!.mode)
            val restored = saved.copy(stripes = 4).restore(modes)!!
            assertEquals(software, restored.mode)
            assertEquals(4, restored.stripeCount)
            assertTrue(restored.gpuInput)
            assertTrue(restored.mode.codecLabel.contains("CPU"))
            assertEquals(30, restored.mode.operatingRate)
            assertTrue(restored.mode.stripeInterval > 1)
        }
    }

    @Test fun fullRateAndDividedAreSeparateStripeModes() {
        val divided = mode("front", 1280, 720, 120).copy(stripeInput = StreamStripeInput.GPU)
        val full = divided.copy(fullRate120 = true)
        val normal = mode("front", 1280, 720, 60).copy(stripeInput = StreamStripeInput.GPU)
        val modes = listOf(divided, full, normal)
        for (m in modes) {
            assertEquals(m, StreamCameraModes.choose(modes, m))
            assertTrue(StreamCaptureConfig(m, latency = StreamCaptureLatency.FOUR_STRIPES).gpuInput)
        }
        assertEquals(120, full.outputFps)
        assertFalse(full.divideFrames)
        assertEquals(60, divided.outputFps)
        assertFalse(StreamCaptureConfig(normal).gpuInput)
    }

    @Test fun rawRequiresCaptureSupportAndMatchingSensorFormat() {
        val camera = mode("1", 1280, 720, 30)
        assertNull(camera.stripeSource(true, true))
        val gpu = camera.copy(stripeInput = StreamStripeInput.GPU)
        assertEquals(StreamStripeInput.GPU, gpu.stripeSource(false, false))
        assertEquals(StreamStripeInput.RAW, gpu.stripeSource(true, false))
        assertEquals(StreamStripeInput.GPU, gpu.copy(width = 1920, height = 1080).stripeSource(true, true))
        val fixed = gpu.copy(fps = 60, minimumFps = 60)
        assertEquals(StreamStripeInput.GPU, fixed.stripeSource(true, false))
        assertEquals(StreamStripeInput.RAW, fixed.stripeSource(true, true))
        assertEquals(StreamStripeInput.GPU, fixed.copy(minimumFps = 30).stripeSource(true, true))
        assertEquals(StreamStripeInput.GPU, gpu.copy(fps = 120, minimumFps = 120).stripeSource(true, true))
    }

    @Test fun rawCheckboxSurvivesModeChangesAndRestoringSettings() {
        val raw = mode("1", 1280, 720, 60).copy(singleStripeCapable = true, stripeInput = StreamStripeInput.RAW)
        val gpu = mode("2", 1920, 1080, 30).copy(stripeInput = StreamStripeInput.GPU)
        val saved = StreamCaptureSettings(camera = "1", fps = 60, stripes = 4)
        val auto = saved.restore(listOf(raw))!!
        assertTrue(auto.raw60)
        assertFalse(auto.gpuInput)
        assertTrue(auto.withMode(gpu).gpuInput)
        assertTrue(auto.withMode(gpu).withMode(raw).raw60)
        val forced = saved.copy(preferRaw = false).restore(listOf(raw))!!
        assertEquals(auto.copy(preferRaw = false), forced)
        assertTrue(forced.gpuInput)
        assertFalse(forced.raw60)
        assertEquals(forced, forced.withMode(gpu).withMode(raw))
        val whole = forced.withMode(raw, StreamCaptureLatency.WHOLE_FRAME)
        assertTrue(whole.directCamera)
        assertNull(whole.stripeInput)
        assertFalse(whole.copy(preferRaw = true).raw60)
        assertEquals(forced, whole.withMode(raw, StreamCaptureLatency.FOUR_STRIPES))
        assertTrue(StreamCaptureConfig(raw).directCamera)
    }

    @Test fun highSpeedCapturePreservesChoiceButOutputsSixty() {
        val high = mode("front", 1280, 720, 120).copy(singleStripeCapable = true, exposure4msIso = 1200)
        val normal = high.copy(fps = 60, minimumFps = 60, highSpeed = false)
        val standard = StreamCaptureConfig(high, exposure4ms = true)
        assertEquals(120, standard.mode.fps)
        assertEquals(60, standard.mode.outputFps)
        assertFalse(StreamCaptureConfig(high).exposure4ms)
        assertFalse(standard.withMode(normal).exposure4ms)
        assertTrue(standard.copy(latency = StreamCaptureLatency.WHOLE_FRAME).withMode(normal).exposure4ms)
        assertFalse(normal.divideFrames)
        assertEquals(30, streamOutputFps(30))
        assertEquals(240, streamOutputFps(240))
    }

    @Test fun rawCaptureUsesOnlyAdvertisedLayouts() {
        val raw = mode("front", 1280, 720, 30).copy(stripeInput = StreamStripeInput.RAW, exposure4msIso = 1200, singleStripeCapable = true)
        val config = StreamCaptureConfig(raw).withMode(raw, StreamCaptureLatency.FOUR_STRIPES)
        assertEquals(4, config.stripeCount)
        assertTrue(config.withMode(raw.copy(videoCodec = StreamVideoCodec.H265)).exposure4ms)
        assertThrows(IllegalArgumentException::class.java) { config.copy(mode = raw.copy(stripeInput = null)) }
        assertThrows(IllegalArgumentException::class.java) { config.copy(mode = raw.copy(screen = true)) }
        assertThrows(IllegalArgumentException::class.java) { config.copy(fastVideo = true) }
        assertThrows(IllegalArgumentException::class.java) { config.copy(mode = raw.copy(height = 1080)) }
    }

    @Test fun cameraChangePreservesExactMode() {
        val previous = mode("back", 1920, 1080, 120)
        val modes = listOf(mode("front", 1280, 720, 30), mode("front", 1920, 1080, 120))
        assertEquals(modes[1], StreamCameraModes.choose(modes, previous))
    }

    @Test fun cameraChangeUsesLowerRateAtSameResolution() {
        val previous = mode("back", 1920, 1080, 240)
        val modes = listOf(mode("front", 1280, 720, 30), mode("front", 1920, 1080, 30), mode("front", 1920, 1080, 120))
        assertEquals(modes[2], StreamCameraModes.choose(modes, previous))
    }

    @Test fun defaultAndUnsupportedModeUse720p30() {
        val modes = listOf(mode("other", 640, 480, 30), mode("other", 1280, 720, 30), mode("other", 1920, 1080, 120))
        assertEquals(modes[1], StreamCameraModes.choose(modes))
        assertEquals(modes[1], StreamCameraModes.choose(modes, mode("back", 1920, 1080, 30)))
        assertNull(StreamCameraModes.choose(emptyList()))
    }
}

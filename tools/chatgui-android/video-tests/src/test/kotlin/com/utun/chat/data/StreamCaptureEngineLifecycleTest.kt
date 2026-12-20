package com.utun.chat.data

import android.content.Context
import android.graphics.ImageFormat
import android.graphics.SurfaceTexture
import android.hardware.HardwareBuffer
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.view.OrientationEventListener
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import java.nio.ByteBuffer
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.TimeUnit
import org.junit.After
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test

/** Настоящий capture worker/SDK callbacks; камера, MediaCodec, PCM и JNI управляются на границах. */
class StreamCaptureEngineLifecycleTest {
    private val engines = mutableListOf<StreamCaptureEngine>()
    private val targets = mutableListOf<StreamPreviewTarget>()
    private val failures = CopyOnWriteArrayList<String>()
    private val uncaught = CopyOnWriteArrayList<Throwable>()
    private val confirmed = CopyOnWriteArrayList<StreamCaptureConfig>()
    private val manager get() = CameraManager.shared
    private val config = StreamCaptureConfig(StreamCaptureMode())
    @Before fun prepare() {
        CameraManager.shared = CameraManager(); MediaCodec.created.clear(); MediaCodec.nextFailures = emptySet()
        MediaCodec.onInput = {}; HostStreams.reset(); Handler.rejectImmediate = false; Handler.rejectDelayed = false
        OrientationEventListener.created.clear(); OrientationEventListener.failures = emptySet()
        MediaAudioController.failures = emptySet(); MediaAudioController.subscriptions.clear()
    }
    private fun worker(engine: StreamCaptureEngine) = StreamCaptureEngine::class.java.getDeclaredField("thread")
        .apply { isAccessible = true }.get(engine) as HandlerThread
    private fun await(message: String, condition: () -> Boolean) {
        val until = System.nanoTime() + TimeUnit.SECONDS.toNanos(4)
        while (!condition() && System.nanoTime() < until) { Looper.getMainLooper().advanceBy(10); Thread.sleep(2) }
        assertTrue(message, condition())
    }
    private fun engine(audio: Boolean = false, preview: StreamPreview = StreamPreview(), start: Boolean = true, captureConfig: StreamCaptureConfig = config) =
        StreamCaptureEngine(Context(), 77, "07".repeat(32), captureConfig, audio, preview, Any(), { value, _ -> confirmed.add(value) }, { failures.add(it) }).also {
            engines.add(it); worker(it).uncaughtExceptionHandler = Thread.UncaughtExceptionHandler { _, e -> uncaught.add(e) }
            if (start) it.start()
        }
    private fun capture(audio: Boolean = false): StreamCaptureEngine = engine(audio).also {
        await("camera capture configured") { manager.sessions.any { it.repeating } }
    }
    private fun confirm() {
        val codec = MediaCodec.created.last()
        codec.emitFormat(MediaFormat().apply { setByteBuffer("csd-0", ByteBuffer.wrap(byteArrayOf(0, 0, 0, 1, 7, 1, 0, 0, 0, 1, 8, 1))) })
        codec.emitFrame(byteArrayOf(0, 0, 0, 1, 5, 1))
        await("capture KEY acknowledged") { confirmed.isNotEmpty() }
    }
    @After fun release() {
        Handler.rejectImmediate = false; Handler.rejectDelayed = false; OrientationEventListener.failures = emptySet()
        MediaAudioController.failures = emptySet(); MediaAudioController.subscriptions.forEach { it.failures = emptySet() }
        HostStreams.failures = emptySet(); manager.autoClosed = true; manager.failures = emptySet()
        MediaCodec.created.forEach { it.failures = emptySet(); it.inputSurface?.failures = emptySet() }
        manager.opened.forEachIndexed { i, open ->
            open.device.failures = emptySet()
            if (!open.delivered && !open.device.closed) manager.deliverOpened(i)
            if (open.device.closed) manager.deliverClosed(i)
        }
        manager.sessions.forEach { it.failures = emptySet() }
        engines.forEach { engine -> await("capture stop acknowledged") { engine.stop() && !worker(engine).isAlive } }
        targets.forEach { it.release() }; Looper.getMainLooper().advanceBy(30_000); NativeLib.streamStop(77)
        assertTrue("uncaught exceptions=$uncaught", uncaught.isEmpty())
        assertTrue(MediaCodec.created.all { it.released && it.inputSurface?.isValid != true })
        assertTrue(manager.opened.all { it.device.closed }); assertTrue(HostStreams.audioEncoders.isEmpty())
        assertTrue(MediaAudioController.subscriptions.all { it.closed }); assertTrue(OrientationEventListener.created.none { it.enabled })
    }

    @Test fun localPreviewHandsCameraToPublisherBeforeFirstKeyframe() = runBlocking {
        val setup = StreamPreview()
        val ui = setup.attach(SurfaceTexture(20))
        val local = launch { StreamSetupCamera.show(manager, config, setup) }
        withTimeout(3000) { setup.state.first { it.active } }
        assertTrue(HostStreams.ports.isEmpty() && MediaCodec.created.isEmpty() && MediaAudioController.subscriptions.isEmpty())
        local.cancel()
        ui.release()
        assertTrue(StreamSetupCamera.awaitRelease())
        assertTrue(manager.opened.single().device.closed && ui.texture.released)
        val live = StreamPreview()
        targets.add(live.attach(SurfaceTexture(21)))
        engine(audio = true, preview = live)
        await("publisher session after local preview") { manager.opened.size == 2 && manager.sessions.last().repeating && live.state.value.active }
        confirm()
        assertEquals(config, confirmed.single())
        assertTrue(HostStreams.ports.contains(77L) && MediaAudioController.subscriptions.size == 1)
        assertTrue(failures.isEmpty())
    }

    @Test fun highSpeedUsesOneCameraTargetAndSixtyFpsEncoder() {
        val mode = config.mode.copy(fps = 120, minimumFps = 120, highSpeed = true,
            singleStripeCapable = true, exposure4msIso = 1200, supportsCbr = true)
        val selected = StreamCaptureConfig(mode, latency = StreamCaptureLatency.WHOLE_FRAME, exposure4ms = true)
        val preview = StreamPreview()
        engine(audio = true, preview = preview, captureConfig = selected)
        await("high speed capture configured") { manager.sessions.singleOrNull()?.repeating == true }
        val session = manager.sessions.single()
        assertTrue(session is android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession)
        assertEquals(60, MediaCodec.created.single().frameRate)
        assertEquals(android.media.MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR, MediaCodec.created.single().bitrateMode)
        assertEquals(120, selected.mode.fps)
        assertEquals("120 → 60", selected.mode.fpsLabel)
        val target = preview.attach(SurfaceTexture(1)).also { targets.add(it) }
        await("high speed preview attached") { preview.state.value.active }
        preview.detach(target)
        await("high speed preview detached") { !preview.state.value.active }
        assertSame(session, manager.sessions.single())
        assertFalse(MediaAudioController.subscriptions.single().closed)
        assertTrue(failures.isEmpty())
    }

    @Test fun normalSixtyFpsDoesNotDivideFrames() {
        val mode = config.mode.copy(fps = 60, minimumFps = 60)
        engine(captureConfig = StreamCaptureConfig(mode))
        await("regular 60 fps capture configured") { manager.sessions.singleOrNull()?.repeating == true }
        assertEquals(60, MediaCodec.created.single().frameRate)
        assertNull(MediaCodec.created.single().bitrateMode)
        assertFalse(mode.divideFrames)
        assertEquals("60", mode.fpsLabel)
        assertFalse(manager.sessions.single() is android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession)
        confirm()
        assertEquals(mode, confirmed.single().mode)
    }

    private val raw = StreamCaptureConfig(StreamCaptureMode(width = 1280, height = 720, videoCodec = StreamVideoCodec.VP9,
        stripeInput = StreamStripeInput.RAW), latency = StreamCaptureLatency.FOUR_STRIPES)

    private fun sendFour(key: Boolean = true) {
        val pts = System.nanoTime() / 1000
        val previous = HostStreams.parts.size
        checkNotNull(manager.sessions.last().targets.first().rendered)(pts)
        val codecs = MediaCodec.created.takeLast(4)
        for (index in (if (key) listOf(3, 0, 2, 1) else listOf(0, 1, 2, 3))) {
            codecs[index].emitFrame(byteArrayOf(1), pts, flags = if (key) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0, direct = !key)
        }
        await("all four stripes delivered") { HostStreams.parts.size == previous + 4 }
    }

    @Test fun rawNeedsBothSensorImportAndEveryEncoderBufferSize() {
        val camera = CameraCharacteristics()
        val previous = HardwareBuffer.supported
        try {
            HardwareBuffer.supported = { _, _, _, _ -> false }
            assertTrue(camera.streamRawSizes("1").isEmpty())
            HardwareBuffer.supported = { _, height, _, _ -> height != 192 }
            assertTrue(camera.streamRawSizes("1").isEmpty())
            HardwareBuffer.supported = { _, _, _, _ -> throw IllegalArgumentException("RAW16 not recognized") }
            assertTrue(camera.streamRawSizes("1").isEmpty())
            val heights = mutableSetOf<Int>()
            HardwareBuffer.supported = { w, h, format, usage ->
                if (format == ImageFormat.RAW_SENSOR) {
                    assertEquals(3280, w)
                    assertEquals(HardwareBuffer.USAGE_CPU_READ_OFTEN or HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE, usage)
                } else {
                    assertEquals(HardwareBuffer.YCBCR_420_888, format)
                    assertEquals(1280, w)
                    assertEquals(HardwareBuffer.USAGE_GPU_COLOR_OUTPUT or HardwareBuffer.USAGE_VIDEO_ENCODE, usage)
                    heights.add(h)
                }
                true
            }
            assertEquals(listOf(android.util.Size(3280, 2464)), camera.streamRawSizes("1"))
            assertEquals(setOf(176, 192), heights)
        } finally { HardwareBuffer.supported = previous }
    }

    @Test fun wholeFrameKeepsTheDeclaredOmxLevel() = checkOmxLevel(StreamCaptureLatency.WHOLE_FRAME)

    @Test fun fourStripesKeepTheDeclaredOmxLevel() = checkOmxLevel(StreamCaptureLatency.FOUR_STRIPES)

    private fun checkOmxLevel(latency: StreamCaptureLatency) {
        val mode = config.mode.copy(singleStripeCapable = true, stripeInput = StreamStripeInput.GPU, encoderLevel = 512)
        engine(captureConfig = StreamCaptureConfig(mode, latency = latency))
        await("$latency encoders started") { manager.sessions.singleOrNull()?.repeating == true }
        assertEquals(latency.stripes, MediaCodec.created.size)
        for (codec in MediaCodec.created) {
            val format = checkNotNull(codec.configuredFormat)
            assertEquals(mode.encoderProfile, format.getInteger(MediaFormat.KEY_PROFILE))
            assertEquals(mode.encoderLevel, format.getInteger(MediaFormat.KEY_LEVEL))
        }
        assertTrue(failures.toString(), failures.isEmpty())
    }

    @Test fun liveRawToGpuSwitchReplacesFourEncodersAndKeepsAudio() {
        val preview = StreamPreview()
        val engine = engine(audio = true, preview = preview, captureConfig = raw)
        await("RAW camera configured") { manager.sessions.singleOrNull()?.repeating == true }
        val mic = MediaAudioController.subscriptions.single()
        assertEquals(2, manager.sessions.single().targets.size)
        assertEquals(4, MediaCodec.created.size)
        sendFour()
        await("RAW key confirmed") { confirmed.size == 1 }
        assertEquals(raw, confirmed.single())
        engine.change(raw.copy(preferRaw = false))
        await("GPU camera configured") { manager.sessions.size == 2 && manager.sessions.last().repeating }
        assertTrue(manager.sessions.first().closed)
        assertEquals(1, manager.sessions.last().targets.size)
        assertTrue(preview.state.value.format!!.sensorBuffer)
        assertEquals(8, MediaCodec.created.size)
        assertTrue(MediaCodec.created.take(4).all { it.released })
        sendFour()
        assertEquals((1L..2L).flatMap { rev -> (0..3).map { HostStreams.Part(rev, 1280, 720, 4, it, true) } }, HostStreams.parts)
        assertSame(mic, MediaAudioController.subscriptions.single())
        assertFalse(mic.closed)
        assertTrue(failures.toString(), failures.isEmpty())
        assertEquals(listOf(true), HostStreams.audioEncoders.values.toList())
        assertTrue(mic.lowLatency)
    }

    @Test fun failedGpuSessionRestoresRawAndKeepsAudio() {
        val engine = engine(audio = true, captureConfig = raw)
        await("initial RAW session started") { manager.sessions.singleOrNull()?.repeating == true }
        val mic = MediaAudioController.subscriptions.single()
        sendFour()
        await("initial RAW confirmed") { confirmed.size == 1 }
        manager.sessionFailures.add(setOf("configure"))
        engine.change(raw.copy(preferRaw = false))
        await("RAW restored after GPU rejection") { manager.sessions.size == 3 && manager.sessions.last().repeating }
        assertTrue(manager.sessions.take(2).all { it.closed })
        assertEquals(2, manager.sessions.last().targets.size)
        assertTrue(MediaCodec.created.take(8).all { it.released })
        sendFour()
        await("restored RAW confirmed") { confirmed.size == 2 }
        assertEquals(listOf(raw, raw), confirmed)
        assertSame(mic, MediaAudioController.subscriptions.single())
        assertFalse(mic.closed)
        assertTrue(failures.toString(), failures.isEmpty())
    }

    @Test fun gpuKeyAndDirectDeltasUseTheSameFullHdGeometry() {
        val mode = raw.mode.copy(width = 1920, height = 1080, stripeInput = StreamStripeInput.GPU)
        engine(captureConfig = raw.withMode(mode))
        await("GPU camera configured") { manager.sessions.singleOrNull()?.repeating == true }
        val heights = listOf(272, 272, 272, 264)
        assertEquals(heights, MediaCodec.created.map { it.configuredFormat!!.getInteger(MediaFormat.KEY_HEIGHT) })
        assertTrue(MediaCodec.created.all { it.configuredFormat!!.getInteger(MediaFormat.KEY_WIDTH) == 1920 })
        assertEquals(heights.map { mode.bitrate * it / 1080 }, MediaCodec.created.map { it.bitrate })
        sendFour()
        sendFour(key = false)
        assertEquals(4, HostStreams.deltas.size)
        assertEquals(listOf(true, false).flatMap { key -> (0..3).map { HostStreams.Part(1, 1920, 1080, 4, it, key) } }, HostStreams.parts)
        assertTrue(failures.toString(), failures.isEmpty())
    }

    @Test fun singleStripeKeepsCameraAndAudioRunningWhenPreviewChanges() {
        val cameraMode = config.mode.copy(singleStripeCapable = true, exposure4msIso = 1200)
        val selected = StreamCaptureConfig(cameraMode, latency = StreamCaptureLatency.WHOLE_FRAME, exposure4ms = true)
        val preview = StreamPreview()
        engine(audio = true, preview = preview, captureConfig = selected)
        await("encoder and permanent preview started") { manager.sessions.singleOrNull()?.repeating == true }
        confirm()
        val session = manager.sessions.single()
        val microphone = MediaAudioController.subscriptions.single()
        val first = preview.attach(SurfaceTexture(1)).also { targets.add(it) }
        await("preview attached") { preview.state.value.active }
        preview.detach(first)
        await("preview detached") { !preview.state.value.active }
        val second = preview.attach(SurfaceTexture(2)).also { targets.add(it) }
        await("new preview attached") { preview.state.value.active }
        preview.detach(second)
        assertSame(session, manager.sessions.single())
        assertSame(microphone, MediaAudioController.subscriptions.single())
        assertFalse(microphone.closed)
        assertEquals(selected, confirmed.single())
        assertFalse(selected.withMode(cameraMode.copy(exposure4msIso = null)).exposure4ms)
        assertTrue(failures.isEmpty())
    }

    @Test fun switchCameraToScreenAndBackPreservesPublisherAndMicrophone() {
        val engine = capture(audio = true)
        confirm()
        val subscription = MediaAudioController.subscriptions.single()
        val projection = ScreenProjection()
        engine.projection = projection
        val screen = config.copy(mode = config.mode.copy(screen = true, camera = ""))
        engine.change(screen)
        await("projection attached") { projection.surface != null }
        confirmed.clear(); confirm()
        assertEquals(screen, confirmed.last())
        engine.change(config)
        await("camera resumed") { manager.sessions.count { it.repeating } >= 1 && manager.opened.size == 2 && MediaCodec.created.last().started }
        confirmed.clear(); confirm()
        assertNull(projection.surface)
        assertSame(subscription, MediaAudioController.subscriptions.single())
        assertFalse(subscription.closed)
        assertEquals(config, confirmed.last())
        assertTrue(failures.isEmpty())
    }

    @Test fun passiveOwnerStopsWithoutStartingWorkersOrNativeResources() {
        val engine = engine(start = false); assertTrue(engine.stop()); assertTrue(HostStreams.ports.isEmpty())
        assertTrue(MediaCodec.created.isEmpty())
    }
    @Test fun sourceRateChangesEncoderWithoutChangingAutoAndManualBitrateRemainsFixed() {
        val engine = capture(); confirm()
        val codec = MediaCodec.created.single(); assertEquals(1_000_000, codec.bitrate)
        HostStreams.videoRateTarget = 800_000; codec.emitFrame(byteArrayOf(0, 0, 0, 1, 5, 1))
        await("automatic target applied") { codec.bitrate == 800_000 }
        assertEquals(config, confirmed.last()); assertEquals(1, MediaCodec.created.size)
        val manual = config.copy(videoBitrate = 900_000); engine.change(manual)
        await("manual bitrate applied") { codec.bitrate == 900_000 && confirmed.last() == manual }
        HostStreams.videoRateTarget = 640_000; codec.emitFrame(byteArrayOf(0, 0, 0, 1, 5, 1))
        Thread.sleep(30); assertEquals(900_000, codec.bitrate); assertTrue(failures.isEmpty())
    }
    @Test fun unsupportedLiveBitrateReplacesEncoderAtTheRecommendedTarget() {
        capture(); confirm()
        val old = MediaCodec.created.single(); old.failures = setOf("parameters")
        HostStreams.videoRateTarget = 800_000; old.emitFrame(byteArrayOf(0, 0, 0, 1, 5, 1))
        await("replacement encoder configured") { MediaCodec.created.size == 2 && MediaCodec.created.last().started }
        assertTrue(old.released); assertEquals(800_000, MediaCodec.created.last().bitrate)
        assertEquals(config, confirmed.last()); assertTrue(failures.isEmpty())
    }
    @Test fun cameraCloseTimeoutCannotReleaseTheEncoderOrInputSurfaceWithoutAck() {
        val engine = capture(); manager.autoClosed = false; assertFalse(engine.stop())
        await("camera close requested") { manager.opened.single().device.closed }
        Thread.sleep(3200)
        val codec = MediaCodec.created.single(); assertFalse(engine.stop()); assertFalse(codec.released); assertTrue(codec.inputSurface!!.isValid)
        manager.deliverClosed(0); await("late camera ACK releases resources") { engine.stop() }
    }
    @Test fun failedCameraCloseRetainsTheDeviceUntilRetry() {
        val engine = capture(); val device = manager.opened.single().device; device.failures = setOf("close")
        engine.stop(); await("close attempted") { device.closeCalls > 0 }; assertFalse(engine.stop()); assertFalse(device.closed)
        device.failures = emptySet(); await("device retry acknowledged") { engine.stop() }
    }
    @Test fun failedEncoderReleaseProtectsTheInputSurfaceAndDoesNotSkipCameraOrSensor() {
        val engine = capture(); val codec = MediaCodec.created.single(); codec.failures = setOf("release")
        engine.stop(); await("camera closes") { manager.opened.single().device.closed }
        assertFalse(engine.stop()); assertTrue(codec.inputSurface!!.isValid); assertTrue(OrientationEventListener.created.none { it.enabled })
        codec.failures = emptySet(); await("encoder close retried") { engine.stop() }
    }
    @Test fun inputSurfaceReleaseFailureAfterEffectRequiresAnAcknowledgedRetry() {
        val engine = capture(); val codec = MediaCodec.created.single(); val surface = codec.inputSurface!!
        surface.failures = setOf("release after"); engine.stop(); await("encoder releases") { codec.released }
        assertFalse(engine.stop()); assertFalse(surface.isValid)
        surface.failures = emptySet(); await("Surface close retry") { engine.stop() }
    }
    @Test fun partialEncoderStartupRetainsItsCodecEvenBeforeCreatingAnInputSurface() {
        MediaCodec.nextFailures = setOf("callback after", "release")
        val engine = engine(); await("setup failure reported") { failures.isNotEmpty() }
        assertFalse(engine.stop()); assertFalse(MediaCodec.created.single().released)
        MediaCodec.created.single().failures = emptySet(); await("partial codec cleanup completes") { engine.stop() }
    }
    @Test fun pendingCameraOpenAndErrorCallbackRemainOwnedAfterStop() {
        manager.autoOpened = false
        val engine = engine(); await("open requested") { manager.opened.isNotEmpty() }; assertFalse(engine.stop())
        manager.deliverOpened(0); await("late opened device cleaned up") { engine.stop() }; assertTrue(manager.sessions.isEmpty())
    }
    @Test fun synchronousOpenFailureWithQueuedOnErrorDoesNotLoseTheCamera() {
        manager.failures = setOf("open after")
        val engine = engine(); await("open failure reported") { failures.isNotEmpty() }
        await("error callback device released") { engine.stop() }; assertTrue(manager.opened.single().device.closed)
    }
    @Test fun previewConfigurationFailureFallsBackAndReleasesTheFailedSession() {
        manager.sessionFailures.add(setOf("configure")); val preview = StreamPreview()
        val target = preview.attach(SurfaceTexture(1)).also { targets.add(it) }; val engine = engine(preview = preview)
        await("preview fallback capture starts") { manager.sessions.size == 2 && manager.sessions.last().repeating }
        assertTrue(failures.isEmpty()); await("fallback cleanup") { engine.stop() }; assertTrue(target.surface.isValid)
    }
    @Test fun slowFirstOpusEncodeDoesNotSendOldMicrophoneQueue() = checkFirstPacket(config)
    @Test fun slowFirstLc3EncodeDoesNotSendOldMicrophoneQueue() = checkFirstPacket(
        StreamCaptureConfig(config.mode.copy(singleStripeCapable = true), latency = StreamCaptureLatency.WHOLE_FRAME)
    )
    private fun checkFirstPacket(selected: StreamCaptureConfig) {
        engine(audio = true, captureConfig = selected)
        await("camera capture configured") { manager.sessions.any { it.repeating } }
        confirm()
        await("audio encoder selected") { HostStreams.audioEncoders.values.singleOrNull() == (selected.stripeCount > 0) }
        val handle = HostStreams.audioEncoders.keys.single()
        val input = MediaAudioController.subscriptions.single()
        assertEquals(selected.stripeCount > 0, input.lowLatency)
        val block = if (input.lowLatency) 480 else 960
        val periodUs = block * 1_000_000L / 48000
        val fresh = (160000 / periodUs).toInt()
        val start = System.nanoTime()
        fun enqueue(index: Int) {
            val pcm = ShortArray(2 * block) { index.toShort() }
            input.queue.add(MicrophoneCapture.Frame(pcm, start + index * periodUs * 1000, index * block.toLong()))
        }
        // Пока кодируется первый пакет, пришли ещё 160 мс. Последующие пакеты уже идут в эфир.
        HostStreams.onAudioEncode = {
            HostStreams.onAudioEncode = {}
            Thread.sleep(180)
            for (index in 1..fresh) enqueue(index)
        }
        enqueue(0)
        await("first microphone packet") { HostStreams.audioPackets.isNotEmpty() }
        assertEquals(fresh, HostStreams.audioPackets.first().second.toInt())
        assertEquals(handle, HostStreams.audioEncoders.keys.single()) // Не запускаем новую загрузку модели после отставания.
        val firstPts = HostStreams.audioPackets.first().first
        for (index in fresh+1..fresh+4) enqueue(index)
        await("steady microphone packets") { HostStreams.audioPackets.size >= 5 }
        assertEquals((fresh..fresh+4).map { firstPts + (it - fresh) * periodUs to it.toByte() }, HostStreams.audioPackets.toList())
        assertTrue(failures.isEmpty())
    }

    @Test fun delayedDeviceDoesNotSendTwoHundredMsOfSilenceBeforeTheFirstRealLc3Block() {
        val selected = StreamCaptureConfig(config.mode.copy(singleStripeCapable = true), latency = StreamCaptureLatency.WHOLE_FRAME)
        engine(audio = true, captureConfig = selected)
        await("camera capture configured") { manager.sessions.any { it.repeating } }
        confirm()
        val queue = MediaAudioController.subscriptions.single().queue
        val start = System.nanoTime()
        Thread.sleep(220)
        queue.add(MicrophoneCapture.Frame(ShortArray(960), start, 0, hasCapture = false))
        await("current silence") { HostStreams.audioPackets.isNotEmpty() }
        val firstPts = HostStreams.audioPackets.single().first
        assertTrue("stale startup silence ptsUs=$firstPts", firstPts >= 190000L)
        queue.add(MicrophoneCapture.Frame(ShortArray(960) { 5 }, start + 10_000_000L, 480))
        await("overlapping hardware frame consumed") { queue.isEmpty() }
        val real = System.nanoTime()
        queue.add(MicrophoneCapture.Frame(ShortArray(960), real, 12000))
        await("hardware silence") { HostStreams.audioPackets.size >= 2 }
        queue.add(MicrophoneCapture.Frame(ShortArray(960) { 7 }, real + 10_000_000L, 12480))
        await("first sound") { HostStreams.audioPackets.size >= 3 }
        assertEquals(listOf(0, 0, 7), HostStreams.audioPackets.map { it.second.toInt() })
        assertEquals(10000L, HostStreams.audioPackets[2].first - HostStreams.audioPackets[1].first)
        assertTrue(failures.isEmpty())
    }

    @Test fun mutingDuringLc3EncodingDoesNotAdmitThePendingVoicePacket() {
        val selected = StreamCaptureConfig(config.mode.copy(singleStripeCapable = true), latency = StreamCaptureLatency.WHOLE_FRAME)
        val engine = engine(audio = true, captureConfig = selected)
        await("camera capture configured") { manager.sessions.any { it.repeating } }
        confirm()
        val queue = MediaAudioController.subscriptions.single().queue
        val start = System.nanoTime()
        queue.add(MicrophoneCapture.Frame(ShortArray(960) { 9 }, start, 0))
        await("audio running") { HostStreams.audioPackets.isNotEmpty() }
        HostStreams.onAudioEncode = {
            HostStreams.onAudioEncode = {}
            check(engine.setAudioEnabled(false))
        }
        queue.add(MicrophoneCapture.Frame(ShortArray(960) { 12 }, start + 10_000_000L, 480))
        queue.add(MicrophoneCapture.Frame(ShortArray(960) { 27 }, start + 20_000_000L, 960))
        await("muted audio") { HostStreams.audioPackets.last().second.toInt() == 0 }
        assertEquals(listOf(9, 0), HostStreams.audioPackets.map { it.second.toInt() })
        assertTrue(failures.isEmpty())
    }

    @Test fun microphoneCloseFailureDoesNotPreventCameraAndOpusCleanup() {
        val engine = capture(audio = true); val subscription = MediaAudioController.subscriptions.single()
        subscription.failures = setOf("close"); engine.stop()
        await("independent camera and DSP cleanup") { manager.opened.single().device.closed && HostStreams.audioEncoders.isEmpty() }
        assertFalse(engine.stop()); subscription.failures = emptySet(); await("subscription close retry") { engine.stop() }
    }
    @Test fun opusReleaseFailureKeepsItsWorkerAndCaptureCompletionOwned() {
        val engine = capture(audio = true); await("Opus allocated") { HostStreams.audioEncoders.isNotEmpty() }
        HostStreams.failures = setOf("audio encoder close"); engine.stop()
        await("camera closes independently") { manager.opened.single().device.closed }
        assertFalse(engine.stop()); assertTrue(HostStreams.audioEncoders.isNotEmpty())
        HostStreams.failures = emptySet(); await("Opus retry permits final stop") { engine.stop() }
    }
    @Test fun onlyWholeDeltasUseBorrowedEncoderSlots() {
        capture()
        confirm()
        val codec = MediaCodec.created.single()
        val pts = System.nanoTime() / 1000
        val delta = byteArrayOf(0, 0, 0, 1, 1, 9)
        codec.emitFrame(delta, pts, 0, direct = true)
        codec.emitFrame(delta.copyOfRange(0, 3), pts + 33333, MediaCodec.BUFFER_FLAG_PARTIAL_FRAME, direct = true)
        codec.emitFrame(delta.copyOfRange(3, 6), pts + 33333, 0, direct = true)
        codec.emitFrame(byteArrayOf(0, 0, 0, 1, 5, 1), pts + 66666, direct = true)
        await("whole, partial and KEY delivered") { HostStreams.frames.size == 4 }
        assertArrayEquals(delta, HostStreams.deltas.single())
        assertEquals(listOf(true, false, false, true), HostStreams.frames.map { it.third })
        assertTrue(failures.isEmpty())
    }

    @Test fun softwareStripeRejectsGrowingDelayBeforeConfirmingMode() {
        val mode = config.mode.copy(singleStripeCapable = true, videoCodec = StreamVideoCodec.AV1, software = true)
        engine(captureConfig = StreamCaptureConfig(mode, latency = StreamCaptureLatency.WHOLE_FRAME))
        await("CPU capture configured") { manager.sessions.singleOrNull()?.repeating == true }
        val codec = MediaCodec.created.single()
        val pts = System.nanoTime() / 1000
        codec.emitFrame(byteArrayOf(1), pts)
        await("initial CPU key") { HostStreams.frames.size == 1 }
        Thread.sleep(180)
        codec.emitFrame(byteArrayOf(2), pts + 33333, flags = 0)
        await("late delta delivered") { HostStreams.frames.size == 2 }
        Thread.sleep(550)
        codec.emitFrame(byteArrayOf(3), pts + 66666, flags = 0)
        await("sustained delay reported") { failures.any { "backlog=" in it } }
        assertTrue(confirmed.isEmpty())
    }

    @Test fun stripeRotationWaitsForKeyAndPreservesAudioAndSession() {
        val mode = config.mode.copy(singleStripeCapable = true, videoCodec = StreamVideoCodec.VP9)
        val selected = StreamCaptureConfig(mode, latency = StreamCaptureLatency.WHOLE_FRAME)
        val engine = engine(audio = true, captureConfig = selected)
        await("Camera2 capture configured") { manager.sessions.singleOrNull()?.repeating == true }
        val session = manager.sessions.single()
        val codec = MediaCodec.created.single()
        val mic = MediaAudioController.subscriptions.single()
        codec.emitFrame(byteArrayOf(1))
        await("initial striped KEY") { confirmed.size == 1 }
        engine.change(selected.copy(orientation = StreamOrientation.RIGHT))
        await("turn applied") { confirmed.size == 2 }
        assertEquals(1, codec.syncRequests)
        codec.emitFrame(byteArrayOf(2), flags = 0)
        codec.emitFrame(byteArrayOf(3))
        await("three frames delivered") { HostStreams.frames.size == 3 }
        assertEquals(1, codec.syncRequests)
        assertEquals(listOf(Triple(1L, 0, true), Triple(1L, 0, false), Triple(1L, 270, true)), HostStreams.frames)
        assertSame(session, manager.sessions.single())
        assertSame(codec, MediaCodec.created.single())
        assertSame(mic, MediaAudioController.subscriptions.single())
        assertFalse(mic.closed || codec.released)
    }

    @Test fun autoAndManualTurnsReachNextDeltaWithoutRestartingCapture() {
        val engine = capture(audio = true); confirm()
        val codec = MediaCodec.created.single()
        val mic = MediaAudioController.subscriptions.single()
        OrientationEventListener.created.single().onOrientationChanged(90)
        codec.emitFrame(byteArrayOf(0, 0, 0, 1, 1, 1), flags = 0)
        await("automatic turn published") { HostStreams.frames.size == 2 }
        val manual = config.copy(orientation = StreamOrientation.RIGHT)
        engine.change(manual)
        await("manual orientation applied") { confirmed.last() == manual }
        codec.emitFrame(byteArrayOf(0, 0, 0, 1, 1, 2), flags = 0)
        await("manual turn published") { HostStreams.frames.size == 3 }
        assertEquals(listOf(Triple(1L, 0, true), Triple(1L, 90, false), Triple(1L, 270, false)), HostStreams.frames)
        assertSame(codec, MediaCodec.created.single())
        assertSame(mic, MediaAudioController.subscriptions.single())
        assertFalse(mic.closed || manager.opened.single().device.closed || codec.released)
    }

    @Test fun stopCancelsAPendingModeSwitchUntilTheOldCameraAcknowledgesClosure() {
        val engine = capture(); confirm(); manager.autoClosed = false
        engine.change(config.withMode(config.mode.copy(camera = "1")))
        await("switch waits for camera closure") { manager.opened.single().device.closed }
        assertFalse(engine.stop()); manager.deliverClosed(0); await("cancelled switch cleanup") { engine.stop() }
        assertEquals(1, MediaCodec.created.size); assertEquals(1, manager.opened.size)
    }
    @Test fun rejectedCleanupPostCannotAcknowledgeALiveCapture() {
        val engine = capture(); Handler.rejectImmediate = true
        assertThrows(IllegalStateException::class.java) { engine.stop() }
        assertFalse(manager.opened.single().device.closed)
        Handler.rejectImmediate = false; await("explicit cleanup retry") { engine.stop() }
    }

    @Test fun rejectedStartupPostLeavesAnOwnedPassiveEngineForStop() {
        val engine = engine(start = false); Handler.rejectImmediate = true
        assertThrows(IllegalStateException::class.java) { engine.start() }
        assertTrue(MediaCodec.created.isEmpty()); assertTrue(HostStreams.ports.isEmpty())
        Handler.rejectImmediate = false; await("partial startup cleanup") { engine.stop() }
    }
    @Test fun synchronousSessionSubmissionFailureRetainsPreviewUntilDeviceClosure() {
        manager.nextDeviceFailures = setOf("session"); manager.autoClosed = false
        val preview = StreamPreview(); val target = preview.attach(SurfaceTexture(3)).also { targets.add(it) }
        val engine = engine(preview = preview); await("failed session closes device") { manager.opened.singleOrNull()?.device?.closed == true }
        preview.detach(target); target.release(); assertTrue(target.surface.isValid); assertFalse(engine.stop())
        manager.deliverClosed(0); await("device ACK releases preview") { engine.stop() }; assertFalse(target.surface.isValid)
    }
    @Test fun closedDeviceCallbacksCannotDisturbTheReplacementCamera() {
        val engine = capture(); confirm(); val old = manager.opened.single()
        engine.change(config.withMode(config.mode.copy(camera = "1")))
        await("replacement camera captures") { manager.opened.size == 2 && manager.sessions.last().repeating }
        val replayed = java.util.concurrent.atomic.AtomicBoolean()
        old.handler.post { old.callback.onOpened(old.device); old.callback.onError(old.device, 1); old.callback.onClosed(old.device); replayed.set(true) }
        await("old callbacks processed") { replayed.get() }
        assertTrue(failures.isEmpty()); assertFalse(manager.opened.last().device.closed); assertTrue(manager.sessions.last().repeating)
    }
}

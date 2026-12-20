package com.utun.chat.data

import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession
import android.hardware.camera2.CaptureRequest
import android.util.Range
import android.media.MediaCodec
import android.os.Looper
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.async
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test

/** Настоящие coroutine, поток камеры и ссылки TextureView. Задержки onOpened/onClosed задаёт тестовая Camera2. */
class StreamSetupCameraTest {
    private val manager = CameraManager()
    private val preview = StreamPreview()
    private val config = StreamCaptureConfig(StreamCaptureMode())

    @Before fun prepare() {
        Looper.getMainLooper()
        HostStreams.reset()
        MediaCodec.created.clear()
        MediaAudioController.subscriptions.clear()
    }

    private suspend fun await(ready: () -> Boolean) = withTimeout(3000) { while (!ready()) delay(2) }

    private val raw60 = config.copy(mode = config.mode.copy(camera = "1", width = 1280, height = 720,
        fps = 60, minimumFps = 60, stripeInput = StreamStripeInput.RAW), latency = StreamCaptureLatency.FOUR_STRIPES)

    @Test fun disablingRawUsesTextureViewOnTheSameCamera() = runBlocking {
        val ui = preview.attach(SurfaceTexture(7))
        val job = launch { StreamSetupCamera.show(manager, raw60.copy(preferRaw = false), preview) }
        await { preview.state.value.active }
        assertFalse(preview.state.value.format!!.rolling)
        assertTrue(manager.sessions.single().repeating)
        assertTrue(MediaCodec.created.isEmpty())
        job.cancelAndJoin()
        ui.release()
        assertTrue(StreamSetupCamera.awaitRelease())
        assertTrue(manager.opened.single().device.closed)
    }

    @Test fun raw60SetupWaitsForSurfaceViewAndReleasesCameraWithoutEncoder() = runBlocking {
        val old = preview.attach(SurfaceTexture(6))
        val job = launch(start = CoroutineStart.UNDISPATCHED) { StreamSetupCamera.show(manager, raw60, preview) }
        val format = checkNotNull(preview.state.value.format)
        assertTrue(format.rolling)
        assertTrue(manager.opened.isEmpty())
        val window = RawPreviewWindow(android.view.Surface(), format, 0)
        val current = preview.attach(window)
        preview.detach(old)
        old.release()
        await { preview.state.value.active }
        assertTrue(manager.sessions.single().repeating)
        assertTrue(MediaCodec.created.isEmpty() && MediaAudioController.subscriptions.isEmpty() && HostStreams.ports.isEmpty())
        window.gate.revoke()
        preview.detach(current)
        current.release()
        job.cancelAndJoin()
        assertTrue(StreamSetupCamera.awaitRelease())
        assertTrue(manager.opened.single().device.closed)
        assertEquals(0, window.surface.releaseCalls)
        window.surface.release()
    }

    @Test fun visibilityControlsOnlyCameraEvenForHighSpeed() = runBlocking {
        val selected = config.copy(mode = config.mode.copy(highSpeed = true, fps = 120, minimumFps = 120, exposure4msIso = 1200), exposure4ms = true)
        val ui = preview.attach(SurfaceTexture(1))
        val job = launch { StreamSetupCamera.show(manager, selected, preview) }
        await { preview.state.value.active }
        assertTrue(preview.state.value.format!!.sensorBuffer)
        val session = manager.sessions.single() as CameraConstrainedHighSpeedCaptureSession
        val values = checkNotNull(session.burstRequest).values
        assertEquals(Range(120, 120), values[CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE])
        assertEquals(8_333_333L, values[CaptureRequest.SENSOR_FRAME_DURATION])
        assertTrue(manager.sessions.single().repeating)
        assertTrue(HostStreams.ports.isEmpty() && MediaCodec.created.isEmpty() && MediaAudioController.subscriptions.isEmpty())
        preview.setVisible(false)
        assertTrue(StreamSetupCamera.awaitRelease())
        assertTrue(manager.opened.single().device.closed)
        assertFalse(ui.texture.released)
        preview.setVisible(true)
        await { manager.opened.size == 2 && preview.state.value.active }
        job.cancelAndJoin()
        ui.release()
        assertTrue(ui.texture.released && manager.opened.all { it.device.closed })
    }

    @Test fun startDuringOpenWaitsForDeviceAndKeepsTextureUntilClosed() = runBlocking {
        manager.autoOpened = false
        manager.autoClosed = false
        val ui = preview.attach(SurfaceTexture(2))
        val job = launch { StreamSetupCamera.show(manager, config, preview) }
        await { manager.opened.isNotEmpty() }
        job.cancel()
        ui.release()
        val start = async(start = CoroutineStart.UNDISPATCHED) { StreamSetupCamera.awaitRelease() }
        assertFalse(start.isCompleted)
        manager.deliverOpened(0)
        await { manager.opened.single().device.closed }
        assertTrue(manager.sessions.isEmpty())
        assertFalse(ui.texture.released || start.isCompleted)
        manager.deliverClosed(0)
        assertTrue(start.await())
        job.join()
        assertTrue(ui.texture.released)
    }

    @Test fun switchLensCannotOpenBeforePreviousClose() = runBlocking {
        manager.autoClosed = false
        val first = preview.attach(SurfaceTexture(3))
        val old = launch { StreamSetupCamera.show(manager, config, preview) }
        await { preview.state.value.active }
        old.cancel()
        val next = StreamPreview()
        val second = next.attach(SurfaceTexture(4))
        val front = config.copy(mode = config.mode.copy(camera = "1"))
        val replacement = launch(start = CoroutineStart.UNDISPATCHED) { StreamSetupCamera.show(manager, front, next) }
        await { manager.opened.first().device.closed }
        assertEquals(1, manager.opened.size)
        manager.autoClosed = true
        manager.deliverClosed(0)
        await { next.state.value.active }
        assertEquals("1", manager.opened.last().device.id)
        replacement.cancelAndJoin()
        first.release()
        second.release()
        assertTrue(first.texture.released && second.texture.released)
    }

    @Test fun failedOpenWithQueuedDeviceAndRejectedSessionBothAllowRetry() = runBlocking {
        manager.failures = setOf("open after")
        val ui = preview.attach(SurfaceTexture(5))
        val job = launch { StreamSetupCamera.show(manager, config, preview) }
        await { preview.state.value.failed }
        assertTrue(StreamSetupCamera.awaitRelease())
        assertTrue(manager.opened.single().device.closed)
        manager.failures = emptySet()
        manager.nextSessionFailures = setOf("configure")
        preview.setVisible(false)
        preview.setVisible(true)
        await { manager.sessions.isNotEmpty() && preview.state.value.failed }
        assertTrue(StreamSetupCamera.awaitRelease())
        manager.nextSessionFailures = emptySet()
        preview.setVisible(false)
        preview.setVisible(true)
        await { preview.state.value.active }
        job.cancelAndJoin()
        ui.release()
        assertTrue(ui.texture.released && manager.opened.all { it.device.closed })
    }
}

package com.utun.chat.data

import android.os.Handler
import android.view.Surface
import java.util.concurrent.ConcurrentLinkedQueue

internal class StreamViewerWindow {
    @Volatile var blocked = false
    @Volatile var rotation = -1
    @Volatile var holdTextures = false
    val callbacks = ConcurrentLinkedQueue<() -> Unit>()
    var wake: (() -> Unit)? = null
}

/** Fake BufferQueue. EGL and MediaCodec coexistence are exercised on a device. */
internal class StreamStripeGraphics(private val surface: Surface, private val gate: StreamVideoSurfaceGate?) : AutoCloseable {
    companion object {
        val writes = ConcurrentLinkedQueue<Long>()
        val composed = ConcurrentLinkedQueue<List<Long>>()
    }
    class Target(val input: Surface) : AutoCloseable {
        var pts = -1L
        fun latch() {}
        override fun close() { input.release() }
    }
    val bufferedViewer get() = gate?.viewer != null
    private val current = sortedMapOf<Int, Long>()
    private var ready: List<Long>? = null
    fun open() = surface.isValid
    fun configureViewer(frame: StreamVideoPlayback.Frame, handler: Handler, wake: () -> Unit) { gate?.viewer?.wake = wake }
    fun beginViewer(): Boolean { current.clear(); return true }
    fun submitViewer(pts: Long, rotation: Int, sample: DisplayTiming?): Boolean {
        if (gate?.viewer?.blocked == true) return false
        checkNotNull(gate?.viewer).rotation = rotation
        composed.add(checkNotNull(ready))
        ready = null
        return true
    }
    fun discardViewer() { ready = null }
    fun resetViewer() { ready = null; current.clear() }
    fun target(width: Int, height: Int, handler: Handler, ready: () -> Unit): Target = Target(Surface()).also { t ->
        t.input.rendered = { pts ->
            val deliver = { handler.post { t.pts = pts; ready() }; Unit }
            val window = gate?.viewer
            if (window?.holdTextures == true) window.callbacks.add(deliver) else deliver()
        }
    }
    fun draw(height: Int, rotation: Int, parts: List<Pair<StreamStripe, Target>>, finish: Boolean = true): Boolean {
        if (bufferedViewer) return checkNotNull(gate).submit {
            val (stripe, target) = parts.single()
            current[stripe.index] = target.pts
            writes.add(target.pts)
            if (finish) ready = current.values.toList()
        }
        val draw = { composed.add(parts.map { it.second.pts }); Unit }
        return gate?.submit(draw) ?: if (surface.isValid) { draw(); true } else false
    }
    override fun close() = Unit
}

internal class StreamCameraPreviewGpu(width: Int, height: Int, realtime: Boolean) {
    val input = Surface()
    var timing: StreamFrameTrace? = null
    var onRawPreview: ((Boolean) -> Unit)? = null
    var onEncoderInput: ((Long) -> Unit)? = null
    fun openFastSetup(divide: Boolean, failure: (String) -> Unit) = input
    fun openSetup(c: android.hardware.camera2.CameraCharacteristics, camera: String, failure: (String) -> Unit) = listOf(Surface(), input)
    fun setupColor(result: android.hardware.camera2.TotalCaptureResult) {}
    fun open(encoder: Surface?, striped: StreamRawCapture?, divide: Boolean, failure: (String) -> Unit) {
        check(encoder?.isValid != false)
        if (encoder != null && striped != null) {
            check(encoder === striped.outputs.first() && striped.outputs.size == 4)
            input.rendered = striped::begin
        }
    }
    fun attach(next: StreamPreviewTarget?) { next?.release() }
    fun close() { input.release() }
}

internal fun createTimedSession(device: android.hardware.camera2.CameraDevice, targets: List<Surface>, highSpeed: Boolean,
                                request: android.hardware.camera2.CaptureRequest,
                                callback: android.hardware.camera2.CameraCaptureSession.StateCallback, handler: Handler) {
    if (highSpeed) device.createConstrainedHighSpeedCaptureSession(targets, callback, handler)
    else device.createCaptureSession(targets, callback, handler)
}

internal class RawPreviewLayer

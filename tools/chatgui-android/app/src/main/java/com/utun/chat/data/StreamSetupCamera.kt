package com.utun.chat.data

import android.annotation.SuppressLint
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession
import android.hardware.camera2.CaptureResult
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.TotalCaptureResult
import android.util.Range
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.awaitCancellation
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

/** Локальный кадр до публикации. На проверенном RAW60 используем полосы без кодера, иначе штатный выход камеры.
 * Отмена эффекта/потеря Surface закрывает камеру. Следующий объектив и старт ждут CameraDevice.onClosed. */
internal object StreamSetupCamera {
    private val camera = Mutex()

    /** Вызывается после снятия эффекта preview. При зависании драйвера не открываем вторую камеру. */
    suspend fun awaitRelease(): Boolean {
        val released = withTimeoutOrNull(4000) { camera.withLock { true } } == true
        LogManager.addLog(if (released) "DEBUG" else "ERROR", "video", "setup preview handoff released=$released")
        return released
    }

    suspend fun show(manager: CameraManager, config: StreamCaptureConfig, preview: StreamPreview): Nothing = coroutineScope {
        if (config.raw60) {
            try {
                val c = manager.getCameraCharacteristics(config.mode.camera)
                preview.update(c.streamPreviewFormat(config.mode, constrained = true, gpu = true).copy(rolling = true, sensorBuffer = false))
            } catch (e: Exception) {
                LogManager.addLog("WARN", "video", "setup RAW60 format unavailable, using TextureView: $e")
            }
        }
        var running: Job? = null
        preview.bind { target ->
            running?.cancel()
            // Первый TextureView мог появиться раньше определения формата камеры.
            if (target != null && target.window == null && preview.state.value.format?.rolling == true) {
                target.release()
                return@bind
            }
            if (target != null) running = launch(start = CoroutineStart.UNDISPATCHED) {
                try {
                    camera.withLock {
                        ensureActive()
                        Session(manager, config, preview, target, coroutineContext[Job]!!).run()
                    }
                } finally { target.release() }
            }
        }
        try { awaitCancellation() } finally { preview.close() }
    }

    /** Все Camera2 callbacks и операции с устройством выполняются на одном потоке этой попытки. */
    private class Session(private val manager: CameraManager, private val config: StreamCaptureConfig,
                          private val preview: StreamPreview, private val target: StreamPreviewTarget,
                          private val owner: Job) : CameraDevice.StateCallback() {
        private val mode = config.mode
        private val thread = HandlerThread("stream-setup-camera")
        private lateinit var worker: Handler
        private val closed = CompletableDeferred<Unit>()
        private var device: CameraDevice? = null
        private var closing = false
        private var retryMs = 250L
        private var gpu: StreamCameraPreviewGpu? = null
        private val details = "camera=${mode.camera} mode=${mode.label} exposure4ms=${config.exposure4ms}"

        @SuppressLint("MissingPermission")
        suspend fun run() {
            thread.start()
            worker = Handler(thread.looper)
            try {
                if (!worker.post {
                    if (!owner.isActive) { closed.complete(Unit); return@post }
                    try {
                        LogManager.addLog("INFO", "video", "setup preview opening $details")
                        if (target.window == null) preview.update(null)
                        manager.openCamera(mode.camera, this, worker)
                    } catch (e: Exception) {
                        failed("open: $e")
                        // При отказе openCamera драйвер мог уже поставить onError в очередь с устройством для close.
                        if (!worker.post { if (device == null) closed.complete(Unit) }) {
                            LogManager.addLog("ERROR", "video", "setup preview open cleanup rejected $details")
                            closed.complete(Unit)
                        }
                    }
                }) {
                    failed("open command rejected")
                    return
                }
                try { closed.await() } finally {
                    if (!closed.isCompleted) {
                        if (!worker.post { device?.let { close(it) } }) failed("close command rejected")
                        withContext(NonCancellable) { closed.await() }
                    }
                }
            } finally { thread.quitSafely() }
        }

        private fun failed(reason: String) {
            LogManager.addLog("ERROR", "video", "setup preview failed $details: $reason")
            if (owner.isActive) preview.update(null, failed = true)
            device?.let { close(it) }
        }

        private fun close(camera: CameraDevice) {
            if (closing || closed.isCompleted) return
            closing = true
            try {
                LogManager.addLog("DEBUG", "video", "setup preview closing $details")
                camera.close()
            } catch (e: Exception) {
                closing = false
                LogManager.addLog("ERROR", "video", "setup preview close failed $details retryMs=$retryMs: $e")
                if (!worker.postDelayed({ close(camera) }, retryMs))
                    LogManager.addLog("ERROR", "video", "setup preview close retry rejected $details")
                retryMs = (retryMs * 2).coerceAtMost(30_000)
            }
        }

        override fun onOpened(camera: CameraDevice) {
            device = camera
            if (!owner.isActive) { close(camera); return }
            try {
                val c = manager.getCameraCharacteristics(mode.camera)
                val rolling = target.window != null
                // На этой прошивке основной модуль при [120,120] выбирает 15 Гц (skew 65 мс).
                val slowRear = Build.MODEL == "SM-A525F" && Build.VERSION.INCREMENTAL == "ae6cf5cad1" && mode.camera == "0"
                val highSpeed = mode.gpuHighSpeed && !slowRear
                if (mode.gpuHighSpeed && slowRear) LogManager.addLog("WARN", "video", "setup $details using regular preview: high-speed HAL limited to 15 fps")
                val format = c.streamPreviewFormat(mode, constrained = rolling || highSpeed, gpu = rolling || highSpeed)
                    .copy(rolling = rolling, sensorBuffer = highSpeed)
                val outputs = if (rolling || highSpeed) {
                    val renderer = StreamCameraPreviewGpu(format.width, format.height, format.realtimeTimestamp && !highSpeed)
                    gpu = renderer
                    val failure: (String) -> Unit = { reason ->
                        if (!worker.post { if (!closing) failed(reason) }) LogManager.addLog("WARN", "video", "late setup error: $reason")
                    }
                    val surfaces = if (highSpeed) {
                        target.texture.setDefaultBufferSize(format.width, format.height)
                        listOf(renderer.openFastSetup(mode.divideFrames, failure))
                    } else {
                        renderer.onRawPreview = { active ->
                            if (!worker.post {
                                if (!closing && owner.isActive) preview.update(format.copy(sensorBuffer = active), active = true)
                            }) LogManager.addLog("WARN", "video", "late RAW setup format $details")
                        }
                        renderer.openSetup(c, mode.camera, failure)
                    }
                    renderer.timing?.stats = preview.stats
                    renderer.attach(target.retain())
                    surfaces
                } else {
                    target.texture.setDefaultBufferSize(format.width, format.height)
                    listOf(target.surface)
                }
                preview.update(format)
                // 120 и 120 → 60 требуют той же сессии сенсора, что и при записи. Для 240 оставляем штатное превью.
                val range = if (mode.highSpeed && !highSpeed) null else Range(mode.minimumFps, mode.fps)
                val request = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                    outputs.forEach(::addTarget)
                    if (range != null) set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, range)
                    if (config.exposure4ms) streamExposure(checkNotNull(mode.exposure4msIso), range?.upper ?: 30)
                }.build()
                val directTiming = if (gpu == null) StreamFrameTrace(worker, "directSetup", 0).also { it.stats = preview.stats } else null
                val offset = if (format.realtimeTimestamp) android.os.SystemClock.elapsedRealtimeNanos() - System.nanoTime() else 0L
                val diagnostics = object : CameraCaptureSession.CaptureCallback() {
                    override fun onCaptureStarted(session: CameraCaptureSession, request: CaptureRequest, timestamp: Long, frameNumber: Long) {
                        val mono = timestamp - offset
                        directTiming?.begin(mono / 1000, if (format.realtimeTimestamp) mono else 0)?.let { target.recordPreview(timestamp, it) }
                        StreamFrameTrace.mark { "VC capture $timestamp $mono $frameNumber" }
                    }

                    private var firstNs = 0L
                    private var frames = 0
                    override fun onCaptureCompleted(session: CameraCaptureSession, request: CaptureRequest, result: TotalCaptureResult) {
                        if (closing) return
                        gpu?.setupColor(result)
                        val ns = result.get(CaptureResult.SENSOR_TIMESTAMP) ?: return
                        if (firstNs == 0L) { firstNs = ns; return }
                        frames++
                        val elapsed = ns - firstNs
                        if (elapsed < 1_000_000_000L) return
                        val fps = frames * 1e9 / elapsed
                        LogManager.addLog("DEBUG", "video", "setup capture $details callbackFps=${"%.1f".format(fps)} " +
                            "range=${result.get(CaptureResult.CONTROL_AE_TARGET_FPS_RANGE)} durationNs=${result.get(CaptureResult.SENSOR_FRAME_DURATION)} " +
                            "exposureNs=${result.get(CaptureResult.SENSOR_EXPOSURE_TIME)}")
                        firstNs = ns
                        frames = 0
                    }
                }
                val callback = object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(session: CameraCaptureSession) {
                        if (closing || !owner.isActive) return
                        try {
                            if (highSpeed) {
                                val fast = session as CameraConstrainedHighSpeedCaptureSession
                                fast.setRepeatingBurst(fast.createHighSpeedRequestList(request), diagnostics, worker)
                            } else session.setRepeatingRequest(request, diagnostics, worker)
                            preview.update(format, active = true)
                            LogManager.addLog("INFO", "video", "setup preview running $details highSpeed=$highSpeed requestedRange=$range format=$format")
                        } catch (e: Exception) { failed("repeating request: $e") }
                    }
                    override fun onConfigureFailed(session: CameraCaptureSession) { failed("session configuration rejected format=$format") }
                }
                if (rolling || highSpeed) createTimedSession(camera, outputs, highSpeed, request, callback, worker)
                else camera.createCaptureSession(outputs, callback, worker)
            } catch (e: Exception) { failed("session creation: $e") }
        }

        override fun onDisconnected(camera: CameraDevice) { device = camera; failed("device disconnected") }
        override fun onError(camera: CameraDevice, error: Int) { device = camera; failed("device error=$error") }
        override fun onClosed(camera: CameraDevice) {
            if (!closing && owner.isActive) {
                LogManager.addLog("WARN", "video", "setup preview closed unexpectedly $details")
                preview.update(null, failed = true)
            }
            closing = true
            releaseGpu()
        }

        private fun releaseGpu() {
            try {
                gpu?.close()
                gpu = null
            } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "setup GPU cleanup pending $details retryMs=$retryMs: $e")
                if (!worker.postDelayed(::releaseGpu, retryMs)) LogManager.addLog("ERROR", "video", "setup GPU cleanup rejected $details")
                retryMs = (retryMs * 2).coerceAtMost(30_000)
                return
            }
            LogManager.addLog("INFO", "video", "setup preview closed $details")
            closed.complete(Unit)
        }
    }
}

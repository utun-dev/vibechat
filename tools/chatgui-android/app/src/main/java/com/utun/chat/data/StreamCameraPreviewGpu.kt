package com.utun.chat.data

import android.graphics.ImageFormat
import android.hardware.HardwareBuffer
import android.hardware.SyncFence
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.TotalCaptureResult
import org.utunlab.cameragpu.Raw60
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.Image
import android.media.ImageReader
import android.opengl.GLES20
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.view.Choreographer
import android.view.Surface
import android.view.SurfaceControl
import org.utunlab.cameragpu.Probe
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

/** Обычный режим дренирует второй выход камеры. Для разбиения на GPU или 120 fps у HAL один выход.
 * ImageReader с VIDEO_ENCODE доступен с API 29, на Android 8–9 получаем кадр через SurfaceTexture.
 * Подаём буфер с одной меткой всем кодерам, затем обновляем свободное окно превью. */
internal class StreamCameraPreviewGpu(private val width: Int, private val height: Int, private val realtime: Boolean) {
    private val thread = HandlerThread("stream-camera-preview")
    private lateinit var worker: Handler
    private val graphics = StreamStripeGraphics(null, null)
    private var image: StreamStripeGraphics.Target? = null
    private var parts = emptyList<Pair<StreamStripe, StreamStripeGraphics.Texture>>()
    private var reader: ImageReader? = null
    private var texture: StreamStripeGraphics.Texture? = null
    private val previewPending = AtomicInteger()
    private var pairs: FramePairs? = null
    private var textureEncoder: TextureEncoder? = null
    @Volatile private var output: StreamPreviewTarget? = null
    @Volatile private var previousSwapNs = 0L
    private var lastSwapNs = 0L
    private var reportNs = 0L
    private var latched = 0
    private var drawn = 0
    private var busy = 0
    private var maxDrawUs = 0L
    private var previewAgeUs = 0L
    @Volatile private var closeQueued = false
    private val closed = CountDownLatch(1)
    val input: Surface? get() = reader?.surface ?: image?.input

    private var raw: StreamRawCapture? = null
    private var setup: Probe? = null
    private var setupInput: Surface? = null
    private var rawActive = false
    private var lastRawNs = 0L
    private var rawPreview: RawPreview? = null
    private var replaced = 0
    var onRawPreview: ((Boolean) -> Unit)? = null
    var timing: StreamFrameTrace? = null
    var onEncoderInput: ((Long) -> Unit)? = null
    /** Вторая поверхность ISP сохраняет нужный режим HAL и служит резервом до запуска RAW. */
    fun openSetup(c: CameraCharacteristics, camera: String, failure: (String) -> Unit): List<Surface> {
        val size = c.streamRawSizes(camera).first { Raw60.supported(camera, it) }
        val source = Probe(0, { error("Encoder started during setup") }, failure)
        setup = source
        open(null, null, false, failure)
        timing = StreamFrameTrace(worker, "rawSetup", 4)
        source.timing = checkNotNull(timing).rawTiming()
        source.setPreview(RawPreview().also { rawPreview = it })
        val surface = source.open(c, size.width, size.height, Raw60.ACTIVE_ROWS, emptyArray(), intArrayOf())
        setupInput = surface
        return listOf(surface, checkNotNull(input))
    }

    fun setupColor(result: TotalCaptureResult) { setup?.color(result) }

    private fun startPreview(hardwareBuffers: Boolean) {
        thread.start(); worker = Handler(thread.looper)
        val start = FutureTask {
            check(graphics.open(recording = textureEncoder != null))
            textureEncoder?.stripes?.outputs?.forEach(graphics::addEncoder)
            val target = if (!hardwareBuffers) {
                graphics.target(width, height, worker, ::frame).also { image = it }
            } else {
                graphics.cameraTexture().also { texture = it }
            }
            parts = listOf(StreamStripe(0, 1, 0, height) to target)
            LogManager.addLog("INFO", "video", "camera GPU opened size=${width}x$height hardwareBuffers=$hardwareBuffers " +
                "textureEncoders=${textureEncoder?.stripes?.outputs?.size ?: 0}")
        }
        check(worker.post(start)) { "Preview start rejected" }
        start.get(3, TimeUnit.SECONDS)
    }

    /** На A52 high-speed с одним TextureView не даёт штатную частоту. Берём выход VIDEO_ENCODE как в эфире. */
    @androidx.annotation.RequiresApi(29)
    fun openFastSetup(divide: Boolean, failure: (String) -> Unit): Surface {
        startPreview(true)
        val source = videoReader()
        timing = StreamFrameTrace(worker, "videoSetup", 0)
        val pump = PreviewBurst(divide, failure)
        burst = pump
        source.setOnImageAvailableListener(pump, worker)
        return source.surface
    }

    private var burst: PreviewBurst? = null

    /** HAL возвращает до четырёх Image разом. TextureView забирает один за развёртку.
     * Сохраняем не больше одной серии и вытесняем самые старые при отставании экрана. */
    private inner class PreviewBurst(private val divide: Boolean, private val failure: (String) -> Unit) :
        ImageReader.OnImageAvailableListener, Choreographer.FrameCallback {
        private inner class Pending(val image: Image, val hardware: HardwareBuffer?) : AutoCloseable {
            override fun close() {
                hardware?.close()
                image.close()
            }
        }
        private val frames = java.util.ArrayDeque<Pending>()
        private val limit = if (divide) 2 else 4
        private var received = 0L
        private var replaced = 0L
        private var firstNs = 0L
        private var firstCount = 0L
        private var stopped = false

        override fun onImageAvailable(source: ImageReader) {
            if (stopped || closeQueued) return
            try {
                val frame = source.acquireNextImage() ?: return
                received++
                val ns = frame.timestamp
                StreamFrameTrace.mark { "VC acquire $ns ${System.nanoTime()}" }
                if (firstNs == 0L) firstNs = ns
                if (ns - firstNs >= 1_000_000_000L) {
                    val fps = (received - firstCount - 1) * 1e9 / (ns - firstNs)
                    LogManager.addLog("DEBUG", "video", "setup buffers fps=${"%.1f".format(fps)} divide=$divide received=$received replaced=$replaced")
                    firstNs = ns
                    firstCount = received - 1
                }
                if (divide && received % 2 != 0L) { frame.close(); return }
                timing?.begin(ns / 1000, ns)?.acquired = System.nanoTime()
                enqueue(frame, null)
            } catch (e: Exception) { abort(e) }
        }

        fun enqueue(frame: Image, hardware: HardwareBuffer?) {
            val item = Pending(frame, hardware)
            if (stopped || closeQueued || output == null) { item.close(); return }
            if (frames.size == limit) { frames.removeFirst().close(); replaced++ }
            frames.addLast(item)
            if (frames.size == 1) Choreographer.getInstance().postFrameCallback(this)
        }

        override fun doFrame(frameTimeNanos: Long) {
            if (stopped || closeQueued) return
            try {
                frames.removeFirst().use { item ->
                    if (output != null) {
                        if (item.hardware != null) drawCameraBuffer(item.image, item.hardware)
                        else checkNotNull(item.image.hardwareBuffer).use { drawCameraBuffer(item.image, it) }
                    }
                }
                if (frames.isNotEmpty()) Choreographer.getInstance().postFrameCallback(this)
            } catch (e: Exception) { abort(e) }
        }

        private fun abort(e: Exception) {
            close()
            failure("high speed preview: $e")
        }

        fun close() {
            stopped = true
            Choreographer.getInstance().removeFrameCallback(this)
            while (frames.isNotEmpty()) frames.removeFirst().close()
        }
    }

    // HW_TEXTURE переводит очередь A52 в async и теряет часть серии до acquireNextImage.
    @androidx.annotation.RequiresApi(29)
    private fun videoReader() = ImageReader.newInstance(width, height, ImageFormat.PRIVATE, 8, HardwareBuffer.USAGE_VIDEO_ENCODE)
        .also { reader = it }

    fun open(encoder: Surface?, striped: StreamRawCapture?, divide: Boolean, failure: (String) -> Unit) {
        if (encoder != null && Build.VERSION.SDK_INT < 29) {
            check(striped != null && !divide) { "High speed video buffers require API 29" }
            textureEncoder = TextureEncoder(striped, failure)
        }
        startPreview(encoder != null && textureEncoder == null)
        timing = striped?.timing ?: if (encoder != null) StreamFrameTrace(worker, "video", 1) else null
        if (encoder == null && striped != null) {
            raw = striped
            striped.setPreview(RawPreview().also { rawPreview = it })
        }
        if (encoder != null && Build.VERSION.SDK_INT >= 29) {
            burst = PreviewBurst(divide) { LogManager.addLog("ERROR", "video", "preview stopped, encoder active: $it") }
            val capture = FramePairs(encoder, striped, divide, failure)
            pairs = capture
            capture.open()
        }
    }

    /** Принимает ссылку с camera worker; окно освобождается после отключения EGL. */
    fun attach(next: StreamPreviewTarget?) {
        if (closeQueued || !worker.post {
            try {
                rawPreview?.cancel()
                val window = next?.window
                if (window == null) {
                    if (raw != null) next?.texture?.setDefaultBufferSize(width / 2, height / 2)
                    graphics.attach(next?.surface)
                } else if ((raw == null && setup == null) || !window.gate.submit {
                    graphics.attach(window.surface)
                }) {
                    next.release()
                    LogManager.videoTrace("stale RAW SurfaceView attach ignored")
                    return@post
                }
                output?.window?.layer?.detach()
                output?.release(); output = next; lastSwapNs = 0; previousSwapNs = 0
                if (rawActive && next != null) lastRawNs = System.nanoTime() // Время скрытого окна не входит в таймаут RAW.
            } catch (e: Exception) {
                output?.window?.layer?.detach()
                next?.release(); output?.release(); output = null
                LogManager.addLog("ERROR", "video", "camera preview window failed; camera still draining: $e")
            }
        }) { next?.release(); LogManager.addLog("WARN", "video", "camera preview attach after stop") }
    }

    /** Кодеры получают полосы в порядке строк сенсора. Поворот и отражение превью к ним не применяются. */
    private fun encode(gpu: StreamStripeGraphics, frame: List<Pair<StreamStripe, StreamStripeGraphics.Texture>>,
                       striped: StreamRawCapture?, timestamp: Long, acquired: Long, sample: StreamFrameTrace.Frame?, firstWindow: Int = 0) {
        if (striped != null) striped.begin(timestamp / 1000) else onEncoderInput?.invoke(timestamp / 1000)
        val transform = frame.single().second.transform
        val count = striped?.outputs?.size ?: 1
        for (lane in 0 until count) {
            if (count > 1) {
                val bottom = stripeBoundary(height, lane + 1)
                transform[5] = (stripeBoundary(height, lane) - bottom) / height.toFloat()
                transform[13] = bottom / height.toFloat()
            }
            val stage = sample?.lanes?.get(lane)
            stage?.ready = acquired
            stage?.draw = System.nanoTime()
            check(gpu.draw(height, 0, frame, timestamp, firstWindow + lane)) { "Video encoder surface lost lane=$lane" }
            stage?.input = System.nanoTime()
            StreamFrameTrace.mark { "VC input ${timestamp / 1000} $lane ${System.nanoTime()}" }
        }
    }

    /** До API 29 одна текстура обслуживает все кодеры и превью. Окно 0 можно отсоединить в любой момент. */
    private inner class TextureEncoder(val stripes: StreamRawCapture, val failure: (String) -> Unit) {
        private val offset = if (realtime) SystemClock.elapsedRealtimeNanos() - System.nanoTime() else 0L
        private var last = -1L
        var failed = false

        fun submit(target: StreamStripeGraphics.Target, acquired: Long): StreamFrameTrace.Frame? {
            val timestamp = target.texture.timestamp - offset
            // Два уведомления SurfaceTexture могут указывать на один последний буфер.
            if (timestamp == last) return null
            check(timestamp > last) { "Camera texture timestamp $timestamp after $last" }
            last = timestamp
            val sample = timing?.begin(timestamp / 1000, timestamp)
            sample?.acquired = acquired
            android.opengl.Matrix.setIdentityM(target.transform, 0)
            encode(graphics, parts, stripes, timestamp, acquired, sample, firstWindow = 1)
            target.texture.getTransformMatrix(target.transform)
            return sample
        }
    }

    /** Независимая очередь и EGL-контекст: swap превью не задерживает подачу в MediaCodec. */
    @androidx.annotation.RequiresApi(29)
    private inner class FramePairs(encoder: Surface, private val striped: StreamRawCapture?, private val divide: Boolean,
                                   private val failure: (String) -> Unit) {
        private val thread = HandlerThread("stream-camera-pairs")
        private val gpu = StreamStripeGraphics(encoder, null)
        private val count = striped?.outputs?.size ?: 1
        private lateinit var handler: Handler
        private var target: StreamStripeGraphics.Texture? = null
        private var frame = emptyList<Pair<StreamStripe, StreamStripeGraphics.Texture>>()
        private var received = 0L
        private var submitted = 0L
        private var lastTimestamp = 0L
        private var maxSubmitUs = 0L
        private var cameraAgeUs = 0L
        private var gpuUs = 0L
        private var bindUs = 0L
        private var finishUs = 0L
        private var maxFinishUs = 0L
        private var failed = false

        fun open() {
            thread.start(); handler = Handler(thread.looper)
            val start = FutureTask {
                check(gpu.open(recording = true)) { "Invalid video encoder surface" }
                striped?.outputs?.drop(1)?.forEach(gpu::addEncoder)
                val texture = gpu.cameraTexture()
                target = texture
                frame = listOf(StreamStripe(0, 1, 0, height) to texture)
                videoReader().setOnImageAvailableListener(::capture, handler)
            }
            check(handler.post(start)) { "Camera pair start rejected" }
            start.get(3, TimeUnit.SECONDS)
        }

        private fun capture(source: ImageReader) {
            if (failed) return
            try {
                val image = source.acquireNextImage() ?: return
                var buffer: HardwareBuffer? = null
                var forwarded = false
                try {
                    val timestamp = image.timestamp
                    val acquired = System.nanoTime()
                    StreamFrameTrace.mark { "VC acquire $timestamp $acquired" }
                    check(timestamp > lastTimestamp) { "High speed camera timestamp $timestamp after $lastTimestamp" }
                    lastTimestamp = timestamp
                    received++
                    if (divide && received % 2 != 0L) return
                    val sample = timing?.begin(timestamp / 1000, timestamp)
                    sample?.acquired = acquired
                    val start = System.nanoTime()
                    buffer = checkNotNull(image.hardwareBuffer)
                    check(graphics.bindBuffer(buffer, checkNotNull(target).name)) { "Camera buffer cannot be sampled by GPU" }
                    bindUs += (System.nanoTime() - start) / 1000
                    try {
                        encode(gpu, frame, striped, timestamp, acquired, sample)
                    } finally {
                        // Нельзя вернуть Image камере до завершения чтения текстуры.
                        val before = System.nanoTime()
                        GLES20.glFinish()
                        val waited = (System.nanoTime() - before) / 1000
                        finishUs += waited
                        maxFinishUs = maxOf(maxFinishUs, waited)
                        StreamFrameTrace.mark { "VC encoderFinish ${timestamp / 1000} $before ${System.nanoTime()}" }
                    }
                    submitted++
                    val submitUs = (System.nanoTime() - start) / 1000
                    cameraAgeUs += (start - timestamp) / 1000
                    gpuUs += submitUs
                    maxSubmitUs = maxOf(maxSubmitUs, submitUs)
                    LogManager.videoTrace { "camera pair received=$received submitted=$submitted surfacePtsNs=$timestamp submitUs=$submitUs" }
                    if (submitted % 60 == 0L) {
                        LogManager.addLog("DEBUG", "video", "camera GPU lanes=$count divide=$divide received=$received submitted=$submitted " +
                            "meanImageAgeUs=${cameraAgeUs / 60} meanBindUs=${bindUs / 60} meanFinishUs=${finishUs / 60} " +
                            "maxFinishUs=$maxFinishUs meanSubmitUs=${gpuUs / 60} maxSubmitUs=$maxSubmitUs")
                        cameraAgeUs = 0
                        bindUs = 0
                        finishUs = 0
                        maxFinishUs = 0
                        gpuUs = 0
                        maxSubmitUs = 0
                    }
                    forwarded = offerPreview(image, buffer)
                } finally {
                    if (!forwarded) { buffer?.close(); image.close() }
                }
            } catch (e: Exception) {
                failed = true
                failure("camera GPU received=$received submitted=$submitted: $e")
            }
        }

        fun finish() = handler.post {
            failed = true
            try {
                reader?.setOnImageAvailableListener(null, null)
                try { target?.close() } finally { gpu.close() }
                LogManager.addLog("INFO", "video", "camera GPU lanes=$count divide=$divide closed received=$received submitted=$submitted")
            } catch (e: RuntimeException) {
                LogManager.addLog("ERROR", "video", "camera encoder EGL cleanup failed: $e")
            } finally {
                thread.quitSafely()
                // Все переданные Image будут освобождены до закрытия reader.
                if (!worker.post(::releasePreview)) LogManager.addLog("ERROR", "video", "preview cleanup rejected after encoder shutdown")
            }
        }
    }

    private fun drawCameraBuffer(image: Image, buffer: HardwareBuffer) {
        val start = System.nanoTime()
        check(graphics.bindBuffer(buffer, checkNotNull(texture).name)) { "Preview cannot import camera buffer" }
        val sample = timing?.find(image.timestamp / 1000)
        try { preview(image.timestamp, start, sample = sample) } finally {
            GLES20.glFinish()
            sample?.gpuReady = System.nanoTime()
            StreamFrameTrace.mark { "VC gpu ${image.timestamp} ${System.nanoTime()}" }
        }
    }

    /** В очереди EGL до четырёх Image и не больше двух передач с потока кодера.
     * Из восьми слотов ImageReader минимум два доступны захвату даже при остановке экрана. */
    private fun offerPreview(image: Image, buffer: HardwareBuffer): Boolean {
        if (output == null || previewPending.get() >= 2) return false
        previewPending.incrementAndGet()
        if (worker.post {
            try { checkNotNull(burst).enqueue(image, buffer) }
            finally { previewPending.decrementAndGet() }
        }) return true
        previewPending.decrementAndGet()
        LogManager.addLog("WARN", "video", "camera preview rejected after stop")
        return false
    }

    /** GPU пишет только в свободные слоты. Пока SurfaceFlinger принимает транзакцию, заменяем ожидающий кадр свежим. */
    @androidx.annotation.RequiresApi(33)
    private inner class RawPreview : Probe.Preview {
        @Volatile private var failed = false
        private var ready: Probe.PreviewSlot? = null
        private var pts = 0L
        private var keyUs = 0L
        private var arrived = 0L
        private val executor = Executor { task ->
            if (!worker.post(task) && !closeQueued) LogManager.addLog("WARN", "video", "RAW preview commit callback rejected")
        }
        // Передаём кадр сразу, если предыдущая транзакция уже принята. Повторное ожидание VSYNC
        // в приложении стоило ещё одного периода экрана. Commit и освобождение буфера независимы.
        private var pendingCommit = false
        private var generation = 0L
        private var submissions = 0
        private var waitUs = 0L
        private var statsNs = 0L

        override fun visible() = !failed && !closeQueued && output != null

        override fun offer(slot: Probe.PreviewSlot, fence: SyncFence, timestamp: Long, ptsUs: Long): Boolean {
            if (!visible()) return false
            if (setup != null) timing?.begin(ptsUs)
            val sample = timing?.find(ptsUs)
            sample?.previewStart = ptsUs * 1000
            if (worker.post {
                if (!visible()) {
                    slot.accept(fence)
                    return@post
                }
                try {
                    fence.use {
                        check(it.isValid && it.await(java.time.Duration.ofMillis(50))) { "RAW preview GPU fence timeout" }
                    }
                    sample?.gpuReady = System.nanoTime()
                    StreamFrameTrace.mark { "VC rawGpu $ptsUs ${System.nanoTime()}" }
                    val previous = ready
                    if (previous != null) {
                        previous.accept(null)
                        replaced++
                    }
                    ready = slot
                    pts = timestamp
                    keyUs = ptsUs
                    arrived = System.nanoTime()
                    if (!pendingCommit) submitLatest()
                } catch (e: Exception) { fallback(e) }
            }) return true
            LogManager.addLog("WARN", "video", "RAW preview rejected after stop")
            return false
        }

        private fun submitLatest() {
            val slot = ready ?: return
            ready = null
            var submitted = false
            try {
                if (!visible()) return
                val window = output?.window
                val layer = window?.layer
                if (layer != null) {
                    val token = generation
                    val committed = SurfaceControl.TransactionCommittedListener {
                        if (token == generation) {
                            timing?.stats?.previewFrame(StreamStats.Output.COMMIT)
                            pendingCommit = false
                            submitLatest()
                        }
                    }
                    val sample = timing?.find(keyUs)
                    if (!window.gate.submit { layer.show(slot, executor, committed, keyUs, sample, timing?.stats) }) return
                    sample?.submit = System.nanoTime()
                    StreamFrameTrace.mark { "VC rawSubmit $keyUs ${System.nanoTime()}" }
                    pendingCommit = true
                    submitted = true // Только releaseCallback дисплея может вернуть этот слот.
                } else {
                    val target = texture ?: graphics.cameraTexture().also { texture = it }
                    check(graphics.bindBuffer(slot.buffer, target.name)) { "RAW preview import failed" }
                    // Портретный снимок хранит (y,x). При выводе через EGL меняем оси выборки обратно.
                    val m = target.transform
                    m[0] = 0f; m[1] = 1f; m[4] = -1f; m[5] = 0f; m[12] = 1f; m[13] = 0f
                    if (parts.first().second !== target) parts = listOf(StreamStripe(0, 1, 0, height) to target)
                }
                if (!rawActive) {
                    rawActive = true
                    onRawPreview?.invoke(true)
                    LogManager.addLog("INFO", "video", "RAW preview active, whole frames at VSYNC, direct=$submitted")
                }
                lastRawNs = System.nanoTime()
                if (statsNs == 0L) statsNs = lastRawNs
                waitUs += (lastRawNs - arrived) / 1000
                submissions++
                if (lastRawNs - statsNs >= 1_000_000_000) {
                    LogManager.addLog("DEBUG", "video", "RAW preview intervalMs=${(lastRawNs - statsNs) / 1000000} " +
                        "submitted=$submissions meanReadyToSubmitUs=${waitUs / submissions}")
                    statsNs = lastRawNs; submissions = 0; waitUs = 0
                }
                preview(pts, arrived, wholeFrame = true, displayed = submitted, sample = timing?.find(keyUs))
            } catch (e: Exception) { fallback(e) }
            finally {
                if (!submitted) {
                    GLES20.glFinish()
                    slot.accept(null)
                }
            }
        }

        fun cancel() {
            generation++
            pendingCommit = false
            ready?.accept(null)
            ready = null
            statsNs = 0; submissions = 0; waitUs = 0
        }

        private fun fallback(e: Exception) {
            failed = true
            cancel()
            output?.window?.layer?.detach()
            rawActive = false
            parts = listOf(StreamStripe(0, 1, 0, height) to checkNotNull(image))
            onRawPreview?.invoke(false)
            LogManager.addLog("ERROR", "video", "RAW preview switched to ISP: $e")
        }
    }

    private fun frame() {
        val target = image ?: return
        val encoder = textureEncoder
        if (closeQueued || encoder?.failed == true) return
        val start = System.nanoTime()
        try {
            target.latch()
            if (rawActive && output != null && start - lastRawNs > 250_000_000L) {
                rawPreview?.cancel()
                output?.window?.layer?.detach()
                rawActive = false
                parts = listOf(StreamStripe(0, 1, 0, height) to target)
                onRawPreview?.invoke(false)
                LogManager.addLog("WARN", "video", "RAW preview stalled, showing ISP until next update")
            }
            if (!rawActive) {
                val ns = target.texture.timestamp
                val sample = if (encoder != null) encoder.submit(target, start) else timing?.camera(ns)
                preview(ns, start, sample = sample)
            }
        } catch (e: Exception) {
            if (encoder != null) {
                encoder.failed = true
                encoder.failure("camera texture encoding ${width}x$height failed: $e")
                return
            }
            if (start - reportNs >= 1_000_000_000L) {
                LogManager.addLog("ERROR", "video", "camera preview drain failed: $e"); reportNs = start
            }
        }
    }

    private fun preview(timestamp: Long, start: Long, wholeFrame: Boolean = false, displayed: Boolean = false,
                        sample: StreamFrameTrace.Frame? = null) {
        val now = System.nanoTime()
        val dst = output
        latched++
        // Не ждём TextureView. На некоторых драйверах первому показу предшествуют два swap.
        if (dst != null && dst.canDraw(previousSwapNs)) {
            try {
                val window = dst.window
                var rendered = false
                if (displayed) rendered = true
                else if (window != null) {
                    window.gate.submit {
                        rendered = graphics.draw(height, 0, parts, now, corners = window.corners)
                    }
                } else {
                    if (wholeFrame || sample != null) dst.recordPreview(now, sample, if (wholeFrame) timestamp else 0)
                    if (!wholeFrame) sample?.previewStart = start
                    rendered = graphics.draw(height, 0, parts, now)
                }
                if (rendered) {
                    previousSwapNs = lastSwapNs; lastSwapNs = now; drawn++
                    val end = System.nanoTime()
                    if (!displayed && window != null) timing?.stats?.previewFrame(StreamStats.Output.SUBMIT)
                    if (!displayed) {
                        sample?.submit = end
                        StreamFrameTrace.mark { "VC swap $timestamp $start $now $end" }
                    }
                    previewAgeUs += ((if (realtime) SystemClock.elapsedRealtimeNanos() else end) - timestamp) / 1000
                    maxDrawUs = maxOf(maxDrawUs, (end - now) / 1000)
                    LogManager.videoTrace { "camera preview wholeFrame=$wholeFrame sourceNs=$timestamp submitNs=$now " +
                        "cameraAgeUs=${((if (realtime) SystemClock.elapsedRealtimeNanos() else now) - timestamp) / 1000} " +
                        "latchUs=${(now - start) / 1000} drawSwapUs=${(end - now) / 1000}" }
                }
            } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "camera preview draw failed; detaching window: $e")
                attach(null)
            }
        } else if (dst != null) busy++
        if (now - reportNs >= 1_000_000_000L) {
            LogManager.addLog("DEBUG", "video", "camera preview reference=${if (rawActive) "firstStripe" else "camera"} latched=$latched drawn=$drawn waitingForView=$busy " +
                "meanAgeAtSwapUs=${if (drawn == 0) null else previewAgeUs / drawn} maxDrawSwapUs=$maxDrawUs replacedBeforeCommit=$replaced")
            replaced = 0
            previewAgeUs = 0
            reportNs = now; latched = 0; drawn = 0; busy = 0; maxDrawUs = 0
        }
    }

    /** Camera2 уже подтвердила закрытие. Можно повторять при задержке EGL teardown. */
    fun close() {
        if (!::worker.isInitialized) return
        if (!closeQueued) {
            raw?.setPreview(null)
            setup?.setPreview(null)
            closeQueued = pairs?.finish() ?: worker.post(::releasePreview)
            check(closeQueued) { "Preview cleanup rejected" }
        }
        check(closed.await(250, TimeUnit.MILLISECONDS)) { "Waiting for camera preview EGL cleanup" }
        setup?.close(); setup = null
        setupInput?.release(); setupInput = null
    }

    private fun releasePreview() {
        try {
            rawPreview?.cancel()
            output?.window?.layer?.detach()
            burst?.close(); burst = null
            reader?.close(); reader = null
            texture?.close(); texture = null
            image?.close()
        } catch (e: RuntimeException) {
            LogManager.addLog("ERROR", "video", "camera preview image cleanup failed: $e")
        } finally {
            image = null; parts = emptyList()
            try { graphics.close() } catch (e: RuntimeException) {
                LogManager.addLog("ERROR", "video", "camera preview EGL cleanup failed: $e")
            } finally {
                output?.release(); output = null; thread.quitSafely(); closed.countDown()
            }
        }
    }
}

/** Для выбора режима сенсора HAL должен получить FPS уже при создании сессии. */
internal fun createTimedSession(device: CameraDevice, targets: List<Surface>, highSpeed: Boolean, request: CaptureRequest,
                                callback: CameraCaptureSession.StateCallback, handler: Handler) {
    check(Build.VERSION.SDK_INT >= 29)
    val type = if (highSpeed) SessionConfiguration.SESSION_HIGH_SPEED else SessionConfiguration.SESSION_REGULAR
    val config = SessionConfiguration(type, targets.map { OutputConfiguration(it) },
        { job -> if (!handler.post(job)) LogManager.addLog("ERROR", "video", "timed camera session callback after stop") }, callback)
    config.setSessionParameters(request)
    device.createCaptureSession(config)
}

/** Дочерний слой SurfaceView. После fence показываем линейный RGBA-снимок без перезаписи буфера до освобождения дисплеем. */
@androidx.annotation.RequiresApi(33)
internal class RawPreviewLayer(private val parent: SurfaceControl, @Volatile var rotation: Int, private val front: Boolean) {
    private val output = VideoBufferLayer(parent, "RAW-frame", "raw")

    fun show(slot: Probe.PreviewSlot, executor: Executor, committed: SurfaceControl.TransactionCommittedListener,
             keyUs: Long, sample: StreamFrameTrace.Frame?, stats: StreamStats?) {
        val turn = when (rotation) {
            90 -> SurfaceControl.BUFFER_TRANSFORM_ROTATE_90
            180 -> SurfaceControl.BUFFER_TRANSFORM_ROTATE_180
            270 -> SurfaceControl.BUFFER_TRANSFORM_ROTATE_270
            else -> 0
        }
        val flip = if (front) 0 else SurfaceControl.BUFFER_TRANSFORM_MIRROR_VERTICAL
        output.show(slot, null, turn xor flip, executor, committed, keyUs, sample, stats)
    }

    fun detach() = output.close()
}

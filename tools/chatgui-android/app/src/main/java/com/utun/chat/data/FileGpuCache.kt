package com.utun.chat.data

import android.hardware.HardwareBuffer
import android.hardware.SyncFence
import android.opengl.EGL14
import android.opengl.GLES20 as GL
import android.os.HandlerThread
import android.os.Handler
import android.view.SurfaceControl
import org.utunlab.cameragpu.Probe
import java.util.concurrent.Executor

/** EGL-поток. Образ кадра одновременно служит выходным буфером. Занятые дисплеем слоты нельзя перезаписывать. */
@androidx.annotation.RequiresApi(33)
internal class FileGpuCache(private val graphics: StreamStripeGraphics, private val handler: Handler,
                            private val width: Int, private val height: Int, private val wake: () -> Unit) : AutoCloseable {
    private val gpuUsage = HardwareBuffer.USAGE_GPU_COLOR_OUTPUT or HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or
        HardwareBuffer.USAGE_COMPOSER_OVERLAY
    private val sharedUsage = gpuUsage or HardwareBuffer.USAGE_CPU_READ_RARELY or HardwareBuffer.USAGE_CPU_WRITE_RARELY
    private var shared = false
    private var failed = false
    private val worker = HandlerThread("FileJPEG").apply { start() }
    private val jobs = Handler(worker.looper)
    private val history = FileHistory()
    private var spare: Frame? = null
    private var busy = false
    private var desired = -1
    private var center = 0
    private var current = 0
    private var version = 0
    private var encoded = 0
    private var decoded = 0
    private var skipped = 0
    private var encodeUs = 0L
    private var decodeUs = 0L
    val jpegCount get() = history.count

    private external fun transcode(buffer: HardwareBuffer, jpeg: ByteArray?): ByteArray

    private inner class Frame(val w: Int, val h: Int, mapped: Boolean = false) : AutoCloseable {
        val slot = Probe.PreviewSlot(HardwareBuffer.create(w, h, HardwareBuffer.RGBA_8888, 1,
            if (mapped) sharedUsage else gpuUsage))
        var lossy = false
        var id = -1
        var fence: SyncFence? = null
        private val texture = IntArray(1)
        private val target = IntArray(1)

        init {
            try {
                GL.glGenTextures(1, texture, 0)
                check(graphics.bindBuffer(slot.buffer, texture[0], GL.GL_TEXTURE_2D))
                GL.glGenFramebuffers(1, target, 0)
                GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, target[0])
                GL.glFramebufferTexture2D(GL.GL_FRAMEBUFFER, GL.GL_COLOR_ATTACHMENT0, GL.GL_TEXTURE_2D, texture[0], 0)
                check(GL.glCheckFramebufferStatus(GL.GL_FRAMEBUFFER) == GL.GL_FRAMEBUFFER_COMPLETE)
            } catch (e: Exception) { close(); throw e }
        }

        fun write(frame: Int, input: StreamStripeGraphics.Target) {
            fence?.close()
            fence = null
            GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, target[0])
            graphics.copyFileFrame(input, w, h)
            fence = videoGpuFence(EGL14.eglGetCurrentDisplay())
            lossy = false
            id = frame
        }

        override fun close() {
            fence?.close()
            GL.glDeleteFramebuffers(1, target, 0)
            GL.glDeleteTextures(1, texture, 0)
            slot.close()
        }
    }

    private val frames = mutableListOf<Frame>()
    private val byId = android.util.SparseArray<Frame>()
    private val originals = mutableListOf<Frame>()
    private val fullBytes = width.toLong() * height * 4
    private var originalSlots = 4 // Четыре выходных буфера нужны и при выключенном кеше.
    val forwardLimit get() = if (w == width && h == height && capacity > 4) minOf(12, capacity / 2) else originalSlots - 2
    private var layer: VideoBufferLayer? = null
    private var visible: Frame? = null
    private var waiting = false
    private var size = android.util.Size(width, height)
    private var generation = 0
    private val executor = Executor { if (!handler.post(it)) LogManager.addLog("DEBUG", "video", "File commit after close") }
    private var w = width
    private var h = height
    var capacity = 0
        private set
    val used get() = (frames.size.toLong() + (if (spare != null || busy) 1 else 0)) * w * h * 4 + history.used + maxOf(0, originals.size - 4) * fullBytes
    val count get() = frames.size

    fun attach(parent: SurfaceControl?, surfaceWidth: Int, surfaceHeight: Int) {
        generation++
        layer?.close()
        layer = parent?.let { VideoBufferLayer(it, "File-frame", "file") }
        size = android.util.Size(surfaceWidth, surfaceHeight)
        visible = null
        waiting = false
    }

    fun configure(percent: Int, bytes: Long, cursor: Int, expanded: Boolean) {
        val nextW = (width * percent / 100).coerceAtLeast(1)
        val nextH = (height * percent / 100).coerceAtLeast(1)
        val mapped = HardwareBuffer.isSupported(nextW, nextH, HardwareBuffer.RGBA_8888, 1, sharedUsage)
        if (nextW != w || nextH != h || shared != mapped) {
            shared = mapped
            version++
            history.resize(0, cursor)
            spare?.close()
            spare = null
            frames.forEach { it.close() }
            frames.clear()
            byId.clear()
            w = nextW
            h = nextH
        }
        val pixels = w.toLong() * h * 4
        // Учитываем один сменный слот для CPU. При малом бюджете приоритет у мгновенного джога.
        val heap = Runtime.getRuntime()
        val free = heap.maxMemory() - heap.totalMemory() + heap.freeMemory() + history.used
        val jpeg = if (!expanded || !shared || failed || bytes < 10 * pixels) 0L else minOf(bytes / 2, heap.maxMemory() / 4, free / 2)
        val extra = extraOriginals(bytes, fullBytes, expanded && (w != width || h != height))
        originalSlots = 4 + extra
        while (originals.size > originalSlots) {
            val drop = victim(originals, cursor, cursor) ?: break
            originals.remove(drop)
            drop.close()
        }
        capacity = ((bytes - jpeg - extra * fullBytes) / pixels).toInt().coerceIn(0, 2048)
        // Если даже минимальное окно не помещается, работаем на четырёх выходных буферах.
        if (capacity < 4) capacity = 0
        history.resize(jpeg, cursor)
        if (jpeg == 0L) {
            spare?.close()
            spare = null
        } else if (spare == null && !busy) spare = Frame(w, h, true)
        if (jpeg > 0) capacity--
        while (frames.size > capacity) {
            val drop = frames.maxBy { kotlin.math.abs(it.id - cursor) }
            frames.remove(drop)
            byId.remove(drop.id)
            drop.close()
        }
        LogManager.addLog("INFO", "video", "File cache ${w}x$h RGBA limit=$bytes capacity=$capacity originals=$originalSlots shared=$shared jpeg=$jpeg held=$used")
    }

    fun has(id: Int) = byId[id] != null || originals.any { it.id == id }
    fun original(id: Int) = originals.any { it.id == id } || (w == width && h == height && byId[id]?.lossy == false)

    private fun victim(pool: List<Frame>, focus: Int, cursor: Int, protectUntil: Int = cursor): Frame? {
        var candidate: Frame? = null
        var distance = -1
        for (f in pool) {
            val d = kotlin.math.abs(f.id - focus)
            if (f.id !in cursor..maxOf(cursor, protectUntil) && f !== visible && d > distance && f.slot.acquire()) {
                f.slot.accept(null)
                distance = d
                candidate = f
            }
        }
        return candidate
    }

    private fun stats() {
        LogManager.addLog("INFO", "video", "File JPEG stored=$encoded restored=$decoded skipped=$skipped " +
            "frames=$jpegCount bytes=${history.used} encodeUs=${encodeUs / maxOf(1, encoded)} decodeUs=${decodeUs / maxOf(1, decoded)}")
    }

    // Слот не принадлежит ни L1, ни дисплею. Единственный worker ждёт GPU и пишет прямо в gralloc.
    private fun submit(frame: Frame, id: Int, data: ByteArray?) {
        val token = version
        busy = true
        spare = null
        jobs.post {
            val start = System.nanoTime()
            val result = runCatching {
                val fence = frame.fence
                if (fence != null && fence.isValid) check(fence.await(java.time.Duration.ofSeconds(1))) { "GPU fence timeout" }
                transcode(frame.slot.buffer, data)
            }
            val us = (System.nanoTime() - start) / 1000
            handler.post {
                busy = false
                val error = result.exceptionOrNull()
                when {
                    token != version || history.limit == 0L -> frame.close()
                    error != null -> {
                        LogManager.addLog("WARN", "video", "File JPEG disabled frame=$id decode=${data != null}: $error")
                        failed = true
                        history.resize(0, current)
                        frame.close()
                    }
                    else -> {
                        frame.fence?.close()
                        frame.fence = null
                        spare = frame
                        if (data == null) {
                            encoded++
                            encodeUs += us
                            history.add(id, result.getOrThrow(), current)
                        } else {
                            decoded++
                            decodeUs += us
                            installRestored(frame, id)
                        }
                        if ((encoded + decoded) % 120 == 0) stats()
                    }
                }
                wake()
            }
        }
    }

    private fun installRestored(frame: Frame, id: Int) {
        if (desired != id || has(id)) return
        val drop = if (frames.size < capacity) null else victim(frames, center, current) ?: return
        spare = drop
        frame.id = id
        frame.lossy = true
        replace(drop, frame, id)
        if (drop != null && eligible(drop)) submit(drop, drop.id, null)
    }

    private fun replace(drop: Frame?, frame: Frame, id: Int) {
        if (drop == null) frames.add(frame)
        else {
            byId.remove(drop.id)
            if (drop !== frame) frames[frames.indexOf(drop)] = frame
        }
        byId.put(id, frame)
    }

    private fun eligible(f: Frame) = !f.lossy && history.limit > 0 && history[f.id] == null

    fun restore(goal: Int, focus: Int, cursor: Int): Boolean {
        center = focus
        current = cursor
        desired = goal
        val data = history[goal] ?: return false
        if (!busy) submit(spare ?: Frame(w, h, true), goal, data)
        return true
    }

    // Все вызовы в FileGPU. Кадры между курсором и целью ещё понадобятся для показа.
    private fun outputSlot(id: Int, cursor: Int) = victim(originals, cursor, cursor, id - 1)

    fun canPrepare(id: Int, cursor: Int): Boolean {
        if (w == width && h == height && capacity > 0 && byId[id] == null) return true
        return originals.size < originalSlots || outputSlot(id, cursor) != null
    }

    fun save(id: Int, input: StreamStripeGraphics.Target, center: Int, cursor: Int, full: Boolean) {
        // Полное разрешение имеет приоритет над дополнительной копией для истории.
        if (full && !original(id) && (capacity == 0 || w != width || h != height || byId[id] != null)) {
            val output = if (originals.size < originalSlots) Frame(width, height).also { originals.add(it) } else outputSlot(id, cursor)
            output?.write(id, input)
        }
        if (byId[id] == null && capacity > 0) {
            val drop = if (frames.size < capacity) null else victim(frames, center, cursor)
            val frame = when {
                frames.size < capacity -> Frame(w, h, shared)
                drop == null -> null
                eligible(drop) && !busy -> (spare ?: Frame(w, h, true)).also { submit(drop, drop.id, null) }
                else -> {
                    if (eligible(drop)) skipped++
                    drop
                }
            }
            if (frame != null) {
                replace(drop, frame, id)
                frame.write(id, input)
            }
        }
        if (!has(id)) {
            val output = if (originals.size < originalSlots) Frame(width, height).also { originals.add(it) }
                else victim(originals, if (capacity == 0) center else cursor, cursor)
            output?.write(id, input)
        }
    }

    fun stop() {
        stats()
        version++
        history.resize(0, current)
        worker.quitSafely()
    }

    fun stopped() = !busy && !worker.isAlive

    fun showingOriginal(id: Int) = visible?.id == id && visible?.lossy == false && visible?.w == width && visible?.h == height

    fun show(id: Int): Boolean {
        val output = layer ?: return false
        val frame = originals.find { it.id == id } ?: byId[id] ?: return false
        if (visible === frame) return true
        if (waiting || !frame.slot.acquire()) return false
        val token = generation
        val commit = SurfaceControl.TransactionCommittedListener {
            if (token == generation) { waiting = false; wake() }
        }
        try {
            output.show(frame.slot, frame.fence, 0, executor, commit, id.toLong(), null, null, size.width, size.height)
        } catch (e: Exception) { frame.slot.accept(frame.fence); frame.fence = null; throw e }
        frame.fence?.close()
        frame.fence = null
        visible = frame
        waiting = true
        return true
    }

    override fun close() {
        spare?.close()
        attach(null, 0, 0)
        (frames + originals).forEach { it.close() }
        frames.clear()
        originals.clear()
    }
}

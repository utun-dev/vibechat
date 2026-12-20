package com.utun.chat.data

import android.hardware.SyncFence
import android.opengl.EGL14
import android.opengl.EGL15
import android.opengl.EGLDisplay
import android.opengl.EGLExt
import android.opengl.GLES20 as GL
import android.os.Build
import android.os.Handler
import android.view.SurfaceControl
import org.utunlab.cameragpu.Probe
import java.util.concurrent.Executor

/** Общий непрозрачный слой превью, трансляций и файлов. Все вызовы сериализует владелец.
 * Перед show взять слот через acquire. После apply только callback дисплея возвращает слот.
 * Commit разрешает следующую транзакцию. Переданный GPU fence закрывает вызывающий. */
@androidx.annotation.RequiresApi(33)
internal class VideoBufferLayer(private val parent: SurfaceControl, private val name: String, private val tag: String) : AutoCloseable {
    private val reports = Handler(android.os.Looper.getMainLooper())
    private var layer: SurfaceControl? = null
    private var transaction: SurfaceControl.Transaction? = null

    fun open() {
        if (layer != null) return
        val current = SurfaceControl.Builder().setName(name).setParent(parent).setOpaque(true).build()
        layer = current
        val tx = SurfaceControl.Transaction()
        transaction = tx
        tx.setLayer(current, 1).setVisibility(current, true)
        LogManager.addLog("INFO", "video", "$name direct display opened")
    }

    fun show(slot: Probe.PreviewSlot, fence: SyncFence?, transform: Int, executor: Executor,
             committed: SurfaceControl.TransactionCommittedListener, pts: Long, sample: DisplayTiming?,
             stats: StreamStats?, width: Int = 0, height: Int = 0) {
        open()
        val current = checkNotNull(layer)
        val tx = checkNotNull(transaction)
        val buffer = slot.buffer
        tx.traceDisplay(executor, reports, tag, pts, sample, stats)
        if (width > 0 && height > 0) {
            val turned = transform and SurfaceControl.BUFFER_TRANSFORM_ROTATE_90 != 0
            tx.setScale(current, width.toFloat() / (if (turned) buffer.height else buffer.width),
                height.toFloat() / (if (turned) buffer.width else buffer.height))
        }
        tx.setBuffer(current, buffer, fence, slot).setBufferTransform(current, transform)
            .addTransactionCommittedListener(executor, committed).apply()
    }

    override fun close() {
        val current = layer ?: return
        try { SurfaceControl.Transaction().use { it.reparent(current, null).apply() } }
        catch (e: RuntimeException) { LogManager.addLog("WARN", "video", "$name detach failed: $e") }
        finally { transaction?.close(); transaction = null; current.release(); layer = null }
    }
}

private fun SurfaceControl.Transaction.traceDisplay(executor: Executor, reports: Handler, tag: String, keyUs: Long, sample: DisplayTiming?,
                                                      counter: StreamStats?) {
    if (Build.VERSION.SDK_INT >= 36 && (sample != null || counter?.enabled == true || android.os.Trace.isEnabled())) {
        addTransactionCompletedListener(executor) { stats ->
            // При completion fence часто ещё не сигнализирован. Отложенное чтение не блокирует EGL.
            val latch = stats.latchTimeNanos
            if (latch > 0) sample?.latch = latch
            StreamFrameTrace.mark { "VC ${tag}Latch $keyUs $latch" }
            val present = stats.presentFence
            if (present == null) {
                if (sample != null) LogManager.addLog("WARN", "video", "$tag missing present fence ptsUs=$keyUs")
                return@addTransactionCompletedListener
            }
            if (!reports.postDelayed({
                present.use {
                    val ns = it.signalTime
                    if (ns > 0 && ns != SyncFence.SIGNAL_TIME_PENDING) {
                        sample?.present = ns
                        counter?.frame(StreamStats.Output.PRESENT, ns)
                    } else if (sample != null) LogManager.addLog("WARN", "video", "$tag present fence unavailable ptsUs=$keyUs signal=$ns")
                    StreamFrameTrace.mark { "VC ${tag}Present $keyUs $ns" }
                }
            }, 60)) {
                present.close()
                LogManager.addLog("WARN", "video", "$tag present report rejected ptsUs=$keyUs")
            }
        }
    }
}

private val VIDEO_FENCE_END = longArrayOf(EGL14.EGL_NONE.toLong())

@androidx.annotation.RequiresApi(33)
internal fun videoGpuFence(display: EGLDisplay): SyncFence {
    val sync = EGL15.eglCreateSync(display, EGLExt.EGL_SYNC_NATIVE_FENCE_ANDROID, VIDEO_FENCE_END, 0)
    check(sync != null && sync != EGL15.EGL_NO_SYNC) { "viewer fence creation failed EGL=${EGL14.eglGetError()}" }
    try {
        GL.glFlush()
        val result = EGLExt.eglDupNativeFenceFDANDROID(display, sync)
        if (result.isValid) return result
        result.close()
        error("viewer fence export failed EGL=${EGL14.eglGetError()}")
    } finally {
        if (!EGL15.eglDestroySync(display, sync)) LogManager.addLog("WARN", "video", "viewer fence destroy failed EGL=${EGL14.eglGetError()}")
    }
}

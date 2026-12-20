package com.utun.chat.data

import android.hardware.HardwareBuffer
import android.hardware.SyncFence
import android.opengl.EGLDisplay
import android.opengl.GLES20 as GL
import android.os.Handler
import android.util.Size
import android.view.SurfaceControl
import org.utunlab.cameragpu.Probe
import java.util.concurrent.Executor

/** Размер родителя меняется на UI-потоке. Буферы остаются в разрешении кодера. */
internal class StreamViewerWindow(val parent: SurfaceControl, width: Int, height: Int) {
    var stats: StreamStats? = null
    @Volatile var turn = false
    @Volatile var size = Size(width, height)
        private set
    fun resize(width: Int, height: Int) { size = Size(width, height) }
}

/** Один EGL-поток собирает кадр и передаёт композитору только последний готовый.
 * Commit разрешает следующую транзакцию. Повторную запись разрешает только release fence. */
@androidx.annotation.RequiresApi(33)
internal class StreamViewerFrames(
    private val window: StreamViewerWindow, private val display: EGLDisplay, handler: Handler, private val wake: () -> Unit
) : AutoCloseable {
    private val buffers = ArrayList<Probe.PreviewSlot>(4)
    private val textures = IntArray(4)
    private val targets = IntArray(textures.size)
    private var writing = -1
    private var ready: Probe.PreviewSlot? = null
    private var fence: SyncFence? = null
    private val layer = VideoBufferLayer(window.parent, "Stream-frame", "view")
    private var committing = false
    private var closed = false
    private val executor = Executor { if (!handler.post(it)) LogManager.videoTrace("viewer commit after stop") }
    private val committed = SurfaceControl.TransactionCommittedListener {
        if (!closed) {
            if (android.os.Build.VERSION.SDK_INT < 36) window.stats?.frame(StreamStats.Output.COMMIT)
            committing = false
            if (ready != null) wake()
        }
    }

    fun open(graphics: StreamStripeGraphics, width: Int, height: Int) {
        val usage = HardwareBuffer.USAGE_GPU_COLOR_OUTPUT or HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or
            HardwareBuffer.USAGE_COMPOSER_OVERLAY
        GL.glGenTextures(textures.size, textures, 0)
        GL.glGenFramebuffers(targets.size, targets, 0)
        for (i in textures.indices) {
            val buffer = HardwareBuffer.create(width, height, HardwareBuffer.RGBA_8888, 1, usage)
            buffers.add(Probe.PreviewSlot(buffer))
            check(graphics.bindBuffer(buffer, textures[i], GL.GL_TEXTURE_2D)) { "viewer RGBA import failed slot=$i" }
            GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, targets[i])
            GL.glFramebufferTexture2D(GL.GL_FRAMEBUFFER, GL.GL_COLOR_ATTACHMENT0, GL.GL_TEXTURE_2D, textures[i], 0)
            check(GL.glCheckFramebufferStatus(GL.GL_FRAMEBUFFER) == GL.GL_FRAMEBUFFER_COMPLETE) { "viewer framebuffer incomplete slot=$i" }
        }
        GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, 0)
        // Проверяем экспорт fence до первого кадра, пока ещё можно перейти на EGL-окно.
        videoGpuFence(display).close()
        layer.open()
        LogManager.addLog("INFO", "video", "viewer whole frames ${width}x$height buffers=${buffers.size} pendingLimit=1")
    }

    fun begin(): Boolean {
        // После обрыва предыдущего кадра все области того же FBO будут перезаписаны.
        if (writing < 0) writing = buffers.indexOfFirst { it.acquire() }
        if (writing < 0) return false
        GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, targets[writing])
        // Содержимое предыдущего кадра не нужно загружать в тайлы.
        GL.glClear(GL.GL_COLOR_BUFFER_BIT)
        return true
    }

    fun discard() {
        ready?.accept(fence)
        ready = null
        fence = null
    }

    fun finish() {
        discard()
        fence = videoGpuFence(display)
        ready = buffers[writing]
        writing = -1
    }

    fun submit(pts: Long, rotation: Int, sample: DisplayTiming?): Boolean {
        if (committing) return false
        val slot = ready ?: return false
        val size = window.size
        val turn = when ((rotation + if (window.turn) 90 else 0) % 360) {
            90 -> SurfaceControl.BUFFER_TRANSFORM_ROTATE_90
            180 -> SurfaceControl.BUFFER_TRANSFORM_ROTATE_180
            270 -> SurfaceControl.BUFFER_TRANSFORM_ROTATE_270
            else -> 0
        }
        layer.show(slot, fence, turn, executor, committed, pts, sample, window.stats, size.width, size.height)
        committing = true
        fence?.close()
        fence = null
        ready = null
        return true
    }

    override fun close() {
        closed = true
        fence?.close()
        layer.close()
        GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, 0)
        GL.glDeleteFramebuffers(targets.size, targets, 0)
        GL.glDeleteTextures(textures.size, textures, 0)
        buffers.forEach { it.close() }
    }


}

package com.utun.chat.data

import android.graphics.SurfaceTexture
import android.opengl.EGL14
import android.opengl.EGLConfig
import android.opengl.EGLContext
import android.opengl.EGLDisplay
import android.opengl.EGLSurface
import android.opengl.GLES11Ext
import android.opengl.GLES20 as GL
import android.os.Handler
import android.view.Surface
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Один EGL worker владеет окном и OES-текстурами декодеров. Пишет полосы в окно или в буфер композитора без readback. */
internal class StreamStripeGraphics(private var surface: Surface?, private val gate: StreamVideoSurfaceGate?) : AutoCloseable {
    private var display: EGLDisplay = EGL14.EGL_NO_DISPLAY
    private var context: EGLContext = EGL14.EGL_NO_CONTEXT
    // У каждой полосы собственная Surface. На Android 8–9 основное окно — отключаемое превью.
    private val extraWindows = mutableListOf<Pair<Surface, EGLSurface>>()
    private var window: EGLSurface = EGL14.EGL_NO_SURFACE
    private var pbuffer: EGLSurface = EGL14.EGL_NO_SURFACE
    private var config: EGLConfig? = null
    private var program = 0
    private var position = -1
    private var uv = -1
    private var matrix = -1
    private val dimensions = IntArray(2)
    private val quad = ByteBuffer.allocateDirect(64).order(ByteOrder.nativeOrder()).asFloatBuffer()

    open class Texture(val name: Int) : AutoCloseable {
        val transform = FloatArray(16)
        override fun close() = GL.glDeleteTextures(1, intArrayOf(name), 0)
    }

    class Target(name: Int, val texture: SurfaceTexture, val input: Surface) : Texture(name) {
        fun latch() { texture.updateTexImage(); texture.getTransformMatrix(transform) }
        override fun close() {
            texture.setOnFrameAvailableListener(null)
            input.release(); texture.release()
            super.close()
        }
    }

    external fun bindBuffer(buffer: android.hardware.HardwareBuffer, texture: Int, target: Int = GLES11Ext.GL_TEXTURE_EXTERNAL_OES): Boolean

    private var viewer: StreamViewerFrames? = null
    val bufferedViewer get() = viewer != null

    fun configureViewer(frame: StreamVideoPlayback.Frame, handler: Handler, wake: () -> Unit) {
        val window = gate?.viewer ?: return
        if (android.os.Build.VERSION.SDK_INT < 33) return
        withSurface {
            val pool = StreamViewerFrames(window, display, handler, wake)
            try {
                dimensions[0] = frame.width
                dimensions[1] = frame.height
                pool.open(this, dimensions[0], dimensions[1])
                viewer = pool
            } catch (e: RuntimeException) {
                pool.close()
                LogManager.addLog("WARN", "video", "viewer using EGL whole frames: $e")
            }
        }
    }

    fun beginViewer() = viewer?.begin() == true
    fun submitViewer(pts: Long, rotation: Int, sample: DisplayTiming?): Boolean {
        var sent = false
        withSurface { sent = checkNotNull(viewer).submit(pts, rotation, sample) }
        return sent
    }
    fun discardViewer() { viewer?.discard() }
    fun resetViewer() { viewer?.close(); viewer = null }

    fun open(recording: Boolean = false): Boolean {
        if (surface != null) return withSurface { openWindow(recording) }
        openWindow(recording)
        return true
    }

    private fun openWindow(recording: Boolean) {
        display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
        val version = IntArray(2)
        egl(EGL14.eglInitialize(display, version, 0, version, 1), "initialize")
        val conf = arrayOfNulls<EGLConfig>(1); val size = IntArray(1); val end = intArrayOf(EGL14.EGL_NONE)
        val types = EGL14.EGL_WINDOW_BIT or if (surface == null) EGL14.EGL_PBUFFER_BIT else 0
        val attrs = intArrayOf(EGL14.EGL_SURFACE_TYPE, types, EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
            EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_ALPHA_SIZE, 8) +
            if (recording) intArrayOf(0x3142, 1, EGL14.EGL_NONE) else end // EGL_RECORDABLE_ANDROID
        egl(EGL14.eglChooseConfig(display, attrs, 0, conf, 0, 1, size, 0) && size[0] == 1, "choose config")
        config = checkNotNull(conf[0])
        context = EGL14.eglCreateContext(display, config, EGL14.EGL_NO_CONTEXT,
            intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE), 0)
        egl(context != EGL14.EGL_NO_CONTEXT, "create context")
        if (surface == null) {
            pbuffer = EGL14.eglCreatePbufferSurface(display, config, intArrayOf(EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE), 0)
            egl(pbuffer != EGL14.EGL_NO_SURFACE && EGL14.eglMakeCurrent(display, pbuffer, pbuffer, context), "make pbuffer current")
        } else {
            window = EGL14.eglCreateWindowSurface(display, config, surface, end, 0)
            egl(window != EGL14.EGL_NO_SURFACE && EGL14.eglMakeCurrent(display, window, window, context), "make window current")
        }
        program = GL.glCreateProgram()
        val vertex = shader(GL.GL_VERTEX_SHADER, "attribute vec2 p,t; uniform mat4 m; varying vec2 uv; " +
            "void main(){ gl_Position=vec4(p,0.,1.); uv=(m*vec4(t,0.,1.)).xy; }")
        val fragment = shader(GL.GL_FRAGMENT_SHADER, "#extension GL_OES_EGL_image_external : require\n" +
            "precision mediump float; uniform samplerExternalOES s; varying vec2 uv; void main(){ gl_FragColor=texture2D(s,uv); }")
        GL.glAttachShader(program, vertex); GL.glAttachShader(program, fragment); GL.glLinkProgram(program)
        GL.glDeleteShader(vertex); GL.glDeleteShader(fragment)
        GL.glGetProgramiv(program, GL.GL_LINK_STATUS, size, 0)
        check(size[0] != 0) { "Stripe shader link: ${GL.glGetProgramInfoLog(program)}" }
        GL.glUseProgram(program)
        position = GL.glGetAttribLocation(program, "p"); uv = GL.glGetAttribLocation(program, "t")
        matrix = GL.glGetUniformLocation(program, "m")
        GL.glUniform1i(GL.glGetUniformLocation(program, "s"), 0)
        GL.glEnableVertexAttribArray(position); GL.glEnableVertexAttribArray(uv)
    }

    /** Только камера: OES и контекст остаются на pbuffer при замене окна превью. */
    fun attach(next: Surface?) {
        egl(EGL14.eglMakeCurrent(display, pbuffer, pbuffer, context), "detach preview")
        if (window != EGL14.EGL_NO_SURFACE) egl(EGL14.eglDestroySurface(display, window), "destroy preview")
        window = EGL14.EGL_NO_SURFACE; surface = null
        if (next == null) return
        window = EGL14.eglCreateWindowSurface(display, config, next, intArrayOf(EGL14.EGL_NONE), 0)
        egl(window != EGL14.EGL_NO_SURFACE && EGL14.eglMakeCurrent(display, window, window, context), "attach preview")
        surface = next
    }

    private fun textureName(): Int {
        val names = IntArray(1); GL.glGenTextures(1, names, 0)
        val name = names[0]; check(name != 0) { "Stripe texture allocation failed" }
        val external = GLES11Ext.GL_TEXTURE_EXTERNAL_OES
        GL.glBindTexture(external, name)
        GL.glTexParameteri(external, GL.GL_TEXTURE_MIN_FILTER, GL.GL_LINEAR)
        GL.glTexParameteri(external, GL.GL_TEXTURE_MAG_FILTER, GL.GL_LINEAR)
        GL.glTexParameteri(external, GL.GL_TEXTURE_WRAP_S, GL.GL_CLAMP_TO_EDGE)
        GL.glTexParameteri(external, GL.GL_TEXTURE_WRAP_T, GL.GL_CLAMP_TO_EDGE)
        return name
    }

    // У HardwareBuffer первая строка сверху, а начало координат GL снизу.
    fun cameraTexture() = Texture(textureName()).apply {
        android.opengl.Matrix.setIdentityM(transform, 0)
        transform[5] = -1f
        transform[13] = 1f
    }

    fun target(width: Int, height: Int, handler: Handler, ready: () -> Unit): Target {
        val name = textureName()
        var image: SurfaceTexture? = null
        try {
            val texture = SurfaceTexture(name); image = texture
            texture.setDefaultBufferSize(width, height)
            texture.setOnFrameAvailableListener({ ready() }, handler)
            return Target(name, texture, Surface(texture))
        } catch (e: Exception) {
            image?.release(); GL.glDeleteTextures(1, intArrayOf(name), 0); throw e
        }
    }

    /** Копирование OES в текущий FBO файлового кеша. У HardwareBuffer строка 0 сверху. */
    fun copyFileFrame(source: Target, width: Int, height: Int) {
        GL.glViewport(0, 0, width, height)
        GL.glUseProgram(program)
        GL.glActiveTexture(GL.GL_TEXTURE0)
        GL.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, source.name)
        GL.glUniformMatrix4fv(matrix, 1, false, source.transform, 0)
        quad.clear()
        vertex(-1f, -1f, 0f, 1f, 0)
        vertex(1f, -1f, 1f, 1f, 0)
        vertex(-1f, 1f, 0f, 0f, 0)
        vertex(1f, 1f, 1f, 0f, 0)
        quad.position(0)
        GL.glVertexAttribPointer(position, 2, GL.GL_FLOAT, false, 16, quad)
        quad.position(2)
        GL.glVertexAttribPointer(uv, 2, GL.GL_FLOAT, false, 16, quad)
        GL.glDrawArrays(GL.GL_TRIANGLE_STRIP, 0, 4)
        check(GL.glGetError() == GL.GL_NO_ERROR) { "File cache draw failed" }
    }

    fun addEncoder(output: Surface) {
        val next = EGL14.eglCreateWindowSurface(display, config, output, intArrayOf(EGL14.EGL_NONE), 0)
        egl(next != EGL14.EGL_NO_SURFACE, "create encoder window")
        extraWindows.add(output to next)
    }

    fun draw(height: Int, rotation: Int, parts: List<Pair<StreamStripe, Texture>>, presentationNs: Long = 0, lane: Int = 0,
             corners: FloatArray? = null, finish: Boolean = true): Boolean = withSurface(lane) {
        val destination = if (lane == 0) window else extraWindows[lane - 1].second
        if (extraWindows.isNotEmpty()) egl(EGL14.eglMakeCurrent(display, destination, destination, context), "select encoder $lane")
        if (viewer == null) egl(EGL14.eglQuerySurface(display, destination, EGL14.EGL_WIDTH, dimensions, 0) &&
            EGL14.eglQuerySurface(display, destination, EGL14.EGL_HEIGHT, dimensions, 1), "query window")
        GL.glViewport(0, 0, dimensions[0], dimensions[1]); GL.glUseProgram(program); GL.glActiveTexture(GL.GL_TEXTURE0)
        // SurfaceControl повернёт готовый буфер целиком. В обычном EGL-окне поворачиваем вершины.
        val angle = if (viewer != null) 0 else if (gate?.viewer?.turn == true) (rotation + 90) % 360 else rotation
        for ((stripe, target) in parts) {
            val top = 1f - 2f * stripe.top / height; val bottom = 1f - 2f * (stripe.top + stripe.height) / height
            quad.clear()
            if (corners == null) {
                vertex(-1f, bottom, 0f, 0f, angle); vertex(1f, bottom, 1f, 0f, angle)
                vertex(-1f, top, 0f, 1f, angle); vertex(1f, top, 1f, 1f, angle)
            } else {
                // Та же геометрия, что у TextureView, в координатах GL с началом внизу.
                corner(corners, 6, 0f, 0f); corner(corners, 4, 1f, 0f)
                corner(corners, 0, 0f, 1f); corner(corners, 2, 1f, 1f)
            }
            GL.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, target.name); GL.glUniformMatrix4fv(matrix, 1, false, target.transform, 0)
            quad.position(0); GL.glVertexAttribPointer(position, 2, GL.GL_FLOAT, false, 16, quad)
            quad.position(2); GL.glVertexAttribPointer(uv, 2, GL.GL_FLOAT, false, 16, quad)
            GL.glDrawArrays(GL.GL_TRIANGLE_STRIP, 0, 4)
        }
        check(GL.glGetError() == GL.GL_NO_ERROR) { "Stripe composition GL error" }
        viewer?.let {
            if (finish) it.finish()
            return@withSurface
        }
        if (presentationNs != 0L) egl(android.opengl.EGLExt.eglPresentationTimeANDROID(display, destination, presentationNs), "presentation timestamp")
        egl(EGL14.eglSwapBuffers(display, destination), "swap window")
    }

    private fun corner(points: FloatArray, index: Int, u: Float, v: Float) {
        quad.put(2f * points[index] - 1f).put(1f - 2f * points[index + 1]).put(u).put(v)
    }

    private fun vertex(x: Float, y: Float, u: Float, v: Float, rotation: Int) {
        when (rotation) { 90 -> quad.put(y).put(-x); 180 -> quad.put(-x).put(-y); 270 -> quad.put(-y).put(x); else -> quad.put(x).put(y) }
        // В HardwareBuffer нулевая строка сверху. Инвертируем Y после поворота.
        if (viewer != null) {
            val i = quad.position() - 1
            quad.put(i, -quad.get(i))
        }
        quad.put(u).put(v)
    }

    private fun withSurface(lane: Int = 0, block: () -> Unit): Boolean {
        val surface = if (lane == 0) surface ?: return false else extraWindows[lane - 1].first
        if (gate != null) {
            var completed = false
            gate.submit { if (surface.isValid) { block(); completed = true } }
            return completed
        }
        if (!surface.isValid) return false
        block(); return true
    }

    override fun close() {
        if (display == EGL14.EGL_NO_DISPLAY) return
        if (program != 0) { GL.glDeleteProgram(program); program = 0 }
        EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT)
        extraWindows.forEach { EGL14.eglDestroySurface(display, it.second) }
        extraWindows.clear()
        if (window != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, window)
        if (pbuffer != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, pbuffer)
        if (context != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(display, context)
        EGL14.eglTerminate(display); EGL14.eglReleaseThread()
        display = EGL14.EGL_NO_DISPLAY
    }

    private fun shader(type: Int, code: String): Int {
        val id = GL.glCreateShader(type); GL.glShaderSource(id, code); GL.glCompileShader(id)
        val result = IntArray(1); GL.glGetShaderiv(id, GL.GL_COMPILE_STATUS, result, 0)
        check(result[0] != 0) { "Stripe shader compile: ${GL.glGetShaderInfoLog(id)}" }
        return id
    }

    private fun egl(ok: Boolean, step: String) { check(ok) { "Stripe EGL $step code=0x${EGL14.eglGetError().toString(16)}" } }
}

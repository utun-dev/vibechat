package com.utun.chat.data

import android.hardware.HardwareBuffer
import android.opengl.EGL14
import android.opengl.GLES20 as GL
import android.os.*
import android.view.*
import android.util.Log
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.*
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.viewinterop.AndroidView
import org.utunlab.cameragpu.Probe
import java.nio.ByteBuffer
import java.util.concurrent.Executor

/** Только отдельный debug APK. Синтетический джог 60 Гц по 12 подготовленным кадрам 720p. */
@androidx.annotation.RequiresApi(33)
class FileDisplayProbe : ComponentActivity(), SurfaceHolder.Callback {
    private lateinit var screen: SurfaceView
    private val worker = HandlerThread("DisplayProbe").apply { start() }
    private val gpu = Handler(worker.looper)
    private var phase by mutableIntStateOf(-1)
    private var running = false
    private var sample = 0
    private var start = 0L
    private val overlay = 120
    private val frames = 6 * overlay
    private var blocked = false
    private val trace = Array(frames) { StreamFrameTrace.Frame(it.toLong(), "probe", 1, 0) }
    private val events = LongArray(frames)
    private val submitted = LongArray(frames)
    private val graphics = StreamStripeGraphics(null, null)
    private val buffers = mutableListOf<Probe.PreviewSlot>()
    private val textures = IntArray(16)
    private val targets = IntArray(16)
    private val yuv = IntArray(24)
    private val programs = IntArray(2)
    private var output: VideoBufferLayer? = null
    private val executor = Executor { gpu.post(it) }
    private val committed = SurfaceControl.TransactionCommittedListener { blocked = false }
    private val width = 1280
    private val height = 720

    private var file: FilePlayback? = null
    private var fileTest = false
    private var preview: RawPreviewLayer? = null

    // Синтетический жест проходит через тот же обработчик Compose, что и касание.
    private fun pinch() {
        val view = window.decorView
        val down = android.os.SystemClock.uptimeMillis()
        val fingers = Array(2) { i -> android.view.MotionEvent.PointerProperties().apply {
            id = i
            toolType = android.view.MotionEvent.TOOL_TYPE_FINGER
        } }
        fun send(action: Int, count: Int, distance: Float) {
            val points = Array(count) { i -> android.view.MotionEvent.PointerCoords().apply {
                x = view.width * (.5f + (if (i == 0) -distance else distance))
                y = view.height * .4f
                pressure = 1f
                size = 1f
            } }
            val event = android.view.MotionEvent.obtain(down, android.os.SystemClock.uptimeMillis(), action, count,
                fingers, points, 0, 0, 1f, 1f, 0, 0, android.view.InputDevice.SOURCE_TOUCHSCREEN, 0)
            try { dispatchTouchEvent(event) } finally { event.recycle() }
        }
        send(android.view.MotionEvent.ACTION_DOWN, 1, .3f)
        send(android.view.MotionEvent.ACTION_POINTER_DOWN or (1 shl 8), 2, .3f)
        for (i in 1..10) send(android.view.MotionEvent.ACTION_MOVE, 2, .3f - .025f * i)
        send(android.view.MotionEvent.ACTION_POINTER_UP or (1 shl 8), 2, .05f)
        send(android.view.MotionEvent.ACTION_UP, 1, .05f)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        System.loadLibrary("utun")
        if (intent.getBooleanExtra("ui", false)) {
            val provider = ConfigProvider(applicationContext)
            if (intent.getBooleanExtra("pinch", false)) window.decorView.postDelayed({ pinch() }, 7500)
            setContent {
                com.utun.chat.ui.theme.VibeChatTheme {
                    com.utun.chat.ui.screens.FilePlayerScreen(java.io.File(filesDir, "probe.mp4").absolutePath,
                        { finish() }, {}, { _, _ -> Log.e("FileDisplay", "UI fallback"); finish() }, provider, { AutoCloseable {} })
                }
            }
            return
        }
        fileTest = intent.getBooleanExtra("file", false)
        screen = SurfaceView(this)
        screen.holder.addCallback(this)
        setContent {
            Box(Modifier.fillMaxSize()) {
                AndroidView({ screen }, Modifier.fillMaxSize())
                Canvas(Modifier.fillMaxSize()) {
                    val n = phase
                    if (n >= 0) {
                        drawRect(Color.Black.copy(alpha = .55f), Offset(0f, size.height * .76f))
                        for (i in 0..60) {
                            val x = (i - n % 6 / 6f) * size.width / 60
                            drawLine(Color.White, Offset(x, size.height * .9f), Offset(x, size.height * .85f), 2f)
                        }
                        drawCircle(Color.Cyan, 12f, Offset(size.width * .5f, size.height * .85f))
                    }
                }
            }
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        if (fileTest) return
        running = true
        gpu.post {
            try {
                output = VideoBufferLayer(screen.surfaceControl, "Probe-frame", "probe")
                if (intent.getBooleanExtra("preview", false)) preview = RawPreviewLayer(screen.surfaceControl, 0, true)
                initCache()
                runOnUiThread { start = System.nanoTime(); next() }
            } catch (e: Throwable) { fail(e) }
        }
    }

    private fun next() {
        if (!running) return
        val n = sample++
        if (n == frames) {
            gpu.postDelayed({ report() }, 500)
            return
        }
        events[n] = System.nanoTime()
        phase = if (n / overlay % 2 == 1) n else -1
        gpu.post {
            try { render(n) } catch (e: Throwable) { fail(e) }
        }
        screen.postDelayed({ next() }, ((start + sample * 1_000_000_000L / 60 - System.nanoTime()) / 1_000_000).coerceIn(1, 17))
    }

    private fun fail(e: Throwable) {
        Log.e("FileDisplay", "failed", e)
        runOnUiThread { finish() }
    }

    private fun report() {
        for (i in events.indices) {
            val t = trace[i]
            Log.i("FileDisplay", "sample,$i,${events[i]},${submitted[i]},${t.latch},${t.present}")
        }
        Log.i("FileDisplay", "complete")
        runOnUiThread { finish() }
    }

    private fun shader(type: Int, code: String): Int {
        val id = GL.glCreateShader(type)
        GL.glShaderSource(id, code)
        GL.glCompileShader(id)
        val ok = IntArray(1)
        GL.glGetShaderiv(id, GL.GL_COMPILE_STATUS, ok, 0)
        check(ok[0] == 1) { GL.glGetShaderInfoLog(id) }
        return id
    }

    private fun initCache() {
        graphics.open()
        GL.glGenTextures(textures.size, textures, 0)
        GL.glGenFramebuffers(targets.size, targets, 0)
        GL.glGenTextures(yuv.size, yuv, 0)
        for (i in textures.indices) {
            val usage = HardwareBuffer.USAGE_GPU_COLOR_OUTPUT or HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_COMPOSER_OVERLAY
            val b = HardwareBuffer.create(width, height, HardwareBuffer.RGBA_8888, 1, usage)
            buffers.add(Probe.PreviewSlot(b))
            check(graphics.bindBuffer(b, textures[i], GL.GL_TEXTURE_2D))
            params()
            GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, targets[i])
            GL.glFramebufferTexture2D(GL.GL_FRAMEBUFFER, GL.GL_COLOR_ATTACHMENT0, GL.GL_TEXTURE_2D, textures[i], 0)
            check(GL.glCheckFramebufferStatus(GL.GL_FRAMEBUFFER) == GL.GL_FRAMEBUFFER_COMPLETE)
            val v = (90 + i * 6) / 255f
            GL.glClearColor(v, v, v, 1f)
            GL.glClear(GL.GL_COLOR_BUFFER_BIT)
        }
        for (i in yuv.indices) {
            val luma = i % 2 == 0
            val w = if (luma) width else width / 2
            val h = if (luma) height else height / 2
            val fmt = if (luma) GL.GL_LUMINANCE else GL.GL_LUMINANCE_ALPHA
            val data = ByteArray(w * h * (if (luma) 1 else 2)) { if (luma) (90 + i * 3).toByte() else 128.toByte() }
            GL.glBindTexture(GL.GL_TEXTURE_2D, yuv[i])
            params()
            GL.glTexImage2D(GL.GL_TEXTURE_2D, 0, fmt, w, h, 0, fmt, GL.GL_UNSIGNED_BYTE, ByteBuffer.wrap(data))
        }
        for (i in programs.indices) {
            val program = GL.glCreateProgram()
            programs[i] = program
            val vertex = shader(GL.GL_VERTEX_SHADER, "attribute vec2 p;varying vec2 uv;void main(){uv=(p+1.)*.5;gl_Position=vec4(p,0.,1.);}")
            val body = if (i == 0) "gl_FragColor=texture2D(y,uv);" else
                "vec2 c=texture2D(chroma,uv).ra-.5;gl_FragColor=vec4(vec3(texture2D(y,uv).r)+vec3(1.5748*c.y,-.1873*c.x-.4681*c.y,1.8556*c.x),1.);"
            val frag = shader(GL.GL_FRAGMENT_SHADER, "precision mediump float;varying vec2 uv;uniform sampler2D y,chroma;void main(){$body}")
            GL.glAttachShader(program, vertex)
            GL.glAttachShader(program, frag)
            GL.glBindAttribLocation(program, 0, "p")
            GL.glLinkProgram(program)
            GL.glDeleteShader(vertex)
            GL.glDeleteShader(frag)
            GL.glUseProgram(program)
            GL.glUniform1i(GL.glGetUniformLocation(program, "chroma"), 1)
        }
        GL.glViewport(0, 0, width, height)
        GL.glEnableVertexAttribArray(0)
        GL.glVertexAttribPointer(0, 2, GL.GL_FLOAT, false, 0, quad)
        GL.glFinish()
        check(GL.glGetError() == GL.GL_NO_ERROR)
        Log.i("FileDisplay", "ready gpu=${GL.glGetString(GL.GL_RENDERER)}")
    }

    private val quad = ByteBuffer.allocateDirect(32).order(java.nio.ByteOrder.nativeOrder()).asFloatBuffer().apply {
        put(floatArrayOf(-1f,-1f, 1f,-1f, -1f,1f, 1f,1f))
        position(0)
    }

    private fun params() {
        for (p in intArrayOf(GL.GL_TEXTURE_MIN_FILTER, GL.GL_TEXTURE_MAG_FILTER)) GL.glTexParameteri(GL.GL_TEXTURE_2D, p, GL.GL_LINEAR)
        for (p in intArrayOf(GL.GL_TEXTURE_WRAP_S, GL.GL_TEXTURE_WRAP_T)) GL.glTexParameteri(GL.GL_TEXTURE_2D, p, GL.GL_CLAMP_TO_EDGE)
    }

    private fun render(n: Int) {
        val layer = output ?: return
        if (blocked) return
        val mode = if (preview == null) n / (2 * overlay) else 0
        val src = n % 12
        val dst = if (mode == 0) src else 12 + n % 4
        val slot = buffers[dst]
        if (!slot.acquire()) return
        val fence = if (mode == 0) null else {
            GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, targets[dst])
            GL.glUseProgram(programs[mode - 1])
            if (mode == 2) {
                GL.glActiveTexture(GL.GL_TEXTURE1)
                GL.glBindTexture(GL.GL_TEXTURE_2D, yuv[2 * src + 1])
            }
            GL.glActiveTexture(GL.GL_TEXTURE0)
            GL.glBindTexture(GL.GL_TEXTURE_2D, if (mode == 1) textures[src] else yuv[2 * src])
            GL.glDrawArrays(GL.GL_TRIANGLE_STRIP, 0, 4)
            check(GL.glGetError() == 0)
            videoGpuFence(EGL14.eglGetCurrentDisplay())
        }
        val raw = preview
        if (raw != null) raw.show(slot, executor, committed, n.toLong(), trace[n], null)
        else fence.use { layer.show(slot, it, 0, executor, committed, n.toLong(), trace[n], null, screen.width, screen.height) }
        submitted[n] = System.nanoTime()
        blocked = true
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (!fileTest) return
        if (file == null) {
            val path = java.io.File(filesDir, "probe.mp4").absolutePath
            val engine = FilePlayback(path, VideoFileMetadata().use { it.read(path) },
                getSystemService(android.app.ActivityManager::class.java), { finish() }, { _, _ ->
                    Log.e("FileDisplay", "Unexpected fallback")
                    finish()
                }, { AutoCloseable {} })
            file = engine
            if (intent.getBooleanExtra("audio", false)) {
                val mode = intent.getIntExtra("sound", 2)
                val percent = intent.getIntExtra("percent", 50)
                Log.i("FileDisplay", "Audio test mode=$mode percent=$percent")
                engine.open(128, percent)
                engine.mode(true)
                engine.sound(mode)
                engine.surface(screen.surfaceControl, width, height)
                fun at(ms: Long, action: () -> Unit) {
                    screen.postDelayed({ if (file === engine) action() }, ms)
                }
                if (intent.getBooleanExtra("gestures", false)) {
                    // Серии коротких бросков с новым захватом до конца 600-мс возврата.
                    fun fling(start: Long, delta: Float) {
                        at(start) { engine.beginJog() }
                        for (i in 1..10) at(start + 16 * i) { engine.jog(delta) }
                        at(start + 165) { engine.endJog() }
                    }
                    at(1500) { engine.rate(3f) }
                    at(3900) { engine.rate(.65f) }
                    for (n in 0..9) fling(4300L + n * 430, if (n % 3 == 2) -2.6f else 2f)
                    for (i in 0..2) {
                        val t = 9400L + i * 3200L
                        at(t) { engine.rate(-3f) }
                        fling(t + 570, -3f)
                        for (n in 1..56) at(t + 1250 + n * 6) { engine.rate(-3f + n * (6f / 56)) }
                    }
                    at(19300) { engine.rate(-2f) }
                    at(21200) { engine.rate(2f) }
                    at(26700) {
                        Log.i("FileDisplay", "Gesture test done ${engine.state.value}")
                        engine.close()
                        finish()
                    }
                    return
                }
                at(1800) { engine.rate(2f) }
                at(5100) { engine.rate(3f) }
                at(8300) { engine.rate(2f) }
                at(8700) { engine.beginJog() }
                for (i in 1..36) at(8700 + i * 17L) { engine.jog(if (i <= 24) -1.5f else .7f) }
                at(9340) { engine.endJog() }
                val reverse = intent.getBooleanExtra("reverse", false)
                at(11300) { engine.rate(if (reverse) -3f else -1f) }
                at(if (reverse) 15300 else 12500) { engine.rate(if (reverse) 2f else 3f) }
                at(if (reverse) 21300 else 15100) {
                    Log.i("FileDisplay", "Audio done ${engine.state.value}")
                    engine.close()
                    finish()
                }
                return
            }
            if (intent.getBooleanExtra("scratch", false)) {
                engine.open(128, 50)
                engine.mode(true)
                engine.sound(1)
                engine.surface(screen.surfaceControl, width, height)
                for (i in 1..470) screen.postDelayed({
                    if (file === engine) when (i) {
                        100, 280 -> engine.beginJog()
                        in 101..118 -> engine.jog(1.2f)
                        in 281..298 -> engine.jog(-.75f)
                        119, 299 -> engine.endJog()
                        470 -> { engine.close(); finish() }
                    }
                }, i * 17L)
                return
            }
            if (intent.getBooleanExtra("cache", false)) {
                engine.open(intent.getIntExtra("mb", 128), intent.getIntExtra("percent", 100))
                engine.mode(true)
                engine.surface(screen.surfaceControl, width, height)
                for (i in 1..460) screen.postDelayed({
                    if (file === engine) {
                        val state = engine.state.value
                        if (i % 20 == 0) Log.i("FileDisplay", "cache $i $state")
                        if (state.dragging && state.lastUs <= state.firstUs) Log.e("FileDisplay", "Gap at $i $state")
                        if ((i == 350 || i == 460) && !state.originalShown) Log.e("FileDisplay", "No refinement at $i $state")
                        when (i) {
                            240 -> { engine.toggle(); engine.beginJog() }
                            in 241..320 -> engine.jog(-10f)
                            321 -> engine.endJog()
                            350 -> engine.beginJog()
                            in 351..430 -> engine.jog(10f)
                            431 -> engine.endJog()
                            460 -> { engine.close(); finish() }
                        }
                    }
                }, i * 17L)
                return
            }
            engine.open(64, 50)
            val ui = Handler(mainLooper)
            var beforeDrag = -1
            for (i in 1..36) ui.postDelayed({
                if (file === engine) {
                    Log.i("FileDisplay", "step $i ${engine.state.value}")
                    when (i) {
                        4 -> {
                            engine.mode(true)
                            beforeDrag = engine.state.value.shown
                            // Частые события ползунка не должны сбрасывать интервал между кадрами.
                            for (j in 1..80) ui.postDelayed({
                                if (file === engine) engine.rate(1f + j * .01f)
                            }, j * 5L)
                        }
                        6 -> {
                            val shown = engine.state.value.shown
                            if (beforeDrag >= 0 && shown <= beforeDrag) Log.e("FileDisplay", "Speed drag stalled frame=$shown")
                            else Log.i("FileDisplay", "Speed drag shown=$beforeDrag..$shown")
                            engine.rate(1f)
                            engine.seek(5_000_000L, false)
                        }
                        9 -> engine.rate(-1f)
                        13 -> engine.toggle()
                        14 -> {
                            if (engine.state.value.playing) Log.e("FileDisplay", "Pause still pending after 250 ms")
                            engine.step(1)
                        }
                        15 -> engine.beginJog()
                        in 16..20 -> engine.jog(-3f)
                        21 -> engine.endJog()
                        22 -> engine.settings(32, 100)
                        23 -> engine.rate(1f)
                        24 -> engine.toggle()
                        26 -> engine.rate(.5f)
                        28 -> engine.sound(1)
                        30 -> engine.sound(0)
                        32 -> engine.rate(0f)
                        34 -> engine.rate(1f)
                        36 -> { engine.close(); finish() }
                    }
                }
            }, i * 250L)
        }
        file?.surface(screen.surfaceControl, width, height)
    }
    override fun surfaceDestroyed(holder: SurfaceHolder) {
        file?.close()
        file = null
        running = false
        gpu.post {
            preview?.detach()
            output?.close()
            output = null
            buffers.forEach { it.close() }
            graphics.close()
        }
    }

    override fun onDestroy() {
        worker.quitSafely()
        super.onDestroy()
    }
}

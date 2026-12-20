package com.utun.chat.data

import android.app.ActivityManager
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.view.SurfaceControl
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlin.math.*

internal data class FilePlaybackState(
    val ready: Boolean = false, val playing: Boolean = true, val slow: Boolean = false,
    val position: Long = 0, val duration: Long = 0, val frame: Int = 0, val shown: Int = -1,
    val rate: Float = 1f, val actual: Float = 1f, val sound: Int = 2,
    val firstUs: Long = 0, val lastUs: Long = 0, val capacity: Int = 0, val held: Long = 0, val jpegCount: Int = 0,
    val originalShown: Boolean = false,
    val limit: Int = 0, val percent: Int = 100, val effective: Int = 0, val seconds: Float = 0f,
    val dragging: Boolean = false, val frameCount: Int = 0, val phase: Float = 0f
)

/** Состояние и GL живут на одном worker. UI получает последний снимок, команды сериализованы.
 * Потеря Surface останавливает часы, сохраняя пользовательскую паузу и готовые кадры. */
@androidx.annotation.RequiresApi(33)
internal class FilePlayback(private val path: String, private val info: VideoInfo, private val memory: ActivityManager,
                           private val complete: () -> Unit, private val fallback: (Long, Boolean) -> Unit,
                           attach: (android.media.AudioTrack) -> AutoCloseable = { MediaAudioController.attachOutput(it) }) : AutoCloseable {
    private val worker = HandlerThread("FileGPU").apply { start() }
    private val gpu = Handler(worker.looper)
    private val main = Handler(Looper.getMainLooper())
    private val graphics = StreamStripeGraphics(null, null)
    private var target: StreamStripeGraphics.Target? = null
    private var decoder: FileVideoDecoder? = null
    private lateinit var cache: FileGpuCache
    private lateinit var index: FileFrameIndex
    private val audio = FilePlaybackAudio(path, attach)
    private var s = FilePlaybackState()
    private val mutable = MutableStateFlow(s)
    val state = mutable.asStateFlow()
    @Volatile private var closed = false
    private var attached = false
    private var last = 0L
    private var lastMove = 0L
    private var nextBudget = 0L
    private var cursor = 0.0
    private var curve: FileTempoReturn? = null
    private var elapsedUs = 0.0
    private val returning get() = curve != null
    private var cacheCenter = 0
    private var userSeek = false
    private var waitingVideo = false
    private var epoch = 0L // Явная перемотка. Быстрый ход и джог не меняют поколение PCM.
    private var missingSince = 0L
    private var stalled = false
    private var stalls = 0
    private var stallStart = 0L
    private var stallNs = 0L
    private val limiter = FileSpeedLimit()
    private var reducedShown = 0
    private var skippedLate = 0
    private var originalMisses = 0
    private var noOutputSlot = 0
    private var jogHits = 0
    private var jogMisses = 0
    private var direction = 0
    private var previousBudget = 0
    private val timer = Runnable { safe { tick() } }

    private inline fun safe(action: () -> Unit) {
        if (closed) return
        try { action() } catch (e: Exception) { fail(e) }
        catch (e: LinkageError) { fail(e) }
    }

    private fun fail(e: Throwable) {
        if (closed) return
        LogManager.addLog("ERROR", "video", "File GPU unavailable frame=${s.frame} shown=${s.shown}: ${e.stackTraceToString()}")
        val snapshot = s
        close()
        main.post { fallback(snapshot.position, snapshot.playing) }
    }

    private fun command(block: () -> Unit) {
        if (!closed) gpu.post { safe { block(); tick() } }
    }

    fun open(mb: Int, percent: Int) = command {
        System.loadLibrary("utun")
        graphics.open()
        cache = FileGpuCache(graphics, gpu, info.displayWidth, info.displayHeight) { safe { tick() } }
        s = s.copy(limit = mb, percent = percent)
        val input = graphics.target(info.width, info.height, gpu) { safe { consume() } }
        target = input
        decoder = FileVideoDecoder(path, input.input, { frames, duration ->
            command {
                index = frames
                s = s.copy(ready = true, duration = duration, frameCount = frames.pts.size)
                audio.start()
                budget()
            }
        }, { e -> gpu.post { fail(e) } }).also { it.start() }
    }

    fun surface(parent: SurfaceControl?, width: Int, height: Int) = command {
        attached = parent != null
        last = 0
        cache.attach(parent, width, height)
        s = s.copy(shown = -1)
        if (!attached) audio.pause()
    }

    fun settings(mb: Int, percent: Int) = command {
        s = s.copy(limit = mb, percent = percent)
        if (s.ready) budget()
    }

    private fun budget(periodic: Boolean = false) {
        val mem = ActivityManager.MemoryInfo()
        memory.getMemoryInfo(mem)
        val mib = 1048576L
        val safe = min(mem.totalMem / 16, (mem.availMem + cache.used) / 10) / mib
        val auto = listOf(512, 256, 128, 64, 32).firstOrNull { it <= safe } ?: safe.toInt()
        var limit = when {
            mem.lowMemory -> 0
            s.limit > 0 -> min(s.limit, safe.toInt())
            else -> auto
        }
        if (!s.slow && !s.dragging) limit = min(32, limit)
        val desired = limit
        if (periodic && limit > s.effective && previousBudget != limit) limit = s.effective
        previousBudget = desired
        if (!periodic || s.effective != limit) {
            cache.configure(s.percent, limit * mib, s.frame, s.slow)
            s = s.copy(effective = limit, capacity = cache.capacity, seconds = cache.capacity * (s.duration / 1e6 / index.pts.size).toFloat())
        }
        nextBudget = System.nanoTime() + 5_000_000_000L
    }

    private fun consume() {
        val input = checkNotNull(target)
        val source = checkNotNull(decoder)
        val id = source.pending
        input.latch()
        require(id in index.pts.indices && input.texture.timestamp / 1000 == index.pts[id]) { "OES PTS mismatch id=$id ns=${input.texture.timestamp}" }
        store(input, source, id)
    }

    private fun store(input: StreamStripeGraphics.Target, source: FileVideoDecoder, id: Int) {
        val full = !s.dragging && (id == s.frame || s.actual > 0 && id in s.frame..s.frame + cache.forwardLimit)
        if (full && !cache.original(id) && !cache.canPrepare(id, s.frame)) {
            // До acknowledge декодер не меняет OES. Повторно проверяем слот, не декодируя GOP заново.
            gpu.postDelayed({ safe { store(input, source, id) } }, 2)
            return
        }
        cache.save(id, input, cacheCenter, s.frame, full)
        if (full && !cache.original(id)) {
            noOutputSlot++
            if (noOutputSlot == 1 || noOutputSlot % 60 == 0) LogManager.addLog("WARN", "video",
                "File no original slot count=$noOutputSlot decoded=$id current=${s.frame} shown=${s.shown} rate=${s.actual}")
        }
        tick()
        source.acknowledge()
    }

    private fun discontinuity() {
        epoch++
        missingSince = 0L
        stalled = false
        stallStart = 0L
        limiter.reset()
        last = 0L
    }

    fun toggle() {
        val pressed = System.nanoTime()
        command { toggleAt(pressed) }
    }

    private fun toggleAt(pressed: Long) {
        if (!s.ready) return
        curve = null
        val resume = !s.playing
        discontinuity()
        if (!resume) {
            audio.pause(pressed)
            if (s.shown >= 0) cursor = index.pts[s.shown].toDouble()
        } else if (cursor >= s.duration && s.rate > 0 || cursor <= 0 && s.rate < 0) {
            cursor = if (s.rate > 0) 0.0 else s.duration.toDouble()
        }
        s = s.copy(playing = resume, actual = if (resume) s.rate else 0f, dragging = false)
        LogManager.addLog("DEBUG", "video", "File transport playing=$resume frame=${s.shown} commandUs=${(System.nanoTime() - pressed) / 1000}")
        last = 0
    }

    fun step(direction: Int) = command {
        if (!s.ready) return@command
        curve = null
        s = s.copy(playing = false, dragging = false, actual = 0f)
        discontinuity()
        cursor = index.pts[(s.frame + direction).coerceIn(index.pts.indices)].toDouble()
        last = 0
    }

    fun mode(slow: Boolean) = command {
        curve = null
        limiter.reset()
        s = s.copy(slow = slow, rate = 1f, actual = 1f, dragging = false)
        if (s.ready) budget()
    }

    private data class RateSample(val ns: Long, val us: Long, val frame: Int)
    private var rateEvents = 0
    private lateinit var firstRate: RateSample
    private lateinit var lastRate: RateSample
    private val reportRate = Runnable {
        val ms = (lastRate.ns - firstRate.ns) / 1_000_000
        LogManager.addLog("DEBUG", "video", "File speed events=$rateEvents spanMs=$ms rate=${s.rate} playing=${s.playing} " +
            "mediaUs=${lastRate.us - firstRate.us} shown=${firstRate.frame}..${lastRate.frame}")
        rateEvents = 0
    }

    fun rate(value: Float) = command {
        val rate = value.coerceIn(if (s.slow) -3f else .25f, 3f)
        if (rate == s.rate && !returning) return@command
        // Отработанное время принадлежит прежней скорости, даже если следующий tick ещё не наступил.
        val now = System.nanoTime()
        if (s.ready && attached) advance(now)
        lastRate = RateSample(now, cursor.toLong(), s.shown)
        if (rateEvents++ == 0) firstRate = lastRate
        gpu.removeCallbacks(reportRate)
        gpu.postDelayed(reportRate, 150)
        curve = null
        limiter.reset()
        s = s.copy(rate = rate, actual = if (s.playing) rate else 0f)
    }

    fun sound(mode: Int) = command {
        s = s.copy(sound = mode)
        LogManager.addLog("INFO", "video", "File audio mode=$mode")
    }

    fun seek(us: Long, held: Boolean) = command {
        if (!s.ready) return@command
        if (!userSeek) discontinuity()
        cursor = us.coerceIn(0, s.duration).toDouble()
        curve = null
        userSeek = held
        s = s.copy(dragging = held, actual = if (held) 0f else s.rate,
            playing = s.playing && (held || us in 1 until s.duration))
        last = 0
    }

    fun beginJog() = command {
        if (!s.ready) return@command
        val now = System.nanoTime()
        advance(now)
        last = now
        // Если видео отстало, захват пальцем начинается с последнего видимого кадра.
        if (!cache.has(index.frame(cursor.toLong())) && s.shown >= 0 && cache.has(s.shown)) cursor = index.pts[s.shown].toDouble()
        userSeek = false
        curve = null
        limiter.reset()
        jogHits = 0
        jogMisses = 0
        direction = 0
        lastMove = now
        s = s.copy(frame = index.frame(cursor.toLong()), dragging = true, actual = 0f)
        LogManager.addLog("DEBUG", "video", "Jog grab frame=${s.frame} cached=${cache.count}")
    }

    fun jog(frames: Float) = command {
        if (!s.dragging || userSeek) return@command
        val now = System.nanoTime()
        val dt = ((now - lastMove) / 1e6).coerceIn(1.0, 90.0)
        lastMove = now
        if (frames != 0f) direction = frames.compareTo(0f)
        val requested = index.time(index.position(cursor.toLong()) + frames)
        val next = index.readyTime(s.frame, requested, cursor.toLong(), cache::has)
        if (requested == next) jogHits++ else jogMisses++
        val rate = (next - cursor) / (dt * 1000)
        val previous = if (rate * s.actual > 0 && dt < 90) s.actual else 0f
        val speed = previous + (rate - previous) * (1 - exp(-dt / 28))
        cursor = next.toDouble()
        s = s.copy(actual = speed.toFloat().coerceIn(-16f, 16f))
    }

    fun endJog(cancel: Boolean = false) = command {
        if (!s.dragging) return@command
        val age = (System.nanoTime() - lastMove) / 1e6
        val speed = when {
            !s.playing -> 0f
            !cancel -> s.actual * ((90 - age) / 65).coerceIn(0.0, 1.0).toFloat()
            else -> s.rate
        }
        elapsedUs = 0.0
        curve = if (s.playing && !cancel && speed != s.rate) FileTempoReturn(speed, s.rate) else null
        s = s.copy(dragging = false, actual = speed)
        last = 0
        LogManager.addLog("INFO", "video", "Jog release target=${s.frame} shown=${s.shown} actual=$speed requested=${s.rate} hits=$jogHits limited=$jogMisses")
    }

    private fun motion(ns: Long) = FilePlaybackClock(ns, cursor, s.actual, curve, elapsedUs)

    private fun advance(now: Long) {
        val before = if (last == 0L) now else last
        last = now
        if (s.dragging) {
            if (now - lastMove > 90_000_000L && s.actual != 0f) s = s.copy(actual = 0f)
            return
        }
        if (!s.playing || s.shown < 0 || !returning && s.actual == 0f) return
        val clock = motion(before)
        if (!stalled) cursor = clock.positionAt(now)
        if (returning) {
            if (stalled) return
            elapsedUs += clock.deltaUs(now)
            s = s.copy(actual = clock.speedAt(now))
            if (elapsedUs >= FileTempoReturn.DURATION_US) {
                curve = null
                LogManager.addLog("DEBUG", "video", "Jog return finished rate=${s.actual} elapsedUs=${elapsedUs.toLong()}")
            }
        } else if (abs(s.rate) > 1f) {
            val speed = limiter.speed(s.rate, missingSince != 0L, clock.deltaUs(now))
            if (speed != s.actual) s = s.copy(actual = speed)
        }
        if ((cursor >= s.duration && s.actual > 0) || (cursor <= 0 && s.actual < 0)) {
            cursor = cursor.coerceIn(0.0, s.duration.toDouble())
            s = s.copy(playing = false)
            if (!s.slow) main.post { if (!closed) complete() }
            curve = null
        }
    }

    private fun tick() {
        gpu.removeCallbacks(timer)
        if (!s.ready || !attached) { mutable.value = s; return }
        val now = System.nanoTime()
        if (now >= nextBudget) budget(periodic = true)
        advance(now)
        val id = index.frame(cursor.toLong())
        val hit = cache.has(id)
        val forward = !s.dragging && s.playing && s.actual > 0
        val original = cache.original(id)
        // Оригинал догружается независимо от показа. Ускоренный ход допускает уже готовый кадр истории.
        val wait = forward && !returning && !original
        val usable = hit && (!wait || s.actual > 1f)
        if (wait != waitingVideo) {
            if (wait && hit) originalMisses++
            LogManager.videoTrace { "File video wait=$wait id=$id cached=$hit shown=${s.shown} prev=${s.frame} rate=${s.actual}" }
            waitingVideo = wait
        }
        val sent = usable && cache.show(id)
        if (sent && id != s.shown && wait) reducedShown++
        val shown = if (sent) id else s.shown
        // Короткое опоздание видео не останавливает аудио. При длительном голодании фиксируем цель до её получения.
        if (usable || !s.playing || s.dragging) missingSince = 0L
        else if (missingSince == 0L) missingSince = now
        val starved = missingSince != 0L && (s.shown < 0 || now - missingSince >= 90_000_000L)
        if (starved != stalled) {
            if (starved && s.shown >= 0) {
                stallStart = now
                stalls++
                if (stalls == 1 || stalls % 20 == 0) LogManager.addLog("WARN", "video",
                    "File stalled count=$stalls frame=$id shown=$shown rate=${s.actual} hit=$hit original=$original")
            } else if (stallStart != 0L) {
                stallNs += now - stallStart
                stallStart = 0L
            }
            stalled = starved
        }
        if (id != s.frame && !usable && !s.dragging && s.playing) skippedLate++
        val clock = motion(now)
        val depth = index.forwardDepth(id, clock, cache.forwardLimit)
        val refine = !s.dragging && (!s.playing || s.actual == 0f)
        val needFull = refine || forward && !returning
        var goal = -1
        if (!hit || needFull && !original) goal = id
        var behind = id
        var ahead = id
        val lastFrame = index.pts.lastIndex
        val capacity = maxOf(4, cache.capacity)
        val jog = s.dragging && !userSeek
        val reverse = if (jog) direction < 0 else s.actual < 0
        val history = when {
            !s.slow -> max(0, capacity - 4)
            reverse -> capacity * 3 / 5
            jog && direction > 0 -> capacity * 2 / 5
            else -> capacity / 2
        }
        val left = (id - history).coerceIn(0, max(0, index.pts.size - capacity))
        cacheCenter = left + (capacity - if (reverse) 1 else 0) / 2
        if (hit) {
            while (behind > 0 && cache.has(behind - 1)) behind--
            while (ahead < lastFrame && cache.has(ahead + 1)) ahead++
            if (goal < 0 && !userSeek) {
                val right = min(lastFrame, left + capacity - 1)
                val fillHistory = s.slow && behind > left && id - behind < max(1, history / 2)
                goal = when {
                    forward -> nextOriginal(id, lastFrame, depth, cache::original)
                    reverse && behind > left -> behind - 1
                    jog -> if (!reverse && ahead < right) ahead + 1 else -1
                    ahead < right && (s.slow || ahead - id < 3) -> ahead + 1
                    fillHistory -> behind - 1
                    else -> -1
                }
            }
        }
        // При промахе реверса сохраняем и ближайших предшественников из того же прохода GOP.
        val keep = when {
            hit && goal in left until behind -> min(24, goal - left)
            !hit && !s.dragging && s.slow && (reverse || refine) -> min(12, capacity / 2)
            else -> 0
        }
        val restore = if (goal >= 0 && !forward && (goal != id || !needFull)) goal else -1
        val fastMiss = forward && s.actual > 1f && !hit
        val restored = cache.restore(if (fastMiss) id else restore, cacheCenter, id)
        val noSlot = goal >= 0 && (forward || refine && goal == id) && !cache.canPrepare(goal, id)
        decoder?.target(if (restored && !fastMiss || noSlot) -1 else goal, keep)
        val pos = cursor.toLong()
        s = s.copy(position = pos, frame = id, shown = shown, held = cache.used, jpegCount = cache.jpegCount,
            originalShown = cache.showingOriginal(id), firstUs = if (hit) index.pts[behind] else pos, lastUs = if (hit) index.pts.getOrNull(ahead + 1) ?: s.duration else pos)
        s = s.copy(phase = (index.position(pos) - id).toFloat())
        // Публикуем UI только при смене кадра или шага ленты. Аудиочасы остаются независимыми.
        val old = mutable.value
        if (s.dragging || s.slow || s.copy(position = old.position, phase = old.phase) != old) mutable.value = s
        val hold = when {
            userSeek -> "seek"
            !s.playing -> "paused"
            else -> null
        }
        audio.update(s, clock, epoch, hold, wait || !hit, stalled || s.shown < 0)
        val nextMs = when {
            noSlot || hit && !sent -> 3L
            s.dragging && s.actual != 0f -> 16L
            s.playing && !s.dragging && (s.actual != 0f || returning) -> if (!hit) 5L else {
                val delta = if (s.actual < 0) pos - index.pts[id] else (index.pts.getOrNull(id + 1) ?: s.duration) - pos
                (delta / (1000 * max(.01f, abs(s.actual)))).toLong().coerceIn(1L, if (s.slow) 12L else 25L)
            }
            else -> 5000L
        }
        gpu.postDelayed(timer, nextMs)
    }

    @Synchronized override fun close() {
        if (closed) return
        closed = true
        audio.close()
        gpu.post {
            gpu.removeCallbacks(timer)
            decoder?.stop()
            if (::cache.isInitialized) cache.stop()
            release()
        }
    }

    private fun release() {
        if (decoder?.stopped() == false || !audio.stopped() || ::cache.isInitialized && !cache.stopped()) { gpu.postDelayed(::release, 20L); return }
        for (resource in listOf(if (::cache.isInitialized) cache else null, target, graphics)) {
            try { resource?.close() } catch (e: Exception) { LogManager.addLog("ERROR", "video", "File GPU release $resource: $e") }
        }
        worker.quitSafely()
        LogManager.addLog("INFO", "video", "File GPU released originalMisses=$originalMisses noOutputSlot=$noOutputSlot " +
            "reduced=$reducedShown late=$skippedLate stalls=$stalls stallMs=${stallNs / 1_000_000}")
    }
}

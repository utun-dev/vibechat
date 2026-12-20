package com.utun.chat.data

import android.media.*
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.abs
import kotlin.math.min

/** Микшер и AudioTrack живут в FileAudio. FilePCM независимо публикует готовые отсчёты.
 * Буфер остаётся у читателя на весь вызов JNI. Внешние команды заменяют последний снимок часов. */
internal class FilePlaybackAudio(private val path: String, private val attach: (AudioTrack) -> AutoCloseable) : AutoCloseable {
    private external fun create(buffer: ByteBuffer, rate: Int, channels: Int): Long
    private external fun rebind(handle: Long, buffer: ByteBuffer, delta: Int): Boolean
    private external fun destroy(handle: Long)
    private external fun process(handle: Long, cursor: Int, end: Int, mode: Int, speed: Float,
                                 jog: Boolean, reset: Boolean, steps: FloatArray?, output: FloatArray): Int

    private data class Request(val clock: FilePlaybackClock, val mode: Int, val dragging: Boolean, val epoch: Long,
                               val hold: String?, val frame: Int, val aheadUs: Long, val waiting: Boolean, val stalled: Boolean) {
        val us get() = clock.us.toLong()
        val rate get() = clock.rate
        val jog get() = dragging || clock.curve != null
    }
    @Volatile private var request: Request? = null
    @Volatile private var closed = false
    private val worker = Thread(::run, "FileAudio")
    @Volatile private var decoder: FilePcmDecoder? = null
    private var track: AudioTrack? = null
    private var pauseShaper: VolumeShaper? = null
    private var route: AutoCloseable? = null
    private var dsp = 0L
    private var reader: MediaExtractor? = null

    fun start() = worker.start()
    fun update(state: FilePlaybackState, clock: FilePlaybackClock, epoch: Long, hold: String?, waiting: Boolean, stalled: Boolean) {
        request = Request(clock, if (state.slow) state.sound else 0, state.dragging, epoch, hold, state.frame,
            state.lastUs - state.position, waiting, stalled)
    }
    private val pauseAt = AtomicLong()
    fun pause(pressed: Long = 0L) {
        if (pressed != 0L) pauseAt.set(pressed)
        request = null
    }
    override fun close() { closed = true }
    fun stopped() = !worker.isAlive && decoder?.stopped() != false

    private fun run() {
        try {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO)
            val source = MediaExtractor()
            reader = source
            source.setDataSource(path)
            val index = (0 until source.trackCount).firstOrNull {
                source.getTrackFormat(it).getString(MediaFormat.KEY_MIME)?.startsWith("audio/") == true
            } ?: return
            source.selectTrack(index)
            val format = source.getTrackFormat(index)
            val rate = format.getInteger(MediaFormat.KEY_SAMPLE_RATE)
            val channels = format.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
            require(rate in 8000..192000 && channels in 1..2)
            val duration = if (format.containsKey(MediaFormat.KEY_DURATION)) format.getLong(MediaFormat.KEY_DURATION) else 0L
            val cache = FilePcmCache(rate, channels, duration)
            val pcm = FilePcmDecoder(source, format, cache)
            pcm.start()
            decoder = pcm
            reader = null // Теперь экстрактор освобождает FilePCM.
            val output = AudioTrack.Builder().setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
                .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                    .setChannelMask(if (channels == 1) AudioFormat.CHANNEL_OUT_MONO else AudioFormat.CHANNEL_OUT_STEREO).build())
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                .setBufferSizeInBytes(rate / 20 * channels * 4).build()
            track = output
            check(output.state == AudioTrack.STATE_INITIALIZED)
            route = attach(output)
            prepareFade(output)
            // Обычный выход обновляет позицию порциями до 40 мс. Быстрый путь подтверждает сама аудиосистема.
            val fast = output.performanceMode == AudioTrack.PERFORMANCE_MODE_LOW_LATENCY
            val reserve = min(output.bufferSizeInFrames, rate * (if (fast) 30 else 70) / 1000)
            if (android.os.Build.VERSION.SDK_INT >= 31) output.setStartThresholdInFrames(min(rate / 20, reserve))
            dsp = create(cache.front.pcm, rate, channels)
            check(dsp != 0L)
            LogManager.addLog("INFO", "video", "File audio rate=$rate channels=$channels " +
                "frames=${output.bufferSizeInFrames} lowLatency=$fast reserveMs=${reserve * 1000 / rate}")
            play(pcm, output, rate, channels, reserve)
        } catch (e: Exception) {
            if (!closed) LogManager.addLog("ERROR", "video", "File audio unavailable, video clock active: $e")
        } finally {
            decoder?.close()
            if (dsp != 0L) destroy(dsp)
            for (release in listOf<() -> Unit>(
                { pauseShaper?.close() }, { route?.close() }, { track?.release() }, { reader?.release() }
            )) {
                try { release() } catch (e: Exception) { LogManager.addLog("ERROR", "video", "File audio cleanup: $e") }
            }
        }
    }

    // На паузе в AudioTrack уже есть записанные сэмплы. Огибающая применяется к ним на выходе.
    private val fadeOut = VolumeShaper.Configuration.Builder()
        .setDuration(5L)
        .setCurve(floatArrayOf(0f, .5f, 1f), floatArrayOf(1f, .5f, 0f))
        .build()

    private fun prepareFade(output: AudioTrack) {
        try {
            pauseShaper = output.createVolumeShaper(fadeOut)
        } catch (e: RuntimeException) {
            LogManager.addLog("WARN", "video", "File pause: volume ramp unavailable, will flush immediately: $e")
        }
    }

    private fun pauseOutput(output: AudioTrack, pressed: Long, queuedMs: Long) {
        val shaper = pauseShaper
        val start = System.nanoTime()
        var fadeMs = 0L
        if (pressed != 0L && shaper != null && queuedMs >= fadeOut.duration) {
            try {
                shaper.apply(VolumeShaper.Operation.PLAY)
                fadeMs = fadeOut.duration
                Thread.sleep(fadeMs)
            } catch (e: RuntimeException) {
                LogManager.addLog("WARN", "video", "File pause: volume ramp failed, flushing immediately: $e")
            }
        }
        output.pause()
        output.flush()
        if (pressed != 0L) {
            val us = (System.nanoTime() - pressed) / 1000
            LogManager.addLog("DEBUG", "video", "File pause flushUs=$us waitUs=${(start - pressed) / 1000} queuedMs=$queuedMs fadeMs=$fadeMs")
            if (shaper != null) {
                shaper.close()
                pauseShaper = null
                prepareFade(output)
            }
        }
    }

    // Счётчики аудиопотока. Отдельно учитываем сброс очереди плеером и underrun самого устройства.
    private class Diagnostics {
        private var since = System.nanoTime()
        private val stops = mutableMapOf<String, Int>()
        private var first = ""
        private var dropped = 0L
        private var peakGap = 0L
        private var peakDsp = 0L
        private var realign = 0
        private var short = 0
        private var padding = 0
        private var switches = 0
        private var resets = 0
        private var blocks = 0
        var shifts = 0
        var waits = 0
        var videoLate = 0
        var peakWaitUs = 0L
        var stalledNs = 0L

        fun flush(reason: String, r: Request?, queueMs: Long, delta: Long) {
            if (first.isEmpty()) first = "$reason frame=${r?.frame} aheadUs=${r?.aheadUs} deltaUs=$delta queuedMs=$queueMs"
            stops[reason] = (stops[reason] ?: 0) + 1
            dropped += queueMs
        }

        fun block(events: Int, reset: Boolean, gap: Long, dsp: Long) {
            blocks++
            if (reset) resets++
            if (events and 1 != 0) realign++
            if (events and 2 != 0) short++
            if (events and 4 != 0) padding++
            if (events and 8 != 0) switches++
            peakGap = maxOf(peakGap, gap)
            peakDsp = maxOf(peakDsp, dsp)
        }

        fun report(r: Request?, underruns: Int, force: Boolean = false) {
            val now = System.nanoTime()
            if (!force && now - since < 1_000_000_000L) return
            if (blocks > 0 || stops.isNotEmpty() || waits > 0 || stalledNs > 0) {
                val level = if (short > 0 || realign > 0 || peakWaitUs > 30000 || stalledNs > 30000000) "WARN" else "DEBUG"
                LogManager.addLog(level, "video", "File PCM ms=${(now - since) / 1000000} rate=${r?.rate} mode=${r?.mode} jog=${r?.jog} " +
                    "frame=${r?.frame} aheadUs=${r?.aheadUs} blocks=$blocks resets=$resets flush=$stops discardedMs=$dropped " +
                    "underruns=$underruns realign=$realign short=$short padding=$padding switches=$switches " +
                    "windows=$shifts waits=$waits maxWaitUs=$peakWaitUs videoLate=$videoLate videoHoldMs=${stalledNs / 1_000_000} " +
                    "maxGapUs=$peakGap maxDspUs=$peakDsp first=[$first]")
            }
            since = now
            stops.clear()
            first = ""
            dropped = 0
            peakGap = 0
            peakDsp = 0
            realign = 0
            short = 0
            padding = 0
            switches = 0
            resets = 0
            blocks = 0
            shifts = 0
            waits = 0
            videoLate = 0
            peakWaitUs = 0
            stalledNs = 0
        }
    }

    private fun play(pcm: FilePcmDecoder, output: AudioTrack, rate: Int, channels: Int, reserve: Int) {
        val samples = FloatArray(rate / 100 * channels)
        val scratch = FileScratchReturn(rate)
        val diagnostics = Diagnostics()
        var window = pcm.cache.front
        var epoch = -1L
        var reset = true
        var written = 0L
        var active = false
        var previous = 0L
        var blocks = 0L
        var pauses = 0
        var lastWrite = 0L
        var waitStart = 0L
        var underruns = 0
        while (!closed && !pcm.failed) {
            val r = request
            val now = System.nanoTime()
            val missed = output.underrunCount
            diagnostics.report(r, missed)
            if (missed > underruns && (underruns == 0 || missed >= underruns + 10)) {
                underruns = missed
                LogManager.addLog("WARN", "video", "File audio underruns=$missed active=$active blocks=$blocks rate=${r?.rate} " +
                    "pauses=$pauses sinceWriteUs=${(now - lastWrite) / 1000} frame=${r?.frame}")
            }
            val pressed = pauseAt.getAndSet(0L)
            val reason = when {
                pressed != 0L -> "button"
                r == null -> "detach"
                r.hold != null -> r.hold
                active && r.epoch != epoch -> "seek"
                else -> null
            }
            if (reason != null) {
                if (active) {
                    val queued = written / channels - (output.playbackHeadPosition.toLong() and 0xffffffffL)
                    pauses++
                    diagnostics.flush(reason, r, queued * 1000 / rate, (r?.us ?: previous) - previous)
                    pauseOutput(output, pressed, queued * 1000 / rate)
                    active = false
                    written = 0
                    reset = true
                }
                waitStart = 0L
                if (r == null || r.hold != null) Thread.sleep(6)
                continue
            }
            checkNotNull(r)
            // Не удаляем уже рассчитанный звук из-за задержки кадра. Только исчерпание запаса останавливает чтение PCM.
            if (r.stalled) {
                scratch.reset()
                Thread.sleep(3)
                if (active) diagnostics.stalledNs += System.nanoTime() - now
                continue
            }
            previous = r.us
            epoch = r.epoch
            val lead = (written / channels - (output.playbackHeadPosition.toLong() and 0xffffffffL)).coerceAtLeast(0)
            if (lead >= reserve) { Thread.sleep(3); continue }
            // Время начала блока у слушателя. Под пальцем экстраполируем только очередь, а не паузу между жестами.
            val leadNs = lead * 1_000_000_000L / rate
            val atNs = (if (r.dragging) r.clock.ns else now) + leadNs
            val frame = Math.round(r.clock.positionAt(atNs) * rate / 1e6).coerceAtLeast(0L)
            val next = pcm.select(frame, r.rate)
            val end = next.end
            val offset = frame - next.base
            if (end == 0 || offset !in 0L until end.toLong() || !next.complete && offset + rate / 5 >= end) {
                if (waitStart == 0L) {
                    waitStart = now
                    diagnostics.waits++
                }
                diagnostics.peakWaitUs = maxOf(diagnostics.peakWaitUs, (now - waitStart) / 1000)
                Thread.sleep(if (next.complete) 6 else 2)
                continue
            }
            waitStart = 0
            if (next !== window) {
                val delta = next.base - window.base
                if (abs(delta) >= pcm.cache.capacity) reset = true
                check(rebind(dsp, next.pcm, if (reset) 0 else delta.toInt())) { "Cannot bind PCM window" }
                window = next
                diagnostics.shifts++
            }
            val begin = System.nanoTime()
            if (reset) scratch.reset()
            val curve = r.clock.curve.takeIf { r.mode == 1 }
            val speed = if (curve == null) r.clock.speedAt(atNs)
                else scratch.next(curve, r.clock.elapsedUs, r.clock.deltaUs(atNs))
            val events = process(dsp, offset.toInt(), end, r.mode, speed, r.dragging || r.jog && curve == null,
                reset, if (curve != null) scratch.steps else null, samples)
            check(events >= 0) { "File audio DSP failed cursor=$offset end=$end speed=$speed" }
            val latest = request
            if (latest == null || latest.hold != null || latest.epoch != epoch || pauseAt.get() != 0L) continue
            val rendered = System.nanoTime()
            var sent = 0
            while (!closed && pauseAt.get() == 0L && sent < samples.size) {
                val n = output.write(samples, sent, samples.size - sent, AudioTrack.WRITE_NON_BLOCKING)
                check(n >= 0) { "AudioTrack write $n" }
                if (n == 0) Thread.sleep(2)
                sent += n
                written += n
            }
            if (sent == 0) continue
            blocks++
            val finished = System.nanoTime()
            val gap = if (active) (finished - lastWrite) / 1000 else 0
            lastWrite = finished
            diagnostics.block(events, reset, gap, (rendered - begin) / 1000)
            if (r.waiting) diagnostics.videoLate++
            LogManager.videoTrace {
                "File audio block=$blocks us=${r.us} speed=$speed leadUs=${leadNs / 1000} gapUs=$gap pcmMs=${(end - offset) * 1000 / rate}"
            }
            if (!active) {
                output.play()
                active = true
                val startUs = (System.nanoTime() - finished) / 1000
                if (startUs > 10000) LogManager.addLog("WARN", "video", "File AudioTrack.play took ${startUs}us frame=${r.frame}")
            }
            reset = false
        }
        diagnostics.report(request, output.underrunCount, force = true)
        LogManager.addLog("DEBUG", "video", "File audio blocks=$blocks pauses=$pauses underruns=${output.underrunCount}")
    }
}

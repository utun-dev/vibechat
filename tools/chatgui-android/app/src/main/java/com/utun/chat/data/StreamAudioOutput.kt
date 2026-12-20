package com.utun.chat.data

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.os.Build

/** Один mixer worker владеет устройством и единственным недописанным PCM.
 * Native уже учёл выданные кадры: остаток нельзя терять или переставлять до сброса всей шкалы.
 * Sink сохраняется до initialize/play, close снимает ссылку только после успешного освобождения.
 */
internal class StreamAudioOutput(
    private val open: (() -> Sink)? = null,
    private val log: (String) -> Unit = {},
    private val warn: (String) -> Unit = { LogManager.addLog("WARN", "stream", it) }
) {
    internal interface Sink {
        val routeChanging: Boolean get() = false
        val bufferFrames: Int
        val fastOutput: Boolean get() = false
        val underruns: Int get() = 0
        val threshold: Int
        val head: Long
        val description: String
        fun initialize() {}
        fun write(pcm: ShortArray, offset: Int, count: Int): Int
        fun pause()
        fun play()
        fun close()
    }

    private class AndroidSink(private val fast: Boolean) : Sink {
        override val routeChanging: Boolean get() = MediaAudioController.state.value.switching
        private var route: AutoCloseable? = null
        private val reference = AndroidMicDsp.Output()
        private fun build(lowLatency: Boolean) = AudioTrack.Builder()
            .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
            .setAudioFormat(AudioFormat.Builder().setSampleRate(48000).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
            .setBufferSizeInBytes(AudioTrack.getMinBufferSize(48000, AudioFormat.CHANNEL_OUT_STEREO,
                AudioFormat.ENCODING_PCM_16BIT).coerceAtLeast(3840)).setTransferMode(AudioTrack.MODE_STREAM)
            .apply { if (lowLatency) setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY) }.build()
        private val track = try { build(fast) } catch (e: UnsupportedOperationException) {
            if (!fast) throw e
            LogManager.addLog("WARN", "stream", "AudioTrack low latency unavailable, retrying default output: $e")
            build(false)
        }
        override fun initialize() {
            check(track.state == AudioTrack.STATE_INITIALIZED) { "AudioTrack initialization failed" }
            // API 26..30 не умеет уменьшать порог отдельно от аппаратного буфера.
            if (Build.VERSION.SDK_INT >= 31) track.setStartThresholdInFrames(1)
            route = MediaAudioController.attachOutput(track)
        }
        override val bufferFrames: Int get() = track.bufferSizeInFrames
        override val fastOutput: Boolean get() = fast && track.performanceMode == AudioTrack.PERFORMANCE_MODE_LOW_LATENCY
        override val underruns: Int get() = track.underrunCount
        override val threshold: Int get() = if (Build.VERSION.SDK_INT >= 31)
            minOf(track.startThresholdInFrames, track.bufferSizeInFrames) else track.bufferSizeInFrames
        override val head: Long get() = track.playbackHeadPosition.toLong() and 0xffffffffL
        override val description: String get() = "state=${track.state} playState=${track.playState} " +
            "fastRequested=$fast performanceMode=${track.performanceMode} buffer=${track.bufferSizeInFrames} " +
            "threshold=$threshold underruns=${track.underrunCount}"
        override fun write(pcm: ShortArray, offset: Int, count: Int): Int =
            track.write(pcm, offset, count, AudioTrack.WRITE_NON_BLOCKING).also { reference.accepted(track, pcm, offset, it) }
        override fun pause() = track.pause()
        override fun play() = track.play()
        override fun close() { reference.close(); route?.close(); route = null; track.release() }
    }

    private var sink: Sink? = null
    private var closing = false
    private var pending: ShortArray? = null
    private var offset = 0
    private var padding = false
    private var padded = 0L
    private var previousHead = 0L
    private var headEpoch = 0L
    private var deviceHead = 0L
    private var startupSteps = 0
    var ready = false
        private set
    private var stalledSince = -1L
    private var openedAt = 0L
    private var paused = false
    private var fullBuffer = false
    private var targetFrames = 0
    private var primeFrames = 0
    private val silence = ShortArray(960)
    var written = 0L
        private set
    var played = 0L
        private set
    var trackUnderruns = 0
        private set
    val pendingFrames: Int get() = if (padding) 0 else ((pending?.size ?: 0) - offset) / 2
    val leadUs: Long get() = (written - played + pendingFrames) * 1_000_000 / 48000
    val drained: Boolean get() = pendingFrames == 0 && played == written
    val description: String get() = "written=$written played=$played pending=$pendingFrames padded=$padded " +
        "head=$deviceHead paused=$paused targetFrames=$targetFrames ${sink?.description ?: "device=closed"}"

    /** Не экстраполируем старый timestamp: при остановке устройства media clock также стоит. */
    private fun poll(now: Long) {
        val s = sink ?: return
        val raw = s.head
        if (raw < previousHead) {
            check(previousHead - raw > 0x80000000L) { "AudioTrack head regressed $previousHead->$raw; $description" }
            headEpoch += 0x100000000L
        }
        previousHead = raw
        val head = headEpoch + raw
        val first = deviceHead == 0L && head > 0
        if (head > deviceHead) {
            stalledSince = -1
            // Обычный Android mixer может отчитаться о первых двух периодах ещё до запуска аппаратуры.
            if (!ready) {
                ++startupSteps
                ready = s.fastOutput || startupSteps >= 3
                log("audio warmup step=$startupSteps elapsedMs=${(now - openedAt) / 1_000_000} head=$head ready=$ready")
            }
        }
        deviceHead = head
        played = head.coerceAtMost(written)
        if (first) log("audio started delayMs=${(now - openedAt) / 1_000_000} $description")
    }

    /** Для быстрого выхода держим три блока микшера, для обычного четыре, если позволяет порог запуска.
     * Сам AudioTrack сохраняет полную ёмкость. При потере звука или остановке устройства возвращаем весь запас. */
    private fun writeTarget(s: Sink, now: Long, lowLatency: Boolean): Int {
        val capacity = s.bufferFrames
        trackUnderruns = s.underruns
        if (fullBuffer || !lowLatency) return capacity
        val target = maxOf(if (s.fastOutput) 1440 else 1920, s.threshold).coerceAtMost(capacity)
        if (target == capacity) return capacity
        val stalledMs = if (stalledSince < 0) 0 else (now - stalledSince) / 1_000_000
        // При холодном запуске Android может принять пару аппаратных периодов и остановиться
        // на время запуска тракта. Реальный underrun учитываем сразу, в том числе в первые 100 мс.
        val stallLimitMs = if (deviceHead < 4800) 500 else 100
        if (trackUnderruns == 0 && stalledMs < stallLimitMs) return target
        fullBuffer = true
        warn("AudioTrack fallback stalledMs=$stalledMs underruns=$trackUnderruns, restoring $capacity frames $description")
        return capacity
    }

    /** Ровно одна неблокирующая запись за итерацию; ожидание устройства не задерживает video pump. */
    fun step(now: Long, hold: Boolean, pull: () -> ShortArray?, finished: () -> Boolean, lowLatency: Boolean = false) {
        check(!closing) { "Stream audio output already closing" }
        poll(now)
        if (paused != hold) {
            if (primeFrames == 0) {
                if (hold) sink?.pause() else sink?.play()
            }
            paused = hold; stalledSince = -1
            log("audio ${if (hold) "paused" else "resumed"} $description")
        }
        if (hold) return
        if (pending == null) targetFrames = sink?.let { writeTarget(it, now, lowLatency) } ?: 1
        if (pending == null && written - played < targetFrames) {
            val pcm = pull()
            if (pcm != null) {
                check(pcm.isNotEmpty() && pcm.size <= 960 && pcm.size % 2 == 0) { "Invalid stream PCM size=${pcm.size}" }
                if (sink == null) {
                    val output = open?.invoke() ?: AndroidSink(lowLatency)
                    sink = output
                    openedAt = now
                    output.initialize()
                    targetFrames = writeTarget(output, now, lowLatency)
                    // Два блока до play для быстрого выхода. У обычного аппаратный период бывает длиннее 20 мс.
                    if (lowLatency && (output.fastOutput || targetFrames < output.bufferFrames))
                        primeFrames = minOf(if (output.fastOutput) 960 else 1440, targetFrames)
                    else output.play()
                    log("audio opened primeFrames=$primeFrames $description")
                }
                pending = pcm; offset = 0; padding = false
            }
        }
        val s = sink ?: return
        // Короткий EOF должен пересечь порог старых AudioTrack даже после underrun.
        // Тишина идёт только после всего PCM; played ограничен written и не сдвигает media PTS.
        if (pending == null && finished() && played < written && padded < s.threshold) {
            val frames = minOf(480L, s.threshold - padded).toInt()
            pending = if (frames == 480) silence else ShortArray(frames * 2)
            offset = 0; padding = true
            if (padded == 0L) log("audio draining threshold=${s.threshold} $description")
        }
        var blocked = false
        pending?.let { pcm ->
            val count = s.write(pcm, offset, pcm.size - offset)
            check(count >= 0 && count <= pcm.size - offset && count % 2 == 0) { "AudioTrack write=$count; $description" }
            blocked = count == 0
            offset += count
            if (padding) padded += count / 2 else written += count / 2
            if (offset == pcm.size) { pending = null; offset = 0; padding = false }
        }
        if (primeFrames > 0 && (written >= primeFrames || blocked || finished())) {
            s.play()
            primeFrames = 0
            log("audio primed $description")
        }
        poll(now)
        // До достаточного заполнения ожидание сети не является зависанием устройства.
        val expectedProgress = written + padded - deviceHead >= s.threshold || blocked
        if (primeFrames > 0 || !expectedProgress || s.routeChanging) stalledSince = -1
        else if (stalledSince < 0) stalledSince = now
        else check(now - stalledSince < 2_000_000_000) {
            "AudioTrack made no playback progress for ${(now - stalledSince) / 1_000_000}ms; $description"
        }
    }

    fun close() {
        closing = true
        sink?.close()
        sink = null; pending = null; offset = 0; padding = false
    }
}

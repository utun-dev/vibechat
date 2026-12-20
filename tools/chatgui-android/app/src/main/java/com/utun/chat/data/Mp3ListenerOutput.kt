package com.utun.chat.data

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTimestamp
import android.media.AudioTrack
import android.os.Build
import android.os.SystemClock
import kotlin.math.abs

/** Шкала AudioTrack отделена от общей сетевой шкалы. Все позиции — стереокадры, не samples. */
internal class Mp3OutputClock {
    companion object {
        const val RATE = 48_000
        const val BASE_ADVANCE_MS = 20
        private const val MASK = 0xffff_ffffL
        fun frameUs(frames: Long) = frames * 1_000_000L / RATE
        // Поправка сдвигает только выбор PCM, не физические часы AudioTrack.
        fun correctedUs(presentationUs: Long, bluetooth: Boolean, advanceMs: Int) =
            presentationUs + (BASE_ADVANCE_MS + if (bluetooth) advanceMs.coerceIn(0, 200) else 0) * 1_000L
    }

    var head = 0L
        private set
    var measured = false
        private set
    private var stampFrame = 0L
    private var stampUs = 0L
    private var epochUs = 0L

    fun reset(nowUs: Long = 0) { head = 0; measured = false; stampFrame = 0; stampUs = 0; epochUs = nowUs }
    fun updateHead(raw: Long) {
        val step = (raw - head) and MASK
        if (step <= MASK / 2) head += step
    }

    /** stamp.nanoTime использует MONOTONIC, сеть — BOOTTIME. Offset пересчитывается при опросе. */
    fun timestamp(raw: Long, monotonicNs: Long, monoToBootNs: Long, submitted: Long, nowUs: Long): Boolean {
        val delta = (raw - head) and MASK
        val frame = head + if (delta <= MASK / 2) delta else delta - MASK - 1
        val us = (monotonicNs + monoToBootNs) / 1000
        if (frame < 0 || frame > submitted || us < epochUs || us <= stampUs || (stampUs != 0L && frame <= stampFrame) ||
            us !in (nowUs - 1_000_000)..(nowUs + 1_000_000)) return false
        measured = stampUs != 0L
        stampFrame = frame; stampUs = us
        return measured
    }

    fun presentationUs(submitted: Long, nowUs: Long): Long {
        if (measured) {
            val estimated = stampUs + frameUs(submitted - stampFrame)
            if (estimated in (nowUs - 20_000)..(nowUs + 1_000_000)) return estimated.coerceAtLeast(nowUs)
        }
        return nowUs + frameUs((submitted - head).coerceAtLeast(0))
    }
}

internal class Mp3OutputLost(message: String, cause: Throwable? = null) : IllegalStateException(message, cause)

/** Worker владеет AudioTrack и единственным недописанным блоком; очередь не теряет PCM при короткой записи. */
internal class Mp3ListenerOutput private constructor(private val track: AudioTrack) : AutoCloseable {
    companion object {
        private const val FRAMES = 480
        val attributes: AudioAttributes = AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build()

        fun open(devices: Mp3OutputDevices.Snapshot): Mp3ListenerOutput {
            val rate = Mp3OutputClock.RATE
            val min = AudioTrack.getMinBufferSize(rate, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT)
            check(min > 0) { "MP3 AudioTrack minimum buffer error=$min" }
            val track = AudioTrack.Builder().setAudioAttributes(attributes)
                .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setTransferMode(AudioTrack.MODE_STREAM).setBufferSizeInBytes(maxOf(min, 4 * FRAMES * 2)).build()
            val out = Mp3ListenerOutput(track)
            try {
                check(track.state == AudioTrack.STATE_INITIALIZED) { "MP3 AudioTrack initialization failed" }
                if (Build.VERSION.SDK_INT >= 31) track.setStartThresholdInFrames(1)
                out.applyRouting(devices, null, SystemClock.elapsedRealtimeNanos() / 1000)
                track.play()
                return out
            } catch (e: Exception) {
                try { out.close() } catch (cleanup: Exception) { e.addSuppressed(cleanup) }
                throw e
            }
        }
    }

    private val clock = Mp3OutputClock()
    private val stamp = AudioTimestamp()
    private val pcm = ShortArray(FRAMES * 2)
    private val peaks = FloatArray(2)
    private val meter = Mp3LevelMeter()
    private var meterVisible = false
    private var measuredBlock = false
    private var reference = AndroidMicDsp.Output()
    private val router = Mp3TrackRouting()
    var routing = Mp3TrackRouting.State()
        private set
    private var confirmedRoute: Mp3OutputDevice? = null
    private var routePresent = false
    val route: Mp3OutputDevice? get() = confirmedRoute.takeIf { routePresent }
    private var written = 0L
    private var offset = pcm.size
    private var lastTimestampUs = 0L
    private var lastProgressUs = 0L
    private var lastEndUs = 0L
    private var lastDiagnosticUs = 0L
    private var warmUntilUs = SystemClock.elapsedRealtimeNanos() / 1000 + 250_000
    private var advance = 0
    private var rendered = false
    private var resumeAtLiveTime = false

    private fun applyRouting(devices: Mp3OutputDevices.Snapshot, actual: Int?, nowUs: Long) {
        val previous = routing
        routing = router.update(devices.target, actual, nowUs) { id ->
            val ok = if (id != null && id !in devices.android) false else try { track.setPreferredDevice(devices.android[id]) }
            catch (e: Exception) {
                LogManager.addLog("WARN", "MP3 listener", "AudioTrack route request failed id=$id: $e")
                false
            }
            if (ok) LogManager.addLog("DEBUG", "MP3 listener", "AudioTrack preference=${id ?: "system"} actual=$actual")
            else LogManager.addLog("WARN", "MP3 listener", "AudioTrack rejected preference=${id ?: "system"} actual=$actual")
            ok
        }
        if (routing.fallback && !previous.fallback) LogManager.addLog("WARN", "MP3 listener",
            "Audio route not confirmed requested=${devices.target.id} actual=$actual; using Android routing")
    }

    /** Сбрасываем только очередь устройства. Сетевой anchor, RTT, Opus и накопленный PCM остаются у приёмника. */
    private fun rebaseOutput(handle: Long) {
        try { track.pause(); track.flush(); track.play() }
        catch (e: IllegalStateException) { throw Mp3OutputLost("AudioTrack lost while rebasing output", e) }
        val now = SystemClock.elapsedRealtimeNanos() / 1000
        clock.reset(now)
        meter.reset(); measuredBlock = false
        offset = pcm.size; written = 0; lastTimestampUs = 0; lastProgressUs = 0; lastEndUs = 0; lastDiagnosticUs = 0
        warmUntilUs = now + 250_000
        rendered = false; resumeAtLiveTime = false
        reference.close(); reference = AndroidMicDsp.Output()
        Mp3ListenerNative.reprime(handle)
    }

    fun levels(nowUs: Long) = meter.sample(nowUs)

    fun step(handle: Long, needsAudio: Boolean, advanceMs: Int, devices: Mp3OutputDevices.Snapshot, showMeter: Boolean = false): Boolean {
        var now = SystemClock.elapsedRealtimeNanos() / 1000
        if (meterVisible != showMeter) {
            meterVisible = showMeter; meter.reset(); measuredBlock = false
        }
        val actual = track.routedDevice
        routePresent = actual != null
        applyRouting(devices, actual?.id, now)
        if (actual != null) {
            val previous = confirmedRoute
            val changed = previous?.id != actual.id
            val output = if (changed) mp3OutputDevice(actual) else previous
            val newAdvance = if (output?.bluetooth == true) advanceMs else 0
            if (changed || newAdvance != advance) {
                LogManager.addLog("INFO", "MP3 listener", "Output route ${previous?.id} → ${actual.id}/${actual.type} " +
                    "base_advance_ms=${Mp3OutputClock.BASE_ADVANCE_MS} bt_advance_ms=$newAdvance " +
                    "written=$written head=${clock.head}; keeping network clock")
                // Запрос маршрута и промежуточный null не сбрасывают очередь. Только фактический новый выход.
                if (written != 0L && (previous != null || rendered)) {
                    rebaseOutput(handle)
                    now = SystemClock.elapsedRealtimeNanos() / 1000
                } else if (changed) warmUntilUs = now + 250_000
                confirmedRoute = output; advance = newAdvance
            }
        }
        val routeMissing = actual == null
        val headBefore = clock.head
        clock.updateHead(track.playbackHeadPosition.toLong())
        if (clock.head > headBefore || lastProgressUs == 0L) lastProgressUs = now
        val submitted = written
        val previous = clock.presentationUs(submitted, now)
        if (!routeMissing && now - lastTimestampUs >= if (clock.measured) 10_000_000 else 40_000) {
            lastTimestampUs = now
            val hadClock = clock.measured
            val mono = System.nanoTime()
            val bridge = SystemClock.elapsedRealtimeNanos() - mono
            if (track.getTimestamp(stamp)) {
                clock.timestamp(stamp.framePosition, stamp.nanoTime, bridge, submitted, now)
                val difference = clock.presentationUs(submitted, now) - previous
                if (rendered && clock.measured && abs(difference) > 20_000 && offset == pcm.size) {
                    Mp3ListenerNative.reprime(handle)
                    LogManager.addLog("DEBUG", "MP3 listener", "Output clock realigned delta_us=$difference first=${!hadClock}")
                }
            }
        }
        // На старом подтверждённом выходе продолжаем играть до фактической смены. При старте ждём целевой выход.
        val ready = !routeMissing && (!routing.waiting || rendered) && (clock.measured || now >= warmUntilUs)
        if (offset == pcm.size && needsAudio && written - clock.head < track.bufferSizeInFrames) {
            val presentation = clock.presentationUs(written, now)
            measuredBlock = ready && showMeter
            if (ready) {
                if (resumeAtLiveTime) {
                    Mp3ListenerNative.reprime(handle)
                    resumeAtLiveTime = false
                    LogManager.addLog("DEBUG", "MP3 listener", "Output resumed after a route gap without resetting device or network clocks")
                }
                val target = Mp3OutputClock.correctedUs(presentation, route?.bluetooth == true, advance)
                check(Mp3ListenerNative.render(handle, target, pcm, if (measuredBlock) peaks else null)) { "MP3 native render failed" }
                rendered = true
            } else pcm.fill(0)
            offset = 0
        }
        if (offset < pcm.size) {
            // Некоторые выходы не подтверждают маршрут без записи в AudioTrack. Пока выход неизвестен, пишем тишину.
            if (routeMissing && rendered) {
                pcm.fill(0, fromIndex = offset); measuredBlock = false
            }
            val first = clock.presentationUs(written, now)
            val count = track.write(pcm, offset, pcm.size - offset, AudioTrack.WRITE_NON_BLOCKING)
            if (count == AudioTrack.ERROR_DEAD_OBJECT) throw Mp3OutputLost("AudioTrack write returned DEAD_OBJECT")
            check(count >= 0 && count <= pcm.size - offset && count % 2 == 0) { "MP3 AudioTrack write=$count" }
            if (count > 0) {
                if (routeMissing && rendered) resumeAtLiveTime = true
                reference.accepted(track, pcm, offset, count)
                offset += count; written += count / 2
                lastEndUs = first + Mp3OutputClock.frameUs((count / 2).toLong())
                // Только записанный блок. Опережение меняет PCM, но не физический момент показа его пика.
                if (offset == pcm.size && measuredBlock) meter.queue(lastEndUs, peaks[0], peaks[1])
            }
        }
        if (!routeMissing && !routing.waiting && written > clock.head && now - lastProgressUs >= 1_000_000)
            throw Mp3OutputLost("Audio output stalled route=${route?.type} head=${clock.head} written=$written underruns=${track.underrunCount}")
        if (ready && now - lastDiagnosticUs >= 10_000_000) {
            lastDiagnosticUs = now
            LogManager.addLog("DEBUG", "MP3 listener", "Output latency_us=${clock.presentationUs(written, now) - now} " +
                "measured=${clock.measured} route=${route?.type} base_advance_ms=${Mp3OutputClock.BASE_ADVANCE_MS} " +
                "bt_advance_ms=$advance underruns=${track.underrunCount}")
        }
        return offset == pcm.size && clock.head >= written && now >= lastEndUs
    }

    override fun close() {
        try { reference.close() }
        finally { track.release() }
    }
}

/** JNI-рукоятка принадлежит только worker. Kotlin не декодирует и не интерпретирует сетевой протокол. */
internal object Mp3ListenerNative {
    external fun open(group: ByteArray, peer: ByteArray, session: Long): Long
    external fun receive(handle: Long, event: ByteArray): Boolean
    external fun tick(handle: Long): Boolean
    external fun snapshot(handle: Long, values: LongArray): ByteArray?
    external fun needsOutput(handle: Long): Boolean
    external fun volume(handle: Long, percent: Int)
    external fun vadDuck(handle: Long, db: Int, holdMs: Int)
    external fun reprime(handle: Long)
    external fun render(handle: Long, presentationUs: Long, pcm: ShortArray, meter: FloatArray?): Boolean
    external fun stop(handle: Long)
    external fun destroy(handle: Long)
}

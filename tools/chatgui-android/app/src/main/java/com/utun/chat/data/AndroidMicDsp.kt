package com.utun.chat.data

import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.media.AudioTimestamp
import android.media.AudioRecord
import android.media.AudioRecordingConfiguration
import android.media.MediaRecorder
import android.os.Build
import android.media.AudioTrack
import java.util.concurrent.atomic.AtomicLong

/** Общий с desktop пресет. Software AEC используется на raw встроенном входе.
 * Системные голосовые маршруты гарнитур оставляем на прежнем тракте. */
internal object AndroidMicDsp {
    const val DEFAULT = 63
    private val nextRender = AtomicLong()
    @Volatile private var enabledStages = DEFAULT

    fun applyPath(path: AudioPath) {
        settings(path.stages)
        nativeDynamics(path.gain, path.rise)
        AudioPath.current = path
    }

    fun settings(mask: Int) {
        enabledStages = mask and DEFAULT
        nativeSettings(enabledStages)
    }

    fun noiseSuppressionEnabled(): Boolean = enabledStages and 2 != 0

    fun supportsRaw(manager: AudioManager) =
        manager.getProperty(AudioManager.PROPERTY_SUPPORT_AUDIO_SOURCE_UNPROCESSED) == "true"

    fun preferredSource(manager: AudioManager): Int? =
        if (supportsRaw(manager)) MediaRecorder.AudioSource.UNPROCESSED
        else if (Build.VERSION.SDK_INT >= 29) MediaRecorder.AudioSource.VOICE_RECOGNITION
        else null

    /** Одна политика звонка и акустической проверки. Не считаем не поддержанный телефоном
     * запрос UNPROCESSED доказательством чистого входа. null означает VOICE_COMMUNICATION. */
    fun callSource(manager: AudioManager, mic: AudioPath.Mic): Int? {
        if (mic == AudioPath.Mic.ANDROID) return null
        if (mic == AudioPath.Mic.RECOGNITION && Build.VERSION.SDK_INT >= 29) return MediaRecorder.AudioSource.VOICE_RECOGNITION
        val available = preferredSource(manager)
        if (mic == AudioPath.Mic.CLEAN && available != MediaRecorder.AudioSource.UNPROCESSED)
            LogManager.addLog("WARN", "aec", "UNPROCESSED unsupported, fallback source=$available")
        return available
    }

    /** Для VOICE_RECOGNITION не запускаем второй DSP, пока Android не подтвердил отсутствие активных эффектов. */
    fun verifiedSource(source: Int, config: AudioRecordingConfiguration?): Boolean {
        if (source == MediaRecorder.AudioSource.UNPROCESSED) return true
        return source == MediaRecorder.AudioSource.VOICE_RECOGNITION && Build.VERSION.SDK_INT >= 29 &&
            config != null && config.effects.isEmpty() && config.clientEffects.isEmpty()
    }

    fun verifiedSource(record: AudioRecord): Boolean =
        verifiedSource(record.audioSource, if (Build.VERSION.SDK_INT >= 29) record.activeRecordingConfiguration else null)

    private fun needsReference() = enabledStages and 5 != 0
    private fun renderDevice(device: AudioDeviceInfo?) = device?.takeIf {
        it.type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER || it.type == AudioDeviceInfo.TYPE_BUILTIN_EARPIECE
    }?.id ?: 0

    /** Владеет один capture worker. В быстром режиме DSP использует 10 мс и ждёт следующий блок только для шумоподавления. */
    class Input(private val channels: Int, private val lowLatency: Boolean = false, private val testMask: Int? = null) : AutoCloseable {
        // Только для изолированной проверки. Черновик не меняет ни глобальные флаги, ни чужие процессоры.
        private val monitor = testMask?.let { IntArray(2) }
        val hasReference get() = monitor?.get(0) == 1
        val missingTail get() = monitor?.get(1) ?: 0
        private var processor = 0L
        private var previous: MicrophoneCapture.Frame? = null
        private var outputRoute = 0
        private var failed = false

        /** В акустическом тесте выделяем состояние до первого чтения PCM. */
        fun prepare(): Boolean {
            if (processor != 0L) return true
            if (failed) return false
            processor = nativeOpen(channels, lowLatency)
            failed = processor == 0L
            if (failed) LogManager.addLog("ERROR", "aec", "Cannot start Android microphone DSP channels=$channels")
            return !failed
        }

        fun process(frame: MicrophoneCapture.Frame, route: Int): MicrophoneCapture.Frame? {
            if (!frame.prepared || frame.timeNs <= 0 || !frame.hasCapture) {
                close()
                return frame.copy(prepared = false)
            }
            if (failed) return frame.copy(prepared = false)
            val prev = previous
            if (prev != null && (prev.generation != frame.generation || prev.sequence + prev.pcm.size / channels != frame.sequence ||
                    outputRoute != route)) {
                if (processor != 0L && outputRoute == route && prev.sequence + prev.pcm.size / channels == frame.sequence)
                    nativeReanchor(processor)
                else close()
            }
            if (!prepare()) return frame.copy(prepared = false)
            val metadata = previous
            previous = frame
            outputRoute = route
            val out = ShortArray(frame.pcm.size)
            // Смена шумоподавления на лету может изменить задержку. PTS берём от выхода DSP.
            val source = when (val age = nativeCapture(processor, route, frame.timeNs / 1000, frame.pcm, out, testMask ?: -1, monitor)) {
                -1 -> return null
                0 -> frame
                1 -> checkNotNull(metadata) { "Android mic DSP returned an unknown previous block" }
                else -> error("Android mic DSP failed result=$age channels=$channels lowLatency=$lowLatency")
            }
            return source.copy(pcm = out, prepared = true)
        }

        override fun close() {
            if (processor != 0L) nativeClose(processor)
            processor = 0L; previous = null
        }
    }

    /** PCM, реально принятый AudioTrack/AAudio. Для уже доступной точной шкалы используйте publish. */
    class Output : AutoCloseable {
        private val id = nextRender.incrementAndGet()
        private val stamp = AudioTimestamp()
        private var written = 0L
        private var lastStampUs = 0L
        private var firstStampUs = 0L
        private var stampFrame = 0L
        private var lastRoute = 0

        fun accepted(track: AudioTrack, pcm: ShortArray, offset: Int, count: Int) {
            if (count <= 0) return
            val first = written
            written += count / 2
            if (!needsReference()) return
            val route = renderDevice(track.routedDevice)
            val now = System.nanoTime() / 1000
            if (route != lastRoute || now - lastStampUs > 100_000) {
                lastStampUs = now
                if (route != lastRoute) { nativeRemoveReference(id); firstStampUs = 0; lastRoute = route }
                if (route != 0 && track.getTimestamp(stamp)) {
                    val measured = stamp.nanoTime / 1000
                    val predicted = firstStampUs + (stamp.framePosition - stampFrame) * 1000 / 48
                    val error = measured - predicted
                    firstStampUs = if (firstStampUs == 0L || kotlin.math.abs(error) > 5000) measured
                        else predicted + (error / 8).coerceIn(-100, 100)
                    stampFrame = stamp.framePosition
                }
            }
            if (route == 0) return
            val head = track.playbackHeadPosition.toLong() and 0xffffffffL
            val queued = (first - head).coerceIn(0, track.bufferSizeInFrames.toLong())
            val estimated = if (firstStampUs > 0) firstStampUs + (first - stampFrame) * 1000 / 48 else now + queued * 1000 / 48
            if (estimated in (now - 100_000)..(now + 200_000)) nativeRender(id, route, estimated, pcm, offset, count, 2)
        }

        fun publish(route: Int, type: Int, timeUs: Long, pcm: ShortArray, offset: Int, count: Int) {
            if (needsReference() && route > 0 && timeUs > 0 && count > 0 &&
                (type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER || type == AudioDeviceInfo.TYPE_BUILTIN_EARPIECE))
                nativeRender(id, route, timeUs, pcm, offset, count, 1)
        }

        override fun close() { nativeRemoveReference(id) }
    }

    fun beginProbe() { nativeProbe(null) }
    fun endProbe(): LongArray = LongArray(4).also(::nativeProbe)

    private external fun nativeReanchor(handle: Long)
    private external fun nativeDynamics(gain: Int, rise: Int)
    private external fun nativeProbe(output: LongArray?)
    private external fun nativeSettings(mask: Int)
    private external fun nativeOpen(channels: Int, lowLatency: Boolean): Long
    private external fun nativeClose(handle: Long)
    private external fun nativeCapture(handle: Long, route: Int, firstUs: Long, pcm: ShortArray, out: ShortArray,
                                       testMask: Int, monitor: IntArray?): Int
    private external fun nativeRender(owner: Long, route: Int, firstUs: Long, pcm: ShortArray, offset: Int, count: Int, channels: Int)
    private external fun nativeRemoveReference(owner: Long)
}

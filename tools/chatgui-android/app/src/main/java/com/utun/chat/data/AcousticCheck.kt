package com.utun.chat.data

import android.annotation.SuppressLint
import android.content.Context
import android.media.AudioDeviceInfo
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRecord
import android.media.AudioTimestamp
import android.media.MediaRecorder.AudioSource
import android.os.Build
import android.os.Process
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.LockSupport
import kotlin.math.min
import kotlin.random.Random
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext

/** Локальный тест громкой связи. Метка старта ставится в микшере, конец — чтение
 * порции с совпавшим отсчётом до DSP. За пределы проверки микрофонный PCM не выходит. */
internal object AcousticCheck {
    private val running = AtomicBoolean()

    data class Result(val samples: List<Double>, val output: AudioPath.Playback, val input: AudioPath.Capture,
                      val breaks: Int, val volume: Int, val maxVolume: Int, val processedMs: Double?,
                      val paired: Int, val blocks: Int) {
        val valid = samples.filter { it > 0 }.sorted()
        val p95 get() = valid.takeIf { it.isNotEmpty() }?.let { it[(it.size * 95 - 1) / 100] }
    }

    /** Параллельная ветвь на чистом входе. Привязывает время выдачи Adaptive к последовательности
     * PCM до DSP. Поиск исходной метки не зависит от того, удалось ли её подавить. */
    private class Monitor(private val path: AudioPath, private val route: Int, private val compressor: CompressorMonitor) : AutoCloseable {
        private val mask = path.stages
        private val dsp = AndroidMicDsp.Input(1, true, mask)
        private val clock = CallCaptureClock()
        private val block = ShortArray(480)
        private val delivered = LongArray(128) // 1,28 с, окно поиска не превышает 500 мс.
        private var position = 0L
        private var used = 0
        private val needsReference = mask and 5 != 0
        var paired = 0
            private set
        var blocks = 0
            private set

        var late = 0
            private set
        var maxTail = 0
            private set

        fun prepare() = check(dsp.prepare()) { "Acoustic DSP unavailable" }

        fun accept(pcm: ShortArray, count: Int, meta: LongArray, countReference: Boolean) {
            var offset = 0
            while (offset < count) {
                val n = min(count - offset, block.size - used)
                pcm.copyInto(block, used, offset, offset + n)
                used += n
                offset += n
                if (used < block.size) continue
                val pts = clock.firstSampleUs(position, used, meta[2] / 1000, meta[0], meta[1] / 1000)
                val frame = MicrophoneCapture.Frame(block, pts * 1000, position, prepared = true)
                val output = dsp.process(frame, route)
                if (output != null) {
                    check(output.prepared) { "Acoustic DSP unavailable" }
                    delivered[(output.sequence / 480 % delivered.size).toInt()] = System.nanoTime()
                    compressor.accept(output.pcm, output.pcm.size, path)
                }
                if (countReference && needsReference) {
                    blocks++
                    if (dsp.hasReference) paired++
                    else if (dsp.missingTail > 0) {
                        late++
                        maxTail = maxOf(maxTail, dsp.missingTail)
                    }
                }
                position += used
                used = 0
            }
        }

        fun elapsedMs(distance: Int, start: Long): Double? {
            val sequence = position + used - distance
            val end = delivered[(sequence / 480 % delivered.size).toInt()]
            return if (end > start) (end - start) / 1e6 else null
        }
        override fun close() = dsp.close()
    }

    // Короткое окно сглаженного шума из двух источников, как на стенде.
    private fun noise(out: ShortArray, random: Random, level: Int) {
        var previous = 0f
        var state = 0f
        for (i in out.indices) {
            val x = random.nextFloat() + random.nextFloat() - 1f
            state = .55f * state + .45f * (x + previous)
            previous = x
            out[i] = (state * level).toInt().toShort()
        }
    }

    /** Оба теста открывают только общий микрофон и освобождают даже частично созданный тракт. */
    private class TestInput : AutoCloseable {
        var record: AudioRecord? = null
        var fast: FastMicrophone? = null
        var effects: RecordingEffects? = null
        private var requested = 0

        @SuppressLint("MissingPermission")
        fun open(am: AudioManager, path: AudioPath, checkActive: () -> Unit, message: Boolean = false) {
            requested = path.requestedFrames
            val source = if (message) AudioSource.MIC else AndroidMicDsp.callSource(am, path.input) ?: AudioSource.VOICE_COMMUNICATION
            if (!message && source != AudioSource.VOICE_COMMUNICATION) fast = FastMicrophone.open(am, source, requested)
            if (fast != null) {
                val mic = checkNotNull(fast)
                while (mic.configuration() == 0) {
                    checkActive()
                    Thread.sleep(10)
                }
                if (mic.configuration() < 0) {
                    mic.close()
                    fast = null
                }
            }
            if (fast == null) {
                val minBytes = AudioRecord.getMinBufferSize(48000, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT)
                check(minBytes > 0) { "AudioRecord unavailable" }
                val presets = if (message || source == AudioSource.VOICE_COMMUNICATION) listOf(source)
                    else listOf(source, AudioSource.VOICE_RECOGNITION, AudioSource.VOICE_COMMUNICATION).distinct()
                for (preset in presets) {
                    try {
                        record = AudioRecord(preset, 48000, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT, maxOf(3840, 2 * minBytes))
                        if (record?.state == AudioRecord.STATE_INITIALIZED) break
                        LogManager.addLog("WARN", "Acoustic", "AudioRecord uninitialized source=$preset")
                        record?.release()
                        record = null
                    } catch (e: IllegalArgumentException) {
                        LogManager.addLog("WARN", "Acoustic", "AudioRecord rejected source=$preset: $e")
                    }
                }
                val audio = checkNotNull(record) { "Cannot initialize AudioRecord" }
                audio.startRecording()
                check(audio.recordingState == AudioRecord.RECORDSTATE_RECORDING) { "Microphone did not start" }
                effects = RecordingEffects(audio, !message)
            }
        }

        fun capture(pcm: ShortArray, count: Int): AudioPath.Capture {
            var peak = 0
            for (i in 0 until count) peak = maxOf(peak, kotlin.math.abs(pcm[i].toInt()))
            val db = if (peak == 0) -120 else (20 * kotlin.math.log10(peak / 32768.0)).toInt()
            return AudioPath.capture(fast?.meta, fast?.source ?: record!!.audioSource, fast != null || effects?.clean == true,
                effects?.system, -1, db, record?.bufferSizeInFrames ?: 0, requested)
        }

        override fun close() {
            try { effects?.close() }
            finally {
                try { fast?.close() }
                finally { record?.release() }
            }
        }
    }

    /** Проверка уровня без динамика, отправки и записи сообщения. Ручки меняют только местный экземпляр. */
    suspend fun listen(context: Context, report: (AudioPath.Capture) -> Unit, path: () -> AudioPath,
                       message: () -> CompressorMonitor.Message?) = withContext(Dispatchers.IO) {
        val am = context.getSystemService(AudioManager::class.java)
        val coroutine = currentCoroutineContext()
        fun checkActive() {
            coroutine.ensureActive()
            if (AudioPath.inCall || AudioPath.phone != AudioPath.PhoneUse.FREE)
                throw kotlinx.coroutines.CancellationException("Compressor test stopped for call")
        }
        check(am.mode == AudioManager.MODE_NORMAL && !am.isMicrophoneMute) { "Microphone busy or muted" }
        check(running.compareAndSet(false, true)) { "Audio test already running" }
        try {
            checkActive()
            CompressorMonitor().use { monitor ->
                monitor.prepare(path(), message())
                checkActive()
                TestInput().use { input ->
                    input.open(am, path(), ::checkActive, message() != null)
                    LogManager.addLog("INFO", "Compressor", "Microphone test started shared=true fast=${input.fast != null}")
                    val pcm = ShortArray(960)
                    var last = System.nanoTime()
                    var nextMode = last
                    var nextMeter = last
                    while (true) {
                        checkActive()
                        val now = System.nanoTime()
                        if (now >= nextMode) {
                            check(am.mode == AudioManager.MODE_NORMAL) { "Microphone mode changed" }
                            nextMode = now + 200_000_000L
                        }
                        val n = input.fast?.read(pcm, 0) ?: input.record!!.read(pcm, 0, pcm.size, AudioRecord.READ_NON_BLOCKING)
                        check(n >= 0 && now - last < 2_000_000_000L) { "Microphone lost $n" }
                        if (n == 0) { LockSupport.parkNanos(1_000_000L); continue }
                        last = now
                        if (now >= nextMeter) {
                            input.effects?.update()
                            report(input.capture(pcm, n))
                            nextMeter = now + 150_000_000L
                        }
                        monitor.accept(pcm, n, path(), message())
                    }
                }
            }
        } finally {
            running.set(false)
            LogManager.addLog("INFO", "Compressor", "Microphone test stopped")
        }
    }

    @SuppressLint("MissingPermission")
    suspend fun measure(context: Context, path: AudioPath, trials: Int = 12,
                        buffers: ((AudioPath.Playback, AudioPath.Capture) -> Unit)? = null,
                        report: (Result) -> Unit) = withContext(Dispatchers.IO) {
        check(Build.VERSION.SDK_INT >= 31) { "Communication route API unavailable" }
        val am = context.getSystemService(AudioManager::class.java)
        val speaker = am.availableCommunicationDevices.first { it.type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER }
        check(am.mode == AudioManager.MODE_NORMAL && !AudioPath.inCall && AudioPath.phone == AudioPath.PhoneUse.FREE) { "Audio route is busy" }
        check(running.compareAndSet(false, true)) { "Acoustic test already running" }
        val coroutine = currentCoroutineContext()
        var routed = false
        var output: CallAudioOutput? = null
        val microphone = TestInput()
        val compressor = CompressorMonitor()
        var monitor: Monitor? = null
        var writer: Thread? = null
        val done = AtomicBoolean()
        val fault = AtomicReference<Throwable?>()
        val request = AtomicBoolean()
        val mark = AtomicLong()
        val signal = ShortArray(960)
        val markers = Random(126)
        fun checkActive() {
            coroutine.ensureActive()
            if (AudioPath.inCall || AudioPath.phone != AudioPath.PhoneUse.FREE)
                throw kotlinx.coroutines.CancellationException("Acoustic check stopped for call")
            fault.get()?.let { throw it }
        }
        try {
            if (buffers != null) compressor.prepare(path)
            checkActive()
            am.mode = AudioManager.MODE_IN_COMMUNICATION
            routed = am.setCommunicationDevice(speaker)
            check(routed) { "Speaker request rejected" }
            val until = System.nanoTime() + 1_500_000_000L
            while (am.communicationDevice?.id != speaker.id && System.nanoTime() < until) {
                checkActive()
                Thread.sleep(25)
            }
            check(am.communicationDevice?.id == speaker.id) { "Speaker route not confirmed" }
            checkActive()
            val volume = am.getStreamVolume(AudioManager.STREAM_VOICE_CALL)
            val maximum = am.getStreamMaxVolume(AudioManager.STREAM_VOICE_CALL)
            check(volume > 0 && !am.isMicrophoneMute) { "Speaker or microphone muted" }
            microphone.open(am, path, ::checkActive)
            val fast = microphone.fast
            val record = microphone.record
            val effects = microphone.effects
            checkActive()
            val out = CallAudioOutput.open(am, speaker.id, true, path, probe = true).also { output = it }
            LogManager.addLog("INFO", "Acoustic", "Test backend=${out.name} requestedExclusive=${path.exclusive} " +
                "shared=${out.shared} directMarker=${out.fast} callReserveApplied=false")
            if (!out.fast) {
                out.setPreferredDevice(speaker)
                out.setBufferSizeInFrames(1920)
                out.play()
            }
            if (out.fast && fast != null && path.stages and 7 != 0) monitor = Monitor(path, speaker.id, compressor)
            monitor?.prepare()
            val stamp = AudioTimestamp()
            val silence = ShortArray(960)
            writer = Thread({
                try {
                    Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO)
                    val generator = Random(53)
                    val lead = ShortArray(960)
                    var run = 0
                    while (!done.get() && !AudioPath.inCall) {
                        if (out.fast) {
                            // Только подача метки и опоры AEC. Генератор в callback не зависит от очереди звонка.
                            val at = if (request.getAndSet(false)) out.marker(signal) else out.marker()
                            check(at >= 0) { "Acoustic stream lost or marker busy" }
                            if (at > 0) mark.set(at)
                            LockSupport.parkNanos(2_000_000L)
                            continue
                        }
                        if (request.getAndSet(false)) run = 5
                        val pcm = when (run) {
                            1 -> signal
                            2 -> silence
                            else -> lead.also { noise(it, generator, 6400) }
                        }
                        if (run > 0) run--
                        var offset = 0
                        while (offset < pcm.size && !done.get() && !AudioPath.inCall) {
                            val before = System.nanoTime()
                            val n = out.write(pcm, offset, pcm.size - offset)
                            check(n >= 0) { "Acoustic write failed $n" }
                            if (n > 0 && offset == 0 && pcm === signal) mark.set(before)
                            offset += n
                            if (n == 0) LockSupport.parkNanos(500_000L)
                        }
                    }
                } catch (e: Exception) { fault.set(e) }
            }, "utun-acoustic-mix").also { it.start() }
            val pcm = ShortArray(24000)
            val read = ShortArray(480)
            val arrival = LongArray(pcm.size)
            val results = mutableListOf<Double>()
            var breaks = 0
            var previousLoss = 0L
            var lastData = System.nanoTime()
            val warm = lastData + 800_000_000L
            var nextRoute = 0L
            var nextMeter = 0L
            var peak = 0
            var maxBacklog = 0L
            var used = 0
            var pending = false
            var last = 0L
            fun losses() = out.underrunCount.toLong() + out.missing + out.refLost + (fast?.meta?.get(5) ?: 0L)
            while (results.size < trials) {
                checkActive()
                val now = System.nanoTime()
                if (now >= nextRoute) {
                    check(am.communicationDevice?.id == speaker.id && am.mode == AudioManager.MODE_IN_COMMUNICATION) { "Speaker changed" }
                    effects?.update()
                    out.getTimestamp(stamp)
                    if (now >= warm) {
                        check(out.routedDevice?.id == speaker.id) { "Incorrect physical output" }
                        if (record != null) check(record.routedDevice?.type == AudioDeviceInfo.TYPE_BUILTIN_MIC) { "Incorrect input" }
                    }
                    nextRoute = now + 100_000_000
                }
                val n = fast?.read(read, 0) ?: record!!.read(read, 0, read.size, AudioRecord.READ_NON_BLOCKING)
                val at = fast?.meta?.get(2) ?: System.nanoTime()
                check(n >= 0 && now - lastData < 2_000_000_000) { "Microphone lost $n" }
                if (n == 0) { LockSupport.parkNanos(500_000); continue }
                lastData = now
                if (monitor != null) monitor.accept(read, n, checkNotNull(fast).meta, at >= warm)
                else compressor.accept(read, n, path)
                if (buffers != null && now >= nextMeter) {
                    buffers(out.playback(reservePcm = 0), microphone.capture(read, n))
                    nextMeter = now + 150_000_000L
                }
                if (at < warm || at < last) continue
                if (!pending) {
                    if (now - last < 600_000_000L) continue
                    check(out.routedDevice?.id == speaker.id) { "Speaker changed" }
                    check(am.getStreamVolume(AudioManager.STREAM_VOICE_CALL) == volume) { "Volume changed" }
                    if (results.isEmpty()) previousLoss = losses()
                    // Даже при отставании DSP старый отклик не может подтвердить новый сигнал.
                    noise(signal, markers, 8500)
                    mark.set(0)
                    maxBacklog = 0
                    last = System.nanoTime()
                    request.set(true)
                    pending = true
                    used = 0
                    peak = 0
                    continue
                }
                maxBacklog = maxOf(maxBacklog, now - at)
                val size = min(n, pcm.size - used)
                read.copyInto(pcm, used, 0, size)
                arrival.fill(at, used, used + size)
                for (i in 0 until size) peak = maxOf(peak, kotlin.math.abs(read[i].toInt()))
                used += size
                if (used < pcm.size) continue
                out.getTimestamp(stamp)
                val start = mark.get()
                val index = FastInput.locate(signal, pcm, used)
                val elapsed = if (start > last && index >= 0) (arrival[index] - start) / 1e6 else -1.0
                val currentLoss = losses()
                val broken = currentLoss != previousLoss || maxBacklog > 100_000_000L
                previousLoss = currentLoss
                LogManager.addLog("DEBUG", "Acoustic", "micPeak=$peak mixPeak=${out.peak} input=${fast?.meta?.get(3)} " +
                    "backlogUs=${maxBacklog/1000} inputXrun=${fast?.meta?.get(5)} speaker=${out.routedDevice?.id} " +
                    "mode=${am.mode} markerDelay=${(start - last)/1000000}")
                if (broken) breaks++
                results += when {
                    broken -> -2.0
                    elapsed in 0.1..500.0 -> elapsed
                    else -> -1.0
                }
                pending = false
                val play = out.playback(reservePcm = 0)
                val capture = microphone.capture(read, n)
                val processed = if (results.last() > 0) monitor?.elapsedMs(used - index + n - size, start) else null
                val result = Result(results.toList(), play, capture, breaks, volume, maximum, processed,
                    monitor?.paired ?: 0, monitor?.blocks ?: 0)
                LogManager.addLog(if (results.last() > 0) "INFO" else "WARN", "Acoustic",
                    "probe=${results.size} ms=${results.last()} index=$index start=$start output=$play input=$capture " +
                    "breaks=$breaks volume=$volume/$maximum processedMs=$processed ref=${result.paired}/${result.blocks} " +
                    "lateBlocks=${monitor?.late ?: 0} maxMissingTail=${monitor?.maxTail ?: 0}")
                report(result)
            }
        } finally {
            done.set(true)
            writer?.join()
            fun release(name: String, action: () -> Unit) = runCatching(action).onFailure {
                LogManager.addLog("ERROR", "Acoustic", "Cannot release $name: $it")
            }
            release("processor") { monitor?.close() }
            release("compressor") { compressor.close() }
            release("microphone") { microphone.close() }
            release("playback") { output?.release() }
            release("speaker") { if (routed && !AudioPath.inCall) am.clearCommunicationDevice() }
            release("mode") { if (am.mode == AudioManager.MODE_IN_COMMUNICATION && !AudioPath.inCall) am.mode = AudioManager.MODE_NORMAL }
            running.set(false)
            LogManager.addLog("INFO", "Acoustic", "Test stopped, audio devices released")
        }
    }
}

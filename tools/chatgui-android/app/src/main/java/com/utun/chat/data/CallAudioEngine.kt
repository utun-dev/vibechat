package com.utun.chat.data

import android.content.Context
import android.media.AudioDeviceInfo
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRecord
import android.media.AudioRouting
import android.media.AudioTimestamp
import android.media.AudioTrack
import android.media.MediaRecorder
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock
import com.utun.chat.ChatApplication

/**
 * Два независимых направления звонка. Микрофон читает доступные порции, Adaptive получает
 * 480 кадров. Ядро получает 960 кадров с исходными PTS и маской mute после выбора владельца AEC.
 * На основном динамике пробуем AAudio с нативным микшером. Для других маршрутов сохраняем AudioTrack.
 *
 * Reporter раз в 200 мс снимает аппаратный timestamp и регулирует размер буфера устройства
 * независимо от уровня логов. Аппаратные часы задают время вывода конца записанного PCM;
 * оценка по playback head допустима лишь до первого принятого timestamp за этот запуск.
 * При смене выхода сохраняются native JB и общий счётчик PCM, его старый аппаратный якорь снимается.
 * Stop ждёт capture/playback и вложенный reporter до освобождения устройств и native-стека.
 * При незавершённой очистке сохраняет владельцев и бросает ошибку; CallService повторяет stop,
 * а новый start сначала обязан завершить прежний stop.
 */
class CallAudioEngine {

    companion object {
        const val SAMPLE_RATE = 48000
        const val FRAME_MS = 20
        const val FRAME_SAMPLES = SAMPLE_RATE * FRAME_MS / 1000   // 960

    }

    private val recordLock = ReentrantLock()
    private val trackLock = ReentrantLock()
    @Volatile private var audioRecord: AudioRecord? = null
    @Volatile private var fastMic: FastMicrophone? = null
    private var effects: RecordingEffects? = null
    private var openedRoute = AudioRoute.EARPIECE
    private var path = AudioPath()
    private var previousShortage = 0L
    private var routeMemory: AudioRouteMemory? = null
    private var captureThread: Thread? = null
    @Volatile private var audioTrack: CallAudioOutput? = null
    private var playThread: Thread? = null
    private var prevMode: Int = AudioManager.MODE_NORMAL
    private var prevSpeaker: Boolean = false
    private var modeOwned = false // Main: прежний AudioManager mode/speaker ещё надо восстановить.

    /** Маршрутизация аудио-выхода (динамик/громкая/гарнитура). */
    val router = CallAudioRouter()

    @Volatile private var active = false
    @Volatile private var callId = 0L
    @Volatile private var captureReady = false
    @Volatile private var playReady = false
    private var duplexReady = false // только main

    @Volatile private var muted = false

    @Volatile private var wantedWired = false
    @Volatile private var wiredActive = false

    // Общая шкала PCM 48 кГц, независимо от частоты устройства.
    @Volatile private var playFramesWritten = 0L
    @Volatile private var playFramesPlayed = 0L
    @Volatile private var capFramesRead = 0L
    private var playbackBuffer: CallPlaybackBuffer? = null // под trackLock
    @Volatile private var routeGeneration = 0L
    @Volatile private var lastUnmuteUs = 0L
    @Volatile private var confirmedDevice: AudioDeviceInfo? = null
    private val confirmedDeviceId get() = confirmedDevice?.id ?: 0
    @Volatile private var systemMode = AudioManager.MODE_NORMAL
    private var modeListener: AudioManager.OnModeChangedListener? = null
    private val held get() = router.telecom?.held == true || systemMode == AudioManager.MODE_IN_CALL ||
        AudioPath.phone == AudioPath.PhoneUse.TALKING
    private var communicationListener: AudioManager.OnCommunicationDeviceChangedListener? = null
    private val outputPosition = CallOutputPosition() // writer; reporter читает под trackLock
    private var outputRecovery = CallOutputRecovery()
    private data class OutputSample(val atUs: Long, val generation: Long, val latency: CallOutputLatency)
    @Volatile private var outputSample: OutputSample? = null
    @Volatile private var startElapsedMs = 0L
    private val mainHandler = Handler(Looper.getMainLooper())
    private val trackRouteListener = AudioRouting.OnRoutingChangedListener { output ->
        withDeviceLock(trackLock) {
            val track = audioTrack
            if (active && track != null && output === track.track) try {
                val device = track.routedDevice
                if (Build.VERSION.SDK_INT < 31) confirmedDevice = device
                LogManager.addLog("INFO", "CallAudio", "playback routed id=$callId backend=${track.name} " +
                    "device=${device?.id}/${device?.type} communication=$confirmedDeviceId selected=${router.route}")
            } catch (e: Exception) {
                LogManager.addLog("WARN", "CallAudio", "playback routing diagnostic failed id=$callId: $e")
            }
        }
    }
    private val recordRouteListener = AudioRouting.OnRoutingChangedListener { input ->
        withDeviceLock(recordLock) {
            val record = audioRecord
            if (active && record != null && input === record) try {
                val device = record.routedDevice
                LogManager.addLog("INFO", "CallAudio", "capture routed id=$callId device=${device?.id}/${device?.type} " +
                    "preferred=${record.preferredDevice?.id} communication=$confirmedDeviceId selected=${router.route} wired=$wiredActive")
            } catch (e: Exception) {
                LogManager.addLog("WARN", "CallAudio", "capture routing diagnostic failed id=$callId: $e")
            }
        }
    }
    private val failed = AtomicBoolean(false)
    /** Первый сбой worker: call ID и причина на main. Владелец должен остановить/завершить звонок. */
    var onFailure: ((Long, String) -> Unit)? = null

    fun isActive(): Boolean = active

    /** Снимок задержки для id, не старше 500 мс и из текущего выхода; неизвестные поля равны -1. */
    fun outputLatency(id: Long): CallOutputLatency {
        val sample = outputSample
        return if (active && id == callId && sample != null && sample.generation == routeGeneration &&
            System.nanoTime() / 1000 - sample.atUs in 0..500_000) sample.latency else CallOutputLatency()
    }

    /** Поздняя Telecom Connection: снять собственные mode/глобальный маршрут, затем передать владение.
     * Отказ передаётся через onFailure; stop сохраняет неподтверждённые ресурсы для повторной очистки. */
    fun bindTelecom(connection: UtunConnection) {
        if (!active || router.telecom === connection) return
        try {
            if (router.telecom == null) {
                val am = ChatApplication.instance.getSystemService(Context.AUDIO_SERVICE) as AudioManager
                am.mode = AudioManager.MODE_NORMAL
                modeOwned = false
            }
            router.bindTelecom(connection)
        } catch (e: Exception) {
            reportFailure(callId, "Telecom routing handoff failed: $e")
        }
    }

    val diagnostics: String get() =
        "active=$active ready=$captureReady/$playReady capture=$capFramesRead play=$playFramesWritten " +
            "workers=${captureThread?.isAlive}/${playThread?.isAlive} " +
            "recordOwned=${audioRecord != null} trackOwned=${audioTrack != null} route=${router.route}"

    /** SDK-вызовы workers не задерживают main: маршрут/замер повторяется только для того же активного звонка. */
    private fun withDeviceLock(lock: ReentrantLock, work: () -> Unit) {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            lock.withLock(work)
        } else if (lock.tryLock()) {
            try { work() } finally { lock.unlock() }
        } else {
            val id = callId
            if (active && !mainHandler.postDelayed({ if (active && callId == id) withDeviceLock(lock, work) }, 50)) {
                LogManager.addLog("ERROR", "CallAudio", "device action retry rejected id=$id")
            }
        }
    }

    /** Mute применяется в native после AEC/AGC; настоящий микрофон продолжает обучать обработку. */
    fun setMuted(m: Boolean) {
        if (muted == m) return
        if (!m) lastUnmuteUs = System.nanoTime() / 1000
        muted = m
        LogManager.addLog("INFO", "CallAudio", "mute ${if (m) "on" else "off"}")
    }

    fun isMuted(): Boolean = muted

    /** Main: остановить прежний запуск, подготовить маршрут и запустить независимые RX/TX.
     * true — workers запущены; ошибки внутри них приходят через onFailure. false — синхронный отказ старта.
     * Ошибка очистки прежнего/частичного запуска бросается владельцу с сохранёнными ресурсами. id не равен нулю. */
    fun start(id: Long): Boolean {
        check(Looper.myLooper() == Looper.getMainLooper()) {
            LogManager.addLog("ERROR", "CallAudio", "start outside main id=$id")
            "Call audio start requires main"
        }
        require(id != 0L) {
            LogManager.addLog("ERROR", "CallAudio", "start rejected: zero call id")
            "Call id must be nonzero"
        }
        stop()
        startElapsedMs = SystemClock.elapsedRealtime()

        if (!NativeLib.callAudioStart(id)) {
            LogManager.addLog("ERROR", "CallAudio", "native callAudioStart failed id=$id")
            return false
        }
        val nativeMs = SystemClock.elapsedRealtime() - startElapsedMs

        AudioPath.inCall = true
        callId = id
        path = AudioPath.current
        routeGeneration = 0; outputSample = null; lastUnmuteUs = 0
        outputRecovery = CallOutputRecovery()
        muted = false
        failed.set(false)
        captureReady = false; playReady = false; duplexReady = false
        try {
            router.bindTelecom(TelecomCallManager.connectionFor(id))
            val ctx = ChatApplication.instance
            val am = ctx.getSystemService(Context.AUDIO_SERVICE) as AudioManager
            prevMode = am.mode
            prevSpeaker = am.isSpeakerphoneOn
            modeOwned = router.telecom == null
            var stageAt = SystemClock.elapsedRealtime()
            try {
                if (router.telecom == null) am.mode = AudioManager.MODE_IN_COMMUNICATION
            } catch (e: Exception) {
                LogManager.addLog("WARN", "CallAudio", "set audio mode failed: ${e.message}")
            }
            val modeMs = SystemClock.elapsedRealtime() - stageAt

            /* Маршрут выхода: автоследование за гарнитурой (воткнули → HEADSET,
             * вынули → сохранённый маршрут, по умолчанию тихая связь). */
            router.fallbackRoute = if (router.preferredRoute == AudioRoute.SPEAKER) AudioRoute.SPEAKER else AudioRoute.EARPIECE
            router.setAutoHeadset(true)
            stageAt = SystemClock.elapsedRealtime()
            router.start()
            val routeMs = SystemClock.elapsedRealtime() - stageAt

            playFramesWritten = 0L
            playFramesPlayed = 0L
            capFramesRead = 0L
            syncAecForRoute(router.route)

            wiredActive = router.telecom == null && router.route == AudioRoute.HEADSET && router.wiredInputDevice() != null
            wantedWired = wiredActive
            router.onInputDevice = { _ ->
                wantedWired = router.telecom == null && router.route == AudioRoute.HEADSET && router.wiredInputDevice() != null
            }
            router.onOutputDevice = { dev -> applyTrackOutputDevice(dev) }
            router.onRouteRequested = {
                withDeviceLock(trackLock) { playbackBuffer?.settle(SystemClock.elapsedRealtime()) }
            }

            val ready = Runnable {
                if (callId == id && active && !failed.get() && captureReady && playReady && !duplexReady) {
                    duplexReady = true
                    LogManager.addLog("INFO", "CallAudio", "duplex ready id=$id totalMs=${SystemClock.elapsedRealtime() - startElapsedMs}")
                }
            }
            active = true
            confirmedDevice = if (Build.VERSION.SDK_INT >= 31) am.communicationDevice else null
            if (Build.VERSION.SDK_INT >= 31) {
                val listener = AudioManager.OnCommunicationDeviceChangedListener { device ->
                    if (active && callId == id) {
                        val next = device?.id ?: 0
                        if (next != confirmedDeviceId) {
                            LogManager.addLog("INFO", "CallAudio", "output route confirmed id=$id device=$next type=${device?.type}")
                            confirmedDevice = device
                        }
                    }
                }
                communicationListener = listener
                am.addOnCommunicationDeviceChangedListener(ctx.mainExecutor, listener)
                val modes = AudioManager.OnModeChangedListener { mode ->
                    if (active && callId == id) {
                        LogManager.addLog("INFO", "CallAudio", "System mode $systemMode -> $mode id=$id")
                        systemMode = mode
                    }
                }
                modeListener = modes
                am.addOnModeChangedListener(ctx.mainExecutor, modes)
                systemMode = am.mode
            } else systemMode = AudioManager.MODE_NORMAL

            // У части HAL запуск динамика первым даёт немой VOICE_RECOGNITION (Q8).
            // Ждём только старта записи, не первый кадр. Заблокированный SDK не должен удерживать RX.
            val micStarted = java.util.concurrent.CountDownLatch(1)
            playThread = Thread({ runWorker(id, "play") {
                if (router.route == AudioRoute.SPEAKER && !micStarted.await(350, java.util.concurrent.TimeUnit.MILLISECONDS))
                    LogManager.addLog("WARN", "CallAudio", "Microphone start pending, continuing RX id=$id")
                trackLock.withLock {
                    if (!active) return@runWorker
                    outputPosition.reset()
                    updateOutputRoute()
                    openPlaybackOutput("start")
                    playReady = true
                    LogManager.addLog("INFO", "CallAudio",
                        "playback started id=$id totalMs=${SystemClock.elapsedRealtime() - startElapsedMs} " +
                            "backend=${audioTrack?.name} captureReady=$captureReady")
                }
                if (!mainHandler.post(ready)) LogManager.addLog("ERROR", "CallAudio", "playback ready callback rejected id=$id")
                playLoop()
            } }, "utun-call-play")

            captureThread = Thread({ runWorker(id, "capture") {
                recordLock.withLock {
                    if (!active) return@runWorker
                    if (!held && !openCapture(true)) {
                        reportFailure(id, "Microphone open failed wired=$wantedWired")
                        return@runWorker
                    }
                    if (!active) return@runWorker
                    captureReady = true
                    micStarted.countDown()
                    LogManager.addLog("INFO", "CallAudio",
                        "capture started id=$id held=$held fast=${fastMic != null} playReady=$playReady")
                }
                if (!mainHandler.post(ready)) LogManager.addLog("ERROR", "CallAudio", "capture ready callback rejected id=$id")
                AndroidMicDsp.Input(1, lowLatency = true).use { captureLoop(it) }
            } }, "utun-call-capture")
            captureThread!!.start()
            playThread!!.start()
            LogManager.addLog("INFO", "CallAudio",
                "preparing RX/TX independently id=$id totalMs=${SystemClock.elapsedRealtime() - startElapsedMs} " +
                    "nativeMs=$nativeMs modeMs=$modeMs routeMs=$routeMs")
            return true
        } catch (e: Exception) {
            LogManager.addLog("ERROR", "CallAudio", "start failed id=$id: $e")
            stop()
            return false
        }
    }

    /** Перехватываем сбой worker и передаём владельцу на main; старый callback не завершит новый звонок. */
    private fun runWorker(id: Long, name: String, work: () -> Unit) {
        try {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO)
            work()
            if (active) reportFailure(id, "$name worker stopped unexpectedly")
        } catch (e: Exception) {
            if (active) reportFailure(id, "$name worker failed: ${e.message}")
        } finally {
            LogManager.addLog("INFO", "CallAudio", "$name worker exited id=$id active=$active")
        }
    }

    private fun reportFailure(id: Long, detail: String) {
        if (!active || !failed.compareAndSet(false, true)) return
        LogManager.addLog("ERROR", "CallAudio", "$detail id=$id route=${router.route} capture=$capFramesRead play=$playFramesWritten")
        if (!mainHandler.post { if (callId == id && active) onFailure?.invoke(id, detail) }) {
            LogManager.addLog("ERROR", "CallAudio", "failure callback rejected id=$id detail=$detail")
        }
    }

    /** Main: отменить работу, разблокировать read и подтвердить join/release каждой независимой части.
     * Join ограничен 250 мс на worker; живые потоки и устройства остаются до следующей попытки.
     * При неполной очистке бросает ошибку владельцу; native ждёт устройства, router, listener и mode. */
    fun stop() {
        check(Looper.myLooper() == Looper.getMainLooper()) {
            LogManager.addLog("ERROR", "CallAudio", "stop outside main id=$callId")
            "Call audio stop requires main"
        }
        if (callId == 0L) return
        val id = callId
        active = false
        router.onOutputDevice = null
        router.onInputDevice = null
        router.onRouteRequested = null
        if (Build.VERSION.SDK_INT >= 31) {
            modeListener?.let { listener ->
                try {
                    val am = ChatApplication.instance.getSystemService(Context.AUDIO_SERVICE) as AudioManager
                    am.removeOnModeChangedListener(listener)
                    modeListener = null
                } catch (e: Exception) {
                    LogManager.addLog("ERROR", "CallAudio", "mode listener removal failed id=$id: $e")
                }
            }
            communicationListener?.let { listener ->
                try {
                    val am = ChatApplication.instance.getSystemService(Context.AUDIO_SERVICE) as AudioManager
                    am.removeOnCommunicationDeviceChangedListener(listener)
                    communicationListener = null
                } catch (e: Exception) {
                    LogManager.addLog("ERROR", "CallAudio", "communication listener removal failed id=$id: $e")
                }
            }
        }
        if (recordLock.tryLock()) try {
            audioRecord?.takeIf { captureThread != null }?.let { rec ->
                try { if (rec.recordingState == AudioRecord.RECORDSTATE_RECORDING) rec.stop() }
                catch (e: Exception) { LogManager.addLog("ERROR", "CallAudio", "record stop failed id=$id: $e") }
            }
        } finally { recordLock.unlock() }
        else LogManager.addLog("WARN", "CallAudio", "record stop deferred id=$id; worker holds device lock")
        if (trackLock.tryLock()) try {
            audioTrack?.takeIf { playThread != null }?.let { track ->
                try { track.removeOnRoutingChangedListener(trackRouteListener) }
                catch (e: Exception) { LogManager.addLog("WARN", "CallAudio", "track listener removal failed id=$id: $e") }
                try { if (track.playState == AudioTrack.PLAYSTATE_PLAYING) track.pause() }
                catch (e: Exception) { LogManager.addLog("WARN", "CallAudio", "track pause failed id=$id: $e") }
            }
        } finally { trackLock.unlock() }
        else LogManager.addLog("WARN", "CallAudio", "track pause deferred id=$id; worker holds device lock")
        playThread?.interrupt()
        var interrupted = false
        for (worker in listOfNotNull(captureThread, playThread)) {
            try { worker.join(250) }
            catch (e: InterruptedException) {
                interrupted = true
                LogManager.addLog("WARN", "CallAudio", "worker join interrupted id=$id worker=${worker.name}: $e")
            }
            if (worker.isAlive) LogManager.addLog("ERROR", "CallAudio", "worker join pending id=$id worker=${worker.name} state=${worker.state}")
        }
        if (captureThread?.isAlive != true) captureThread = null
        if (playThread?.isAlive != true) playThread = null
        if (captureThread == null && playThread == null) {
            recordLock.withLock {
                try { closeCapture() }
                catch (e: Exception) { LogManager.addLog("ERROR", "CallAudio", "record release failed id=$id: $e") }
            }
            trackLock.withLock {
                try { audioTrack?.release(); audioTrack = null }
                catch (e: Exception) { LogManager.addLog("ERROR", "CallAudio", "track release failed id=$id: $e") }
                playbackBuffer = null
                routeMemory = null
            }
        }
        captureReady = false; playReady = false; duplexReady = false
        try { router.stop() } catch (e: Exception) {
            LogManager.addLog("ERROR", "CallAudio", "router stop failed id=$id; retained for retry: $e")
        }
        if (modeOwned) {
            try {
                val am = ChatApplication.instance.getSystemService(Context.AUDIO_SERVICE) as AudioManager
                am.isSpeakerphoneOn = prevSpeaker
                am.mode = prevMode
                modeOwned = false
            } catch (e: Exception) {
                LogManager.addLog("ERROR", "CallAudio", "restore audio mode failed id=$id: $e")
            }
        }
        if (interrupted) Thread.currentThread().interrupt()
        check(captureThread == null && playThread == null && audioRecord == null && fastMic == null && audioTrack == null &&
            communicationListener == null && modeListener == null && !modeOwned && !router.cleanupPending) {
            val detail = "cleanup pending id=$id workers=${captureThread?.name}/${playThread?.name} " +
                "record=${audioRecord != null} track=${audioTrack != null} listener=${communicationListener != null} " +
                "modeListener=${modeListener != null} mode=$modeOwned router=${router.cleanupPending}"
            LogManager.addLog("ERROR", "CallAudio", detail)
            detail
        }
        try { NativeLib.callAudioStop() }
        catch (e: Exception) {
            LogManager.addLog("ERROR", "CallAudio", "native stop failed id=$id: $e")
            throw e
        }
        AudioPath.inCall = false
        AudioPath.playing.value = null
        AudioPath.recording.value = null; AudioPath.meter.value = null
        callId = 0L
        muted = false
        LogManager.addLog("INFO", "CallAudio", "stopped id=$id capture=$capFramesRead play=$playFramesWritten; workers joined")
    }

    /** Под recordLock. Быстрый микрофон не требует AudioRecord или отдельной сессии эффектов. */
    private fun openCapture(allowFast: Boolean): Boolean {
        wiredActive = wantedWired
        openedRoute = router.route
        val manager = ChatApplication.instance.getSystemService(Context.AUDIO_SERVICE) as AudioManager
        val source = if (wiredActive || openedRoute == AudioRoute.HEADSET) null else AndroidMicDsp.callSource(manager, path.input)
        if (allowFast && source != null && openedRoute == AudioRoute.SPEAKER) {
            fastMic = FastMicrophone.open(manager, source, path.requestedFrames)
            if (fastMic != null) return true
        }
        val record = createAudioRecord(wiredActive, source) ?: return false
        if (!active) return false
        record.startRecording()
        if (record.recordingState != AudioRecord.RECORDSTATE_RECORDING) return false
        effects = RecordingEffects(record, openedRoute == AudioRoute.SPEAKER)
        return true
    }

    private fun closeCapture() {
        fastMic?.close()
        fastMic = null
        effects?.close()
        effects = null
        audioRecord?.release()
        audioRecord = null
    }

    private fun captureLoop(dsp: AndroidMicDsp.Input) {
        val buf = ShortArray(480)
        val packet = CallPacket()
        val levels = FloatArray(4)
        val clock = CallCaptureClock()
        val stamp = AudioTimestamp()
        var reportNs = 0L
        var meterNs = 0L
        var used = 0
        var fallback = false
        var lastData = System.nanoTime()
        var previousMuted = false
        var previousDsp = false
        var lastMasked = false
        var feedAge = 0L
        var maxProcessing = 0L
        var previousDiscarded = 0
        var captureDevice = 0
        while (active) {
            if (held) {
                recordLock.withLock {
                    if (!active) return
                    audioRecord?.stop()
                    closeCapture()
                    AudioPath.recording.value = null; AudioPath.meter.value = null
                }
                LogManager.addLog("INFO", "CallAudio", "Capture paused for other call id=$callId muted=$muted")
                while (active && held) java.util.concurrent.locks.LockSupport.parkNanos(10_000_000L)
                if (!active) return
                fallback = false
            }
            if (fallback || (audioRecord == null && fastMic == null) || wantedWired != wiredActive || openedRoute != router.route) {
                recordLock.withLock {
                    if (!active) return
                    audioRecord?.stop()
                    closeCapture()
                    if (!openCapture(!fallback)) {
                        reportFailure(callId, "Cannot reopen capture fallback=$fallback route=${router.route}")
                        return
                    }
                }
                LogManager.addLog("INFO", "CallAudio", "capture reopened route=$openedRoute fallback=$fallback fast=${fastMic != null}")
                fallback = false
                used = 0
                packet.reset()
                dsp.close()
                clock.reset()
                capFramesRead = 0
                captureDevice = 0
                lastData = System.nanoTime()
                reportNs = 0L
                NativeLib.callAudioResetCapture(callId)
            }
            val fast = fastMic
            val record = audioRecord
            val n = fast?.read(buf, used) ?: checkNotNull(record).read(buf, used, buf.size - used, AudioRecord.READ_NON_BLOCKING)
            if (!active) return
            if (held) continue
            val readAt = System.nanoTime()
            if (n < 0 || (n == 0 && readAt - lastData > 2_000_000_000)) {
                if (fast != null) {
                    LogManager.addLog("WARN", "CallAudio", "AAudio input lost read=$n, using AudioRecord")
                    fallback = true
                    continue
                }
                reportFailure(callId, "AudioRecord stalled read=$n offset=$used")
                return
            }
            if (n == 0) {
                java.util.concurrent.locks.LockSupport.parkNanos(500_000L)
                continue
            }
            lastData = readAt
            used += n
            if (used < buf.size) continue
            used = 0
            val meta = fast?.meta
            val stampOk = if (meta != null) {
                stamp.framePosition = meta[0]
                stamp.nanoTime = meta[1]
                meta[1] > 0
            } else record!!.getTimestamp(stamp, AudioTimestamp.TIMEBASE_MONOTONIC) == AudioRecord.SUCCESS
            val pts = clock.firstSampleUs(capFramesRead, buf.size, readAt / 1000,
                if (stampOk) stamp.framePosition else null, if (stampOk) stamp.nanoTime / 1000 else null)
            effects?.update()
            val device = effects?.device ?: 0
            if (captureDevice != 0 && device != captureDevice) {
                LogManager.addLog("INFO", "aec", "Microphone changed $captureDevice -> $device, resetting echo")
                packet.reset()
                dsp.close()
            }
            captureDevice = device
            val clean = fast != null || effects?.clean == true
            val process = clean && AudioPath.current.stages and 7 != 0
            val captured = MicrophoneCapture.Frame(buf, pts * 1000, capFramesRead, generation = routeGeneration, prepared = process)
            capFramesRead += buf.size
            val mutedNow = muted
            if (previousDsp && !process) dsp.close()
            previousDsp = process
            val tx = if (process) dsp.process(captured, confirmedDeviceId) else captured
            val frameMuted = mutedNow || (tx != null && tx.sequence != captured.sequence && previousMuted)
            previousMuted = mutedNow
            if (tx != null) {
                if (packet.append(tx, frameMuted, lastUnmuteUs) && !held) {
                    feedAge = System.nanoTime() / 1000 - packet.ptsUs
                    val meter = if (AudioPath.meter.subscriptionCount.value > 0) levels else null
                    if (!NativeLib.callAudioFeed(callId, packet.pcm, packet.mask, packet.ptsUs, meter))
                        LogManager.addLog("WARN", "CallAudio", "callAudioFeed failed id=$callId ptsUs=${packet.ptsUs}")
                    else if (meter != null) AudioPath.publish(meter)
                    lastMasked = packet.mask.any { it.toInt() != 0 }
                }
                if (packet.discarded != previousDiscarded) {
                    previousDiscarded = packet.discarded
                    LogManager.addLog("WARN", "call", "capture discontinuity discardedHalf=$previousDiscarded at=$pts")
                }
            }
            maxProcessing = maxOf(maxProcessing, (System.nanoTime() - readAt) / 1000)
            if (readAt >= reportNs || (readAt >= meterNs && AudioPath.recording.subscriptionCount.value > 0)) {
                val source = fast?.source ?: record!!.audioSource
                val age = readAt / 1000 - pts
                val signal = rmsDb(buf)
                val capture = AudioPath.capture(meta, source, clean, effects?.system, age, signal,
                    record?.bufferSizeInFrames ?: 0, path.requestedFrames)
                AudioPath.recording.value = capture
                meterNs = readAt + 150_000_000L
                if (readAt < reportNs) continue
                LogManager.addLog(if (reportNs == 0L) "INFO" else "DEBUG", "call",
                    "capture id=$callId source=$source sharedAAudio=${fast != null} appDsp=$process systemAec=${effects?.system} " +
                    "measured=$stampOk firstSampleAgeUs=$age feedAgeUs=$feedAge processingMaxUs=$maxProcessing rmsDb=$signal " +
                    "muted=$lastMasked readerFrames=${capture.readerFrames} device=${capture.buffer}")
                maxProcessing = 0L
                reportNs = readAt + 1_000_000_000
            }
        }
    }

    /** RMS захваченного кадра в dBFS; при RMS < 1 возвращает -120. */
    private fun rmsDb(buf: ShortArray): Int {
        var sum = 0L
        for (s in buf) sum += s.toLong() * s.toLong()
        val rms = Math.sqrt(sum.toDouble() / buf.size)
        return if (rms < 1.0) -120 else (20.0 * Math.log10(rms / 32768.0)).toInt()
    }

    /** Встроенный микрофон может использовать UNPROCESSED. Для гарнитуры сохраняем VOICE_COMMUNICATION. */
    private fun createAudioRecord(wired: Boolean, rawMicSource: Int?): AudioRecord? {
        val queryAt = SystemClock.elapsedRealtime()
        val recMin = AudioRecord.getMinBufferSize(
            SAMPLE_RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT)
        val queryMs = SystemClock.elapsedRealtime() - queryAt
        if (recMin <= 0) {
            LogManager.addLog("ERROR", "CallAudio", "AudioRecord.getMinBufferSize=$recMin wired=$wired")
            return null
        }
        val constructorAt = SystemClock.elapsedRealtime()
        val sources = if (rawMicSource != null) listOf(rawMicSource,
            MediaRecorder.AudioSource.VOICE_RECOGNITION, MediaRecorder.AudioSource.VOICE_COMMUNICATION).distinct().toIntArray()
            else intArrayOf(MediaRecorder.AudioSource.VOICE_COMMUNICATION)
        var opened: AudioRecord? = null
        for (source in sources) {
            val candidate = try {
                AudioRecord(source, SAMPLE_RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT,
                    (recMin * 2).coerceAtLeast(FRAME_SAMPLES * 4))
            } catch (e: Exception) {
                LogManager.addLog("WARN", "CallAudio", "AudioRecord source=$source create failed wired=$wired: ${e.message}")
                continue
            }
            audioRecord = candidate // Владение до первого запроса Android API; при отказе cleanup знает устройство.
            if (candidate.state == AudioRecord.STATE_INITIALIZED) { opened = candidate; break }
            LogManager.addLog("WARN", "CallAudio", "AudioRecord source=$source unavailable wired=$wired")
            if (source == MediaRecorder.AudioSource.VOICE_COMMUNICATION) return null
            candidate.release(); audioRecord = null
        }
        val rec = opened ?: return null
        val constructorMs = SystemClock.elapsedRealtime() - constructorAt
        audioRecord = rec // Под recordLock: владение до любых запросов состояния/регистрации listeners.
        if (rec.state != AudioRecord.STATE_INITIALIZED) {
            LogManager.addLog("ERROR", "CallAudio", "AudioRecord not initialized (wired=$wired)")
            return null
        }
        val routeAt = SystemClock.elapsedRealtime()
        if (wired) {
            val dev = router.wiredInputDevice()
            val ok = try {
                rec.setPreferredDevice(dev)
            } catch (e: Exception) {
                LogManager.addLog("ERROR", "CallAudio", "record setPreferredDevice(wired) threw: ${e.message}")
                false
            }
            LogManager.addLog(if (ok) "INFO" else "WARN", "CallAudio",
                "record input -> VOICE_COMMUNICATION dev=${dev?.type ?: "-"} setPreferredDevice=$ok")
        } else {
            LogManager.addLog("INFO", "CallAudio", "record input source=${rec.audioSource} softwareCandidate=${rec.audioSource == rawMicSource}")
        }
        LogManager.addLog("INFO", "CallAudio", "capture device ready id=$callId minQueryMs=$queryMs constructorMs=$constructorMs " +
            "routingMs=${SystemClock.elapsedRealtime() - routeAt} minBytes=$recMin")
        rec.addOnRoutingChangedListener(recordRouteListener, mainHandler)
        return rec
    }

    /** Только playback worker. Не меняем настройку пользователя во время чужого вызова. */
    private fun updateOutputRoute(): Boolean {
        val device = confirmedDevice
        val exclusive = path.fast && AudioPath.current.exclusive && Build.VERSION.SDK_INT >= 31 &&
            device?.type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER && !held &&
            systemMode != AudioManager.MODE_RINGTONE && AudioPath.phone == AudioPath.PhoneUse.FREE
        return outputRecovery.route(device?.id ?: 0, exclusive)
    }

    /** Под trackLock; единственный создатель/владелец выхода — playback worker. */
    private fun openPlaybackOutput(reason: String) {
        val am = ChatApplication.instance.getSystemService(Context.AUDIO_SERVICE) as AudioManager
        val begin = SystemClock.elapsedRealtime()
        val request = path.copy(exclusive = outputRecovery.tryExclusive)
        val track = CallAudioOutput.open(am, outputRecovery.deviceId, outputRecovery.tryFast, request)
        audioTrack = track
        previousShortage = 0
        routeMemory = if (track.fast && !wiredActive && router.route == AudioRoute.SPEAKER) AudioRouteMemory(path, track) else null
        check(track.track == null || track.track.state == AudioTrack.STATE_INITIALIZED) { "AudioTrack not initialized" }
        applyTrackOutputDevice(router.currentOutputDevice)
        configurePlaybackBuffer(track, reason)
        track.addOnRoutingChangedListener(trackRouteListener, mainHandler)
        track.play()
        check(track.playState == AudioTrack.PLAYSTATE_PLAYING) { "${track.name} not playing" }
        LogManager.addLog("INFO", "CallAudio", "output opened id=$callId backend=${track.name} reason=$reason " +
            "requestExclusive=${request.exclusive} shared=${track.shared} held=$held " +
            "device=${outputRecovery.deviceId} generation=$routeGeneration base=${outputPosition.base} " +
            "failures=${outputRecovery.failures} openMs=${SystemClock.elapsedRealtime() - begin}")
    }

    private fun replacePlaybackOutput(epoch: Long, reason: String) {
        trackLock.withLock {
            if (!active) return
            CallOutputNative.suspendClock(callId, epoch)
            routeGeneration++
            outputSample = null
            val old = audioTrack
            LogManager.addLog("INFO", "CallAudio", "output replace id=$callId reason=$reason backend=${old?.name} " +
                "written=$playFramesWritten head=$playFramesPlayed pendingFrames=${playFramesWritten - playFramesPlayed} " +
                "device=${outputRecovery.deviceId} next=$confirmedDeviceId")
            old?.removeOnRoutingChangedListener(trackRouteListener)
            old?.release()
            audioTrack = null
            outputPosition.reopen(playFramesWritten)
            playFramesPlayed = playFramesWritten
            openPlaybackOutput(reason)
        }
    }

    private fun playLoop() {
        val trace = CallAudioTrace(callId) { level, message -> LogManager.addLog(level, "call", message) }
        val reporter = Thread({
            try {
                val stamp = AudioTimestamp()
                while (!Thread.currentThread().isInterrupted) {
                    trackLock.withLock {
                        audioTrack?.let { track ->
                            if (active) {
                                trace.device = samplePlaybackDevice(track, stamp)
                                adjustPlaybackBuffer(track)
                            }
                        }
                    }
                    trace.flush()
                    Thread.sleep(200)
                }
            } catch (_: InterruptedException) {
                // Playback уже закончен; ниже сохраняем неполное окно события.
            } catch (e: Exception) {
                LogManager.addLog("ERROR", "CallAudio", "playback buffer monitor/diagnostics failed: ${e.message}")
            } finally {
                try { trace.flush(true) }
                catch (e: Exception) { LogManager.addLog("ERROR", "CallAudio", "diagnostic flush failed: ${e.message}") }
            }
        }, "utun-call-diagnostics").apply { start() }
        try { AndroidMicDsp.Output().use { playLoop(trace, it) } }
        finally {
            reporter.interrupt()
            // Android-запрос может не прерываться; release AudioTrack ждёт завершения reporter.
            var interrupted = Thread.interrupted()
            while (reporter.isAlive) {
                try { reporter.join() }
                catch (_: InterruptedException) { interrupted = true }
            }
            if (interrupted) Thread.currentThread().interrupt()
        }
    }

    /** Только reporter: Binder/внутренние locks AudioTrack не должны вызываться здесь из playback. */
    private fun samplePlaybackDevice(track: CallAudioOutput, stamp: AudioTimestamp): CallAudioTrace.DeviceSample {
        val beginNs = System.nanoTime()
        val generation = routeGeneration
        val stampOk = track.getTimestamp(stamp)
        val stampEndNs = System.nanoTime()
        val route = track.routedDevice
        val routeEndNs = System.nanoTime()
        val playback = track.playback(outputSample?.latency?.outputMs ?: -1)
        val underruns = playback.buffer.xruns.toLong()
        val bufferFrames = playback.buffer.size.toLong()
        val startFrames = if (Build.VERSION.SDK_INT >= 31) track.startThresholdInFrames.toLong() else bufferFrames
        val performanceMode = track.performanceMode
        val endNs = System.nanoTime()
        AudioPath.playing.value = playback
        return CallAudioTrace.DeviceSample(
            route?.id?.toLong() ?: -1, route?.type?.toLong() ?: -1, underruns, bufferFrames, startFrames,
            if (stampOk) outputPosition.timestamp(stamp.framePosition, playFramesWritten) else -1,
            if (stampOk) stamp.nanoTime else -1, stampOk,
            beginNs / 1000, endNs / 1000, (stampEndNs - beginNs) / 1000,
            (routeEndNs - stampEndNs) / 1000, (endNs - routeEndNs) / 1000, generation, performanceMode)
    }

    private fun playLoop(trace: CallAudioTrace, reference: AndroidMicDsp.Output) {
        val buf = ShortArray(FRAME_SAMPLES)
        val silence = ShortArray(FRAME_SAMPLES)
        val frameNs = FRAME_MS * 1_000_000L
        var previousPullNs = System.nanoTime()
        var firstWrite = true
        val snapshot = LongArray(8)
        if (!NativeLib.callAudioClock(callId, System.nanoTime() / 1000, snapshot)) {
            reportFailure(callId, "playback clock unavailable")
            return
        }
        val epoch = snapshot[0]
        val playbackClock = CallPlaybackClock()
        var clockMode = ""
        var outputUs = -1L
        var clockFailed = false
        val diagnostic = LongArray(8)
        val row = LongArray(CallAudioTrace.WIDTH)
        while (active) {
            val pullAtNs = System.nanoTime()
            val pullGapExcessUs = ((pullAtNs - previousPullNs - frameNs) / 1000).coerceAtLeast(0)
            previousPullNs = pullAtNs
            val n = NativeLib.callAudioPull(callId, buf)
            val pullEndNs = System.nanoTime()
            val pullUs = (pullEndNs - pullAtNs) / 1000
            trace.enabled = NativeLib.callAudioDiagnostics(callId, diagnostic)
            val diagnosticUs = (System.nanoTime() - pullEndNs) / 1000
            if (n !in 0..FRAME_SAMPLES) {
                reportFailure(callId, "callAudioPull=$n expected=0..$FRAME_SAMPLES")
                return
            }
            if (n > 0) buf.copyInto(silence, 0, 0, n)
            if (n < FRAME_SAMPLES) silence.fill(0, n, FRAME_SAMPLES)
            var offset = 0
            var blockedAt = 0L
            var zeroWrites = 0L
            var observedPlayed = -1L
            val writeAtNs = System.nanoTime()
            var writeCallNs = 0L
            var headCallNs = 0L
            var progressCallNs = 0L
            while (active && offset < FRAME_SAMPLES) {
                val previousDevice = outputRecovery.deviceId
                if (updateOutputRoute()) {
                    if (previousDevice != outputRecovery.deviceId) replacePlaybackOutput(epoch, "route")
                    else if (outputRecovery.exclusive || audioTrack?.shared == false) replacePlaybackOutput(epoch, "sharing")
                    blockedAt = 0L
                    if (!active) return
                }
                if (held) silence.fill(0, offset)
                val track = audioTrack ?: return
                var operationNs = System.nanoTime()
                val written = track.write(silence, offset, FRAME_SAMPLES - offset)
                writeCallNs += System.nanoTime() - operationNs
                if (written < 0) {
                    if (written == -899 || written == AudioTrack.ERROR_DEAD_OBJECT) {
                        LogManager.addLog("WARN", "CallAudio", "output lost backend=${track.name} result=$written offset=$offset")
                        Thread.sleep(100) // Даём AudioManager доставить подтверждение нового маршрута.
                        if (!active) return
                        val changed = updateOutputRoute()
                        if (!changed && !outputRecovery.failed()) {
                            reportFailure(callId, "repeated output failure device=$confirmedDeviceId result=$written"); return
                        }
                        replacePlaybackOutput(epoch, "disconnected")
                        blockedAt = 0L
                        continue // Незаписанная часть текущего блока остаётся у worker.
                    }
                    reportFailure(callId, "${track.name}.write=$written offset=$offset state=${track.playState}"); return
                }
                if (written == 0) {
                    zeroWrites++
                    val now = SystemClock.elapsedRealtime()
                    if (blockedAt == 0L) blockedAt = now
                    if (now - blockedAt > 2000) {
                        reportFailure(callId, "AudioTrack stalled for ${now - blockedAt}ms offset=$offset state=${track.playState}")
                        return
                    }
                    if (track.fast) java.util.concurrent.locks.LockSupport.parkNanos(750_000L) else Thread.sleep(2)
                    continue
                } else {
                    blockedAt = 0L
                    offset += written
                    playFramesWritten += written
                }
                val nowUs = System.nanoTime() / 1000
                operationNs = System.nanoTime()
                val position = track.playbackHeadPosition
                headCallNs += System.nanoTime() - operationNs
                val played = outputPosition.played(position, playFramesWritten)
                if (played != null) {
                    observedPlayed = played
                    playFramesPlayed = played
                    operationNs = System.nanoTime()
                    val device = trace.device
                    val generation = routeGeneration
                    val anchor = playbackClock.update(playFramesWritten, played, nowUs, generation,
                        device.generation, device.stampFrame, device.stampNs / 1000).takeIf { generation == routeGeneration }
                    outputUs = if (anchor?.measured == true) (anchor.atUs - nowUs).coerceAtLeast(0) else -1
                    outputSample = OutputSample(nowUs, generation, CallOutputLatency(
                        ((playFramesWritten - played) * 1000 / SAMPLE_RATE).toInt(),
                        if (outputUs >= 0) (outputUs / 1000).toInt() else -1))
                    if (anchor != null) {
                        NativeLib.callAudioProgress(callId, epoch, anchor.position, anchor.atUs, nowUs, anchor.measured)
                        if (!track.fast && device.generation == generation)
                            reference.publish(device.routeId.toInt(), device.routeType.toInt(),
                                anchor.atUs + (playFramesWritten - written - anchor.position) * 1000 / 48, silence, offset - written, written)
                    }
                    progressCallNs += System.nanoTime() - operationNs
                    val mode = if (anchor == null) "unavailable" else if (anchor.measured) "timestamp" else "head-estimate"
                    if (mode != clockMode) {
                        LogManager.addLog(if (mode == "unavailable") "WARN" else "INFO", "CallAudio",
                            "playback clock id=$callId mode=$mode routeGeneration=$generation outputUs=$outputUs")
                        clockMode = mode
                    }
                } else if (!clockFailed) {
                    clockFailed = true
                    playFramesPlayed = -1
                    outputUs = -1; outputSample = null
                    // Отрицательная позиция немедленно инвалидирует снимок в native.
                    NativeLib.callAudioProgress(callId, epoch, -1, nowUs, nowUs, false)
                    LogManager.addLog("ERROR", "CallAudio",
                        "playback clock invalid id=$callId epoch=$epoch written=$playFramesWritten; audio continues")
                }
            }
            val writeSpanUs = (System.nanoTime() - writeAtNs) / 1000
            if (trace.enabled && active) {
                val device = trace.device
                val nowUs = System.nanoTime() / 1000
                device.copyTo(row)
                row[0] = nowUs
                row[3] = playFramesWritten; row[4] = observedPlayed
                row[5] = pullUs; row[6] = writeCallNs / 1000; row[7] = pullGapExcessUs
                row[8] = zeroWrites
                diagnostic.copyInto(row, 16); row[24] = offset.toLong()
                row[25] = headCallNs / 1000; row[26] = progressCallNs / 1000; row[27] = writeSpanUs
                row[28] = diagnosticUs; row[29] = nowUs - pullAtNs / 1000
                row[35] = outputUs
                trace.record(row)
            }

            if (firstWrite && active) {
                firstWrite = false
                LogManager.addLog("INFO", "CallAudio",
                    "first playback write id=$callId totalMs=${SystemClock.elapsedRealtime() - startElapsedMs} captureReady=$captureReady")
            }

            // Темп задаёт освобождение AudioTrack. До полной записи блока следующий PCM не извлекаем:
            // запас остаётся в адаптивном JB, а вне устройства ожидает не более одного блока (20 мс).
        }
    }

    /** Reporter управляет устройством независимо от уровня debug; playback не берёт trackLock. */
    private fun adjustPlaybackBuffer(track: CallAudioOutput) {
        trackLock.withLock {
            if (!active || audioTrack !== track) return
            val policy = playbackBuffer ?: return
            try {
                val shortage = track.missing + track.refLost
                val head = if (shortage == previousShortage) playFramesPlayed else -1L
                if (head < 0 && shortage != previousShortage) LogManager.addLog("WARN", "call",
                    "mixer missing=${track.missing} referenceLost=${track.refLost} queue=${track.buffered} burst=${track.burst}")
                previousShortage = shortage
                if (track.underrunCount < 0) return
                val now = SystemClock.elapsedRealtime()
                routeMemory?.observe(now, track, head)
                val change = policy.sample(now, track.underrunCount, head) ?: return
                if (change.frames != track.bufferSizeInFrames) {
                    configurePlaybackBuffer(track, change.reason, change)
                } else {
                    LogManager.addLog("WARN", "CallAudio",
                        "playback buffering id=$callId reason=${change.reason} actualFrames=${change.frames} underruns=${change.underruns}")
                }
            } catch (e: Exception) {
                playbackBuffer = null
                LogManager.addLog("ERROR", "CallAudio", "playback buffer monitor disabled id=$callId: ${e.message}")
            }
        }
    }

    /** Под trackLock, вне playback-loop; уменьшение дренирует очередь без flush и потери PCM. */
    private fun configurePlaybackBuffer(track: CallAudioOutput, reason: String, change: CallPlaybackBuffer.Change? = null) {
        try {
            val previous = track.bufferSizeInFrames
            val requested = change?.frames ?: if (track.fast) track.burst * (routeMemory?.start ?: path.startPeriods) else FRAME_SAMPLES * 2
            val actual = track.setBufferSizeInFrames(requested)
            check(actual > 0) { "setBufferSizeInFrames($requested)=$actual" }
            val start = if (Build.VERSION.SDK_INT >= 31) track.setStartThresholdInFrames(actual) else actual
            check(start > 0) { "setStartThresholdInFrames($actual)=$start" }
            val capacity = track.bufferCapacityInFrames
            val now = SystemClock.elapsedRealtime()
            if (change == null) {
                playbackBuffer = CallPlaybackBuffer(track.burst, if (track.fast) maxOf(1, path.periods) else 1).also {
                    it.reset(now, actual, capacity, track.underrunCount)
                }
            } else {
                playbackBuffer?.applied(now, change, actual, capacity)
            }
            val performance = track.performanceMode
            val level = if (actual == requested && (change == null || change.underruns == 0) &&
                performance == AudioTrack.PERFORMANCE_MODE_LOW_LATENCY) "INFO" else "WARN"
            LogManager.addLog(level, "CallAudio",
                "playback buffering id=$callId backend=${track.name} rate=${track.rate} burst=${track.burst} reason=$reason requestedFrames=$requested actualFrames=$actual " +
                    "previousFrames=$previous startFrames=$start capacityFrames=$capacity underruns=${change?.underruns ?: 0} " +
                    "performanceRequested=${AudioTrack.PERFORMANCE_MODE_LOW_LATENCY} performanceActual=$performance pacing=device")
        } catch (e: Exception) {
            playbackBuffer = null
            LogManager.addLog("WARN", "CallAudio",
                "playback buffer adaptation disabled id=$callId reason=$reason: ${e.message}")
        }
    }

    /** Профиль AEC обновляется в captureLoop после подтверждения устройства. */
    fun syncAecForRoute(route: AudioRoute) {
        LogManager.addLog("INFO", "aec", "requested route=$route input=${path.input} owner=pending")
    }

    private fun applyTrackOutputDevice(dev: AudioDeviceInfo?) {
        withDeviceLock(trackLock) {
            val track = audioTrack ?: return@withDeviceLock
            if (!active || router.currentOutputDevice != dev) return@withDeviceLock
            val startedAt = SystemClock.elapsedRealtime()
            try {
                val ok = track.setPreferredDevice(dev)
                LogManager.addLog(if (ok) "INFO" else "WARN", "CallAudio",
                    "track preferred device type=${dev?.type ?: "default"} accepted=$ok totalMs=${SystemClock.elapsedRealtime() - startedAt}")
            } catch (e: Exception) {
                LogManager.addLog("WARN", "CallAudio", "setPreferredDevice failed: ${e.message}")
            }
        }
    }
}

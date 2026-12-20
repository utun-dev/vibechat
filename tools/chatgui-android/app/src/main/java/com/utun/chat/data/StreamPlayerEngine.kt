package com.utun.chat.data

import android.os.Handler
import android.os.Looper
import android.view.Surface
import com.utun.chat.R
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.util.Locale

/** Audio worker читает независимые треки из RS-кольца и готовит PCM; MediaCodec работает отдельно.
 * Общий native controller убирает избыточный запас ускорением, AudioTrack задаёт часы каждого источника.
 * Временная нехватка сохраняет decoder references; GAP/вытеснение начинают новую точку KEY.
 * Worker сохраняет владельцев и повторяет неудавшийся cleanup; Surface callbacks выполняются после SDK/native ACK.
 */
class StreamPlayerEngine(private val group: String, private val source: String, private val epoch: Long,
                         private val fastVideo: Boolean = false, private val embedded: Boolean = false, surfaceOutput: Boolean = false) {
    companion object {
        @Volatile var policy = StreamPlaybackPolicy.AUTO // App-scoped DataStore observer; worker only reads.
        private val main = Handler(Looper.getMainLooper())
        private val players = mutableSetOf<StreamPlayerEngine>() // Только main thread.
        private val mutableViewing = MutableStateFlow(false)
        val viewing: StateFlow<Boolean> = mutableViewing

        /** Main: запросить stop всех viewers; незавершённый cleanup запрещает native stop и допускает повтор. */
        fun stopForCore() {
            check(Looper.myLooper() == Looper.getMainLooper()) { "Viewer core teardown requires main" }
            players.toList().forEach { it.stop() }
            players.removeAll { player -> synchronized(player.releaseLock) { player.released } && player.worker?.isAlive != true }
            mutableViewing.value = players.isNotEmpty()
            check(players.isEmpty()) {
                LogManager.addLog("ERROR", "stream", "core teardown blocked by viewers count=${players.size}; cleanup retained")
                "Stream viewers cleanup pending"
            }
            StreamAudioMixer.requireReleased()
        }

        /** Закрыть просмотр и дождаться освобождения AudioTrack/decoder вне main thread. */
        suspend fun stopForCall() {
            val stopped = players.toList()
            for (player in stopped) {
                player.mutableStatus.value = R.string.stream_ended
                player.stop()
            }
            withContext(Dispatchers.IO) {
                for (player in stopped) {
                    player.worker?.join()
                    check(player.worker?.isAlive != true) {
                        LogManager.addLog("ERROR", "stream", "viewer cleanup pending for call id=${player.id}; owner retained")
                        "Viewer cleanup pending id=${player.id}"
                    }
                }
                StreamAudioMixer.awaitIdle()
            }
            players.removeAll(stopped.toSet())
            mutableViewing.value = players.isNotEmpty()
            LogManager.addLog("INFO", "stream", "viewers released for call count=${stopped.size}")
        }
    }
    private val mutableAspect = MutableStateFlow(0f) // Ориентация неизвестна до первого KEY с форматом.
    val aspect: StateFlow<Float> = mutableAspect
    private val mutableTextureRotation = MutableStateFlow(0)
    internal val textureRotation: StateFlow<Int> = mutableTextureRotation
    private val mutableStatus = MutableStateFlow(R.string.stream_connecting)
    val status: StateFlow<Int> = mutableStatus
    private val mutableTelemetry = MutableStateFlow(StreamPlaybackTelemetry())
    val telemetry: StateFlow<StreamPlaybackTelemetry> = mutableTelemetry
    private val id = StreamController.nextId()
    internal val startup = StreamStartupDecode(id)
    private var requestedAtUs = 0L
    @Volatile private var running = false
    private var stopped = false // Main: stop до start также запрещает запуск этого одноразового viewer.
    @Volatile var drainTimeoutMs = 2000L
        private set
    private var worker: Thread? = null
    private val releaseLock = Any()
    private var released = false
    private val releaseCallbacks = mutableListOf<() -> Unit>()
    internal val stats = StreamStats()
    internal val surfaceGate = if (fastVideo || surfaceOutput) StreamVideoSurfaceGate(fastVideo) else null

    fun start(surface: Surface) {
        check(Looper.myLooper() == Looper.getMainLooper()) { "Viewer start requires main" }
        if (stopped) { LogManager.addLog("WARN", "stream", "viewer start after stop ignored id=$id"); return }
        if (worker != null) return
        if (CallController.blocksMedia()) {
            LogManager.addLog("WARN", "stream", "viewer blocked by call id=$id")
            mutableStatus.value = R.string.stream_ended
            return
        }
        players.add(this); mutableViewing.value = true
        requestedAtUs = System.nanoTime() / 1000
        LogManager.addLog("INFO", "stream", "android viewer requested id=$id source=$source " +
            "epoch=${epoch.toULong().toString(16)}")
        running = true
        worker = Thread({
            try { if (running) play(surface) }
            finally {
                var delay = 250L
                while (true) {
                    val callbacks = synchronized(releaseLock) {
                        if (releaseCallbacks.isEmpty()) { released = true; null } else releaseCallbacks.toList()
                    } ?: break
                    for (callback in callbacks) try {
                        callback(); synchronized(releaseLock) { releaseCallbacks.remove(callback) }
                    } catch (e: Exception) { LogManager.addLog("ERROR", "stream", "viewer Surface release failed id=$id; retained: $e") }
                    if (synchronized(releaseLock) { releaseCallbacks.isNotEmpty() }) {
                        try { Thread.sleep(delay) } catch (e: InterruptedException) {
                            LogManager.addLog("WARN", "stream", "viewer Surface cleanup wait interrupted id=$id; retrying")
                        }
                        delay = (delay * 2).coerceAtMost(30_000)
                    }
                }
                if (!main.post { players.remove(this); mutableViewing.value = players.isNotEmpty() })
                    LogManager.addLog("ERROR", "stream", "viewer completion post rejected id=$id; registry retains owner")
            }
        }, "stream-audio-$id")
        try { worker!!.start() } catch (e: Exception) {
            running = false; stopped = true
            synchronized(releaseLock) { released = true }
            players.remove(this); mutableViewing.value = players.isNotEmpty(); mutableStatus.value = R.string.stream_failed
            LogManager.addLog("ERROR", "stream", "viewer worker start failed id=$id; no native owners started: $e")
        }
    }
    /** Surface/SurfaceTexture освобождаются callback только после остановки decoder и native DSP. */
    fun stop(onReleased: (() -> Unit)? = null) {
        check(Looper.myLooper() == Looper.getMainLooper()) { "Viewer stop requires main" }
        stopped = true
        running = false
        surfaceGate?.revoke()
        try { NativeLib.streamStop(id) } catch (e: Exception) {
            LogManager.addLog("ERROR", "stream", "viewer stop request failed id=$id; worker retains cleanup: $e")
        }
        if (onReleased != null) {
            val immediate = synchronized(releaseLock) {
                if (worker == null || released) true else { releaseCallbacks.add(onReleased); false }
            }
            if (immediate) try { onReleased() } catch (e: Exception) {
                LogManager.addLog("ERROR", "stream", "late viewer release callback failed id=$id; caller retains ownership: $e")
                throw e
            }
        }
    }

    private fun play(surface: Surface) {
        var playback: StreamMixedPlayback? = null
        var video: StreamVideoSink? = null
        var stripeCount = 0
        var wholeFrameEgl = false
        var startPts = -1L
        var initialJoin = true
        var alignAfterDecode = false
        var audioCodec = 0
        fun lowLatency() = policy.lowLatency(stripeCount)
        var waitingKey = true
        var audioEnabled = false
        var ended = false
        var videoInputEnded = false
        var audioInputEnded = false
        val records = StreamReadQueue()
        var signal = 0L
        var batches = 0L
        var batchMax = 0
        var videoRevision = 0L
        var sensorAspect = 1f
        var displayRotation = -1
        var position = -1L
        var sourceFinished = false
        var ready = -1L
        var readyTogether = -1L
        var telemetryAtUs = 0L
        var needsAudio = true
        var audioInputs = 0L
        var lastAudioPts = -1L
        var generation = 0L
        var playbackStarted = false
        var endUntil = 0L
        var reported = System.nanoTime() / 1000
        var shownBase = 0L
        var discardedBase = 0L
        var underrunBase = 0L
        var silenceBase = 0L
        var workMaxUs = 0L
        var clockState: LongArray? = null

        fun videoPosition() = when {
            fastVideo || (stripeCount != 0 && !audioEnabled) -> Long.MAX_VALUE
            alignAfterDecode -> -1L // Греем декодер до общей точки старта, пока mixer ещё не читает PCM.
            else -> position
        }

        fun resetVideo() {
            video?.reset(); waitingKey = true
            startup.reset("reset_video")
            shownBase = 0; discardedBase = 0
            mutableStatus.value = R.string.stream_waiting_key
        }
        fun resetTimeline(request: Boolean) {
            playback?.close() // При отказе ссылка остаётся до общего cleanup; новую шкалу не открываем.
            playback = null; position = -1; readyTogether = -1; generation = 0; needsAudio = true; clockState = null; playbackStarted = false
            ready = -1; audioEnabled = false
            startPts = -1; alignAfterDecode = false
            mutableTelemetry.value = StreamPlaybackTelemetry()
            underrunBase = 0; silenceBase = 0
            // GAP уже удалил старые записи в StreamReadQueue.add; хвост его batch относится к новой шкале.
            if (request) records.clear()
            ended = false; videoInputEnded = false; audioInputEnded = false; endUntil = 0
            resetVideo()
            (video as? StreamStripedPlayback)?.anchor(-1)
            if (request) check(NativeLib.streamResync(id)) { "Media resync refused" }
        }
        fun observeStatus(meta: LongArray?) {
            if (meta == null || meta[5] and 1 == 0L) return
            if (startup.active) startup.delivery(meta, (System.nanoTime() / 1000 - requestedAtUs) / 1000)
            sourceFinished = meta[5] and 4 != 0L
            val tracks = meta.getOrNull(6)?.toInt() ?: 0
            if (tracks != 0 && stripeCount == 0) {
                stripeCount = tracks
                LogManager.addLog("INFO", "stream", "striped viewer id=$id stripes=$stripeCount audioCodec=${meta.getOrNull(7)} keyUs=${meta[3]}")
            }
            val enabled = meta[5] and 2 != 0L
            if (startPts < 0) {
                val fastJoin = stripeCount > 0 && lowLatency()
                audioCodec = meta.getOrNull(7)?.toInt() ?: 0
                alignAfterDecode = initialJoin && fastJoin && !sourceFinished && enabled &&
                    (audioCodec == STREAM_AUDIO_LC3PLUS_STEREO || audioCodec == STREAM_AUDIO_OPUS_STEREO)
                startPts = streamJoinPts(meta[3], meta[1], if (enabled) meta[2] else null, initialJoin && !sourceFinished, fastJoin, audioCodec)
                LogManager.addLog("INFO", "stream", "viewer anchor id=$id initial=$initialJoin policy=$policy stripes=$stripeCount " +
                    "keyUs=${meta[3]} videoUs=${meta[1]} audioUs=${meta[2]} startUs=$startPts skippedUs=${startPts - meta[3]}")
                initialJoin = false
                (video as? StreamStripedPlayback)?.anchor(startPts)
            }
            if (fastVideo || (stripeCount != 0 && !enabled && playback == null)) {
                ready = meta[1]; readyTogether = ready; generation = meta[4]
                position = video?.state?.shownPts?.takeIf { it >= 0 } ?: meta[3]
                return
            }
            if (playback != null && audioEnabled != enabled) {
                LogManager.addLog("INFO", "stream", "playback audio changed id=$id previous=$audioEnabled enabled=$enabled " +
                    "PTS=$position videoUs=${meta[1]} audioUs=${meta[2]}; resync playback clock")
                resetTimeline(true)
                return
            }
            ready = if (!enabled) meta[1] else if (meta[5] and 16 == 0L) meta[2] else maxOf(meta[1], meta[2])
            readyTogether = if (meta[5] and 16 != 0L) meta[1] else meta[0]
            if (playback != null) return
            audioEnabled = enabled
            playback = StreamMixedPlayback(id, startPts, audioEnabled, { NativeLib.streamSignalNotify(signal) },
                stripeCount, audioCodec, meta.getOrNull(12) == 1L)
            playback!!.start()
            position = startPts; generation = meta[4]
            LogManager.addLog("INFO", "stream", "playback starts id=$id PTS=$position generation=$generation lowLatency=${lowLatency()} " +
                "elapsedUs=${System.nanoTime() / 1000 - requestedAtUs} readyUs=$ready videoUs=${meta[1]} audioUs=${meta[2]} " +
                "initialReserveUs=${ready - position} audio=$audioEnabled")
        }
        try {
            check(NativeLib.streamOpen(id, group, source, audio = !fastVideo, epoch = epoch)) { "Viewer open refused" }
            signal = NativeLib.streamSignalCreate(id).also { check(it != 0L) { "Viewer notification initialization failed" } }
            val wake = { NativeLib.streamSignalNotify(signal); Unit }
            val rendered = { if (running) mutableStatus.value = R.string.stream_live }
            LogManager.addLog("INFO", "stream", "viewer reader started id=$id fastVideo=$fastVideo policy=$policy")

            while (running && surface.isValid && !startup.stopped) {
                check(NativeLib.isReady()) { "Core stopped" }
                video?.failure?.let { throw it }
                val workStarted = System.nanoTime() / 1000
                observeStatus(NativeLib.streamStatus(id))
                drainTimeoutMs = ((ready - position) / 1000 + 2000).coerceIn(2000, 30000)
                val deviceLead = playback?.leadUs ?: 0
                var consumed = 0
                for (work in 0 until 32) {
                    if (!running) break
                    needsAudio = !audioInputEnded && (playback?.needsInput ?: true)
                    val audioAhead = if (!fastVideo && (stripeCount == 0 || audioEnabled) && !audioInputEnded &&
                        (!audioEnabled || needsAudio) && records.audios == 0)
                        deviceLead + (if (lowLatency()) 500000 else 1000000) else -1L
                    val videoBudget = if (!videoInputEnded && video?.wantsInput != false && records.videos == 0) maxOf(1, stripeCount) else 0
                    val batch = if (ended) null else NativeLib.streamPull(id, position, videoBudget, audioAhead, 16)
                    if (batch != null) { batches++; batchMax = maxOf(batchMax, records.add(batch)) }
                    val b = records.take(!videoInputEnded && video?.wantsInput != false, !audioEnabled || needsAudio) ?: break
                    consumed++
                    val kind = b.get().toInt(); val flags = b.get().toInt() and 255
                    val width = b.short.toInt() and 65535; val height = b.short.toInt() and 65535
                    val broadcastRotation = b.short.toInt() and 65535; val pts = b.long; val size = b.int
                    val revision = b.int.toLong() and 0xffffffffL
                    val codecId = b.get().toInt() and 255
                    val stripeTag = b.get().toInt() and 255
                    check(b.get() == 0.toByte() && b.get() == 0.toByte())
                    val stripe = if (stripeTag == 0) null else StreamStripe(stripeTag and 15, stripeTag ushr 4,
                        b.short.toInt() and 65535, b.short.toInt() and 65535)
                    check(size == b.remaining())
                    if (kind in 1..2 && playback == null) observeStatus(NativeLib.streamStatus(id))
                    when (kind) {
                        1 -> {
                            if (video == null) {
                                wholeFrameEgl = stripe == null && surfaceGate?.viewer != null
                                if (fastVideo && stripe == null) LogManager.addLog("INFO", "video", "fast viewer id=$id wholeFrameEgl=$wholeFrameEgl")
                                val backend = if (stripe == null && !wholeFrameEgl)
                                    StreamVideoPlayback(id, surface, requestedAtUs, wake, rendered, surfaceGate)
                                else StreamStripedPlayback(id, surface, surfaceGate, wake, rendered, wholeFrameEgl)
                                backend.timing.stats = stats
                                video = backend; backend.start()
                                if (backend is StreamStripedPlayback) {
                                    backend.anchor(startPts)
                                    stripeCount = stripe?.count ?: 0
                                    backend.update(videoPosition(), ready, 0)
                                }
                            }
                            check((stripe != null) == (video is StreamStripedPlayback && !wholeFrameEgl)) { "Stream layout type changed" }
                            if (revision != videoRevision) {
                                check(revision > videoRevision); resetVideo(); videoRevision = revision
                            }
                            val key = flags and 1 != 0
                            if (!waitingKey || key || stripe != null) {
                                val codec = StreamVideoCodec.fromId(codecId)
                                if (fastVideo) LogManager.videoTrace("fast frame read id=$id epoch=${epoch.toULong().toString(16)} " +
                                    "revision=$revision pts=$pts atUs=${System.nanoTime() / 1000} bytes=$size key=$key ready=$ready")
                                val config = if (key) codec.readKeyConfig(b) else byteArrayOf()
                                if (waitingKey) {
                                    waitingKey = false
                                    if (startup.active) startup.format(codec, width, height, stripe?.count ?: 0)
                                    sensorAspect = width.toFloat() / height
                                    displayRotation = -1
                                    mutableStatus.value = R.string.stream_waiting_decoder
                                    LogManager.addLog("INFO", "video", "viewer format accepted id=$id revision=$revision PTS=$pts key=$key bytes=$size " +
                                        "elapsedUs=${System.nanoTime() / 1000 - requestedAtUs} readyAheadUs=${ready - pts}")
                                }
                                // Один OES-декодер для цельного кадра. Формат reader и количество треков остаются исходными.
                                val region = if (wholeFrameEgl) StreamStripe(0, 1, 0, height) else stripe
                                checkNotNull(video).offer(StreamVideoPlayback.Frame(pts, key, width, height, broadcastRotation,
                                    revision, codec, config, b.array(), region, abortPrevious = flags and 2 != 0,
                                    offset = b.arrayOffset() + b.position(), length = b.remaining()))
                            }
                        }
                        2 -> if (audioEnabled && playback != null) {
                            audioInputs++; lastAudioPts = pts
                            val result = playback!!.feed(pts, ByteArray(size).also { b.get(it) }, flags and 1 != 0)
                            if (result == -2) resetTimeline(true) else check(result >= 0) { "Audio feed failed=$result codec=$audioCodec" }
                        }
                        3 -> { LogManager.addLog("INFO", "stream", "playback GAP id=$id"); resetTimeline(false) }
                        4 -> Unit
                        5, 7, 8 -> {
                            if (kind != 8 && !videoInputEnded) { videoInputEnded = true; video?.finish() }
                            if (kind != 7 && !audioInputEnded) { audioInputEnded = true; playback?.finish() }
                            if (kind == 5) ended = true
                            LogManager.addLog("INFO", "stream", "viewer track end id=$id kind=$kind videoEnd=$videoInputEnded " +
                                "audioEnd=$audioInputEnded pending=${records.size}")
                        }
                        6 -> {
                            mutableStatus.value = when (flags) {
                                1 -> R.string.stream_group_closed; 2 -> R.string.chat_service_stopped
                                3 -> R.string.stream_source_changed; 4 -> R.string.stream_member_removed
                                7 -> R.string.stream_capacity_exceeded
                                8 -> R.string.stream_ultra_low_unsupported
                                6 -> R.string.stream_source_offline
                                else -> R.string.stream_failed
                            }
                            LogManager.addLog("WARN", "stream", "native viewer closed id=$id reason=$flags"); running = false
                            break
                        }
                        else -> error("Unknown media event=$kind")
                    }
                }
                if (!running) break
                // Ядро перезапрашивает DATA после 5с без прогресса; большой KEY может собираться дольше.
                val decoded = video?.state ?: StreamVideoPlayback.State(ended = videoInputEnded)
                if (decoded.shownPts >= 0 && decoded.shownRotation != displayRotation) {
                    displayRotation = decoded.shownRotation
                    mutableAspect.value = if (displayRotation % 180 == 0) sensorAspect else 1f / sensorAspect
                    if (video is StreamVideoPlayback) mutableTextureRotation.value = displayRotation
                    LogManager.addLog("INFO", "video", "viewer orientation id=$id revision=$videoRevision pts=${decoded.shownPts} " +
                        "rotation=$displayRotation aspect=${mutableAspect.value}")
                }
                val alignLive = alignAfterDecode && !audioInputEnded && !videoInputEnded && lowLatency()
                if (!playbackStarted && decoded.firstOutputPts != null && (!alignLive || checkNotNull(playback).outputReady)) {
                    if (alignLive) {
                        val latest = NativeLib.streamStatus(id)
                        // Та же шкала, оба трека по-прежнему в эфире. GAP и завершённый источник играем с исходного PTS.
                        if (latest != null && latest[4] == generation && latest[5] == 3L) {
                            val next = streamJoinPts(startPts, latest[1], latest[2], live = true, fast = true, codec = audioCodec)
                            if (next > startPts) {
                                checkNotNull(playback).advanceStart(next)
                                LogManager.addLog("INFO", "stream", "viewer after audio/video warmup id=$id previousUs=$startPts " +
                                    "startUs=$next skippedUs=${next - startPts} videoUs=${latest[1]} audioUs=${latest[2]} leadUs=${playback?.leadUs}")
                                position = next; startPts = next
                                (video as? StreamStripedPlayback)?.anchor(next)
                                alignAfterDecode = false
                                continue // Сначала дочитать свежий PCM, затем включить часы и mixer.
                            }
                        }
                    }
                    alignAfterDecode = false; playbackStarted = true
                }
                if (playbackStarted && playback != null && ready >= 0) {
                    clockState = playback!!.update(System.nanoTime() / 1000,
                        if (ended) ready.coerceAtLeast(position) else ready,
                        maxOf(40000, playback!!.leadUs + 20000), sourceFinished)
                    check(clockState != null) { "Playback timeline failed" }
                    position = clockState!![0]; needsAudio = clockState!![5] != 0L
                }
                check((playback?.prepare() ?: 0) >= 0) { "PCM preparation failed" }
                video?.update(videoPosition(), ready, playback?.leadUs ?: 0)
                if (startup.active) {
                    if (sourceFinished || videoInputEnded || waitingKey) startup.reset("waiting_or_finished")
                    else {
                        val now = System.nanoTime() / 1000
                        val immediate = fastVideo || (stripeCount != 0 && !audioEnabled)
                        startup.observe(now, if (immediate) ready else position, decoded)
                        if (!embedded && startup.stopIfConfirmed(now)) break
                    }
                }
                workMaxUs = maxOf(workMaxUs, System.nanoTime() / 1000 - workStarted)
                if (ended && decoded.ended && playback?.empty != false
                    && playback?.drained != false) {
                    if (endUntil == 0L) endUntil = System.nanoTime() + 100_000_000
                    if (System.nanoTime() >= endUntil) { mutableStatus.value = R.string.stream_ended; break }
                }
                val reportNow = System.nanoTime() / 1000
                if (reportNow - telemetryAtUs >= 200_000) {
                    telemetryAtUs = reportNow
                    val reserve = if (readyTogether >= 0 && position >= 0) (readyTogether - position).coerceAtLeast(0) else null
                    val tempo = if (playbackStarted && clockState?.get(4) == 0L) clockState?.get(3)?.toInt() ?: 1000 else 1000
                    try {
                        NativeLib.streamTelemetry(id)?.let { mutableTelemetry.value = StreamPlaybackTelemetry.fromNative(it, reserve, tempo) }
                    } catch (e: Exception) {
                        LogManager.addLog("WARN", "stream", "viewer telemetry invalid id=$id: ${e.message}")
                    }
                }
                if (reportNow - reported >= 500_000) {
                    fun ms(us: Long?, valid: Boolean = true) =
                        if (us != null && valid) String.format(Locale.ROOT, "%.1f", us / 1000.0) else "na"
                    val audio = playback?.diagnostics
                    val state = clockState
                    val reason = if (state == null) { if (waitingKey) "key" else "opening" }
                        else when (state[8].toInt()) {
                            0 -> "starved"; 1 -> "history"; 2 -> "cooldown"; 3 -> "reserve"; 4 -> "catchup"; else -> "invalid"
                        }
                    LogManager.videoDebug("stream PLAY group=$group source=$source " +
                        "epoch=${epoch.toULong().toString(16)} id=$id dt_ms=${(reportNow - reported) / 1000} generation=$generation " +
                        "TIME{position_ms=${ms(position, position >= 0)} ready_ms=${ms(ready, ready >= 0)} " +
                        "reserve_ms=${ms(ready - position, ready >= 0 && position >= 0)} minimum_ms=${ms(state?.get(2))} " +
                        "guard_ms=${ms(state?.get(7))} tempo=${state?.get(3) ?: 1000} reason=$reason " +
                        "correction_ms=${ms(state?.get(9))} pending_gain_ms=${ms(state?.get(10))}} " +
                        "VIDEO{shown=${(decoded.shown - shownBase).coerceAtLeast(0)} drop=${(decoded.discarded - discardedBase).coerceAtLeast(0)} " +
                        "pts_ms=${ms(decoded.shownPts, decoded.shownPts >= 0)} " +
                        "av_ms=${ms(decoded.shownPts - position, decoded.shownPts >= 0 && position >= 0)} " +
                        "input=${records.videos} inflight=${decoded.inflight} decoder_lead_ms=${ms(decoded.decoderLeadUs, playbackStarted)} " +
                        "wait_key=$waitingKey} AUDIO{enabled=$audioEnabled pcm_ms=${ms(audio?.pcmFrames?.toLong()?.times(1000)?.div(48))} " +
                        "device_ms=${ms(playback?.leadUs, audioEnabled && playbackStarted)} " +
                        "underruns=${((audio?.underruns ?: 0) - underrunBase).coerceAtLeast(0)} " +
                        "silence_frames=${((audio?.silenceFrames ?: 0) - silenceBase).coerceAtLeast(0)}} " +
                        "waiting=${state?.get(4) ?: 0} ended=$ended")
                    LogManager.videoTrace("android audio worker id=$id audioInputs=$audioInputs audioPTS=$lastAudioPts " +
                        "needsAudio=$needsAudio ${playback?.description} workMaxUs=$workMaxUs batches=$batches " +
                        "batchMax=$batchMax pending=${records.size} videoEnd=$videoInputEnded audioEnd=$audioInputEnded")
                    reported = reportNow; shownBase = decoded.shown; discardedBase = decoded.discarded
                    underrunBase = audio?.underruns ?: 0; silenceBase = audio?.silenceFrames ?: 0
                    batches = 0; batchMax = 0; workMaxUs = 0
                }
                // PCM consumption, media и video state будят worker; без аудио часы идут по wall clock.
                if (running && consumed < 32) {
                    val untilPts = decoded.outputPts?.minus(position)
                    val waitMs = when {
                        playbackStarted && playback != null && untilPts != null && untilPts > 0 && clockState?.get(4) == 0L ->
                            ((untilPts + 999) / 1000).coerceIn(1, 50).toInt()
                        !fastVideo && stripeCount == 0 && playbackStarted && !audioEnabled -> 5
                        else -> 50
                    }
                    check(NativeLib.streamSignalWait(signal, waitMs) >= 0) {
                        "Viewer notification wait failed"
                    }
                }
            }
        } catch (e: Exception) {
            if (running) {
                mutableStatus.value = if (e is StreamVideoPlayback.UnsupportedCodec) R.string.stream_decoder_unsupported else R.string.stream_failed
                LogManager.addLog("ERROR", "stream", "viewer failed id=$id: ${e.message}")
            }
        } finally {
            running = false
            startup.reset("viewer_exit")
            var nativeStopped = false
            var delay = 250L
            if (Thread.interrupted()) LogManager.addLog("WARN", "stream", "viewer interrupted before cleanup id=$id; finishing release")
            while (!nativeStopped || video != null || playback != null || signal != 0L) {
                if (!nativeStopped) try { NativeLib.streamStop(id); nativeStopped = true } catch (e: Exception) {
                    LogManager.addLog("ERROR", "stream", "viewer native stop failed id=$id; retained: $e")
                }
                try { video?.close(); video = null } catch (e: Exception) {
                    LogManager.addLog("ERROR", "video", "viewer decoder cleanup failed id=$id; retained: $e")
                }
                try { playback?.close(); playback = null } catch (e: Exception) {
                    LogManager.addLog("ERROR", "stream", "viewer audio cleanup failed id=$id; retained: $e")
                }
                if (nativeStopped && video == null && playback == null && signal != 0L) try {
                    NativeLib.streamSignalClose(signal); signal = 0
                } catch (e: Exception) { LogManager.addLog("ERROR", "stream", "viewer signal close failed id=$id; retained: $e") }
                if (!nativeStopped || video != null || playback != null || signal != 0L) {
                    LogManager.addLog("DEBUG", "stream", "viewer cleanup pending id=$id native=$nativeStopped " +
                        "video=${video != null} audio=${playback != null} signal=$signal delayMs=$delay")
                    try { Thread.sleep(delay) } catch (e: InterruptedException) {
                        LogManager.addLog("WARN", "stream", "viewer cleanup wait interrupted id=$id; retrying")
                    }
                    delay = (delay * 2).coerceAtMost(30_000)
                }
            }
            mutableTelemetry.value = mutableTelemetry.value.copy(tempoMilli = 1000)
            if (startup.stopped) mutableStatus.value = R.string.stream_decoder_slow
            LogManager.addLog("INFO", "stream", "viewer cleanup confirmed id=$id")
        }
    }
}

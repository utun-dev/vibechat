package com.utun.chat.data

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.view.Surface
import java.util.ArrayDeque

/** SurfaceHolder владеет Surface. После revoke не начинаются configure и отправка кадров на неё. */
internal class StreamVideoSurfaceGate(val hardwareOnly: Boolean = true) {
    var viewer: StreamViewerWindow? = null
    private var revoked = false
    @Synchronized fun revoke() { revoked = true }
    @Synchronized fun submit(action: () -> Unit): Boolean {
        if (revoked) return false
        action(); return true
    }
}

/** Геометрия полосы в неповёрнутом кадре. PTS/ревизия общие для всех частей. */
internal data class StreamStripe(val index: Int, val count: Int, val top: Int, val height: Int)

/** Только video worker. Храним границы смены угла до выбора PTS, в том числе при пропуске кадров. */
internal class StreamFrameRotation {
    private class Turn(val pts: Long, val angle: Int)
    private val changes = ArrayDeque<Turn>()
    private var current = 0

    fun reset() { changes.clear(); current = 0 }

    fun offer(frame: StreamVideoPlayback.Frame) {
        if (frame.rotation != (changes.peekLast()?.angle ?: current)) changes.addLast(Turn(frame.pts, frame.rotation))
    }

    fun at(pts: Long): Int {
        while (changes.isNotEmpty() && changes.first.pts <= pts) current = changes.removeFirst().angle
        return current
    }
}

internal interface StreamVideoSink {
    val timing: StreamViewerTrace
    val state: StreamVideoPlayback.State
    val failure: Exception?
    val wantsInput: Boolean
    fun start()
    fun offer(frame: StreamVideoPlayback.Frame)
    fun update(position: Long, ready: Long, leadUs: Long)
    fun finish()
    fun reset()
    fun close()
}

/** MediaCodec и pump принадлежат только video worker. Audio worker передаёт кадры через ограниченный
 * mailbox; владелец сохраняет пассивный объект до start. reset меняет поколение.
 * close ждёт worker до 250 мс и подтверждает release; ошибка сохраняет decoder для повторного close.
 * Ни один вызов MediaCodec не выполняется под mailbox lock или на потоке подготовки звука. */
internal class StreamVideoPlayback @JvmOverloads constructor(
    private val id: Long, private val surface: Surface, private val requestedAtUs: Long,
    private val wake: () -> Unit, private val onRendered: () -> Unit, private val surfaceGate: StreamVideoSurfaceGate? = null
) : StreamVideoSink {
    class UnsupportedCodec(message: String) : IllegalStateException(message)
    data class Frame @JvmOverloads constructor(override val pts: Long, val key: Boolean, val width: Int, val height: Int,
                     val rotation: Int, val revision: Long, val codec: StreamVideoCodec,
                     val config: ByteArray, val data: ByteArray, val stripe: StreamStripe? = null,
                     val abortPrevious: Boolean = false, val offset: Int = 0, val length: Int = data.size) : StreamDecodePump.Frame {
        /** В mailbox хранится неизменяемая пачка JNI. Копируем только свой AU сразу во вход декодера. */
        fun writeTo(input: java.nio.ByteBuffer) {
            check(length <= input.capacity()) { "Decoder input is too small: ${input.capacity()}/$length" }
            input.clear()
            input.put(data, offset, length)
        }
    }
    data class State(
        val firstOutputPts: Long? = null, val ended: Boolean = false, val inputs: Long = 0,
        val decoded: Long = 0, val shown: Long = 0, val discarded: Long = 0, val inflight: Int = 0,
        val decoderLeadUs: Long = 0, val shownPts: Long = -1, val outputPts: Long? = null,
        // Учитываем и кадры, отброшенные до показа. Ожидание часов и текстуры не относится к декодированию.
        val decodedPts: Long = -1, val waitingDecoder: Boolean = false, val shownRotation: Int = 0
    )
    private data class Clock(val position: Long = -1, val ready: Long = -1, val leadUs: Long = 0)
    private val lock = Object()
    private val input = ArrayDeque<Frame>()
    private val immediate = surfaceGate != null
    private var callbackThread: HandlerThread? = null
    private var decoderEvents: DecoderEvents? = null // lock
    private var wakeVersion = 0L // lock
    @Volatile private var running = true
    @Volatile private var generation = 0L
    @Volatile private var clock = Clock()
    @Volatile override var state = State()
        private set
    @Volatile override var failure: Exception? = null
        private set
    private var inputEnded = false // mailbox lock
    private var activeGeneration = -1L // Далее поля только video worker.
    private var decoderResources: VideoCodecResources? = null
    private val decoder: MediaCodec? get() = decoderResources?.codec
    override val timing = StreamViewerTrace(id)
    private var video: StreamDecodePump<Frame> = createVideoPump()
    private val info = MediaCodec.BufferInfo()
    private var videoRevision = 0L
    private var firstInputAtUs = 0L
    private var firstShown = false
    private var lastShownPts = -1L
    private val rotation = StreamFrameRotation()
    private var shownRotation = 0
    private var eosQueued = false
    private val main = Handler(Looper.getMainLooper())
    private val position: Long get() = clock.position
    private val ready: Long get() = clock.ready
    private val worker = Thread(::run, "stream-video-$id")

    override fun start() = worker.start()

    override val wantsInput: Boolean get() = synchronized(lock) { running && !inputEnded && input.size < 2 }

    private fun notifyLocked() { wakeVersion++; lock.notifyAll() }

    override fun offer(frame: Frame) = synchronized(lock) {
        check(running && !inputEnded && input.size < 2) { "Video mailbox full or closed id=$id size=${input.size}" }
        timing.offer(frame, immediate)
        input.addLast(frame); notifyLocked()
    }

    override fun update(position: Long, ready: Long, leadUs: Long) {
        val next = Clock(position, ready, leadUs)
        if (clock == next) return
        clock = next
        synchronized(lock) { notifyLocked() }
    }

    override fun finish() = synchronized(lock) { inputEnded = true; notifyLocked() }

    override fun reset() = synchronized(lock) {
        timing.reset()
        generation++; input.clear(); inputEnded = false; state = State(); clock = Clock()
        notifyLocked()
        LogManager.addLog("INFO", "video", "viewer video reset id=$id generation=$generation")
    }

    override fun close() {
        synchronized(lock) { running = false; notifyLocked() }
        check(Thread.currentThread() !== worker) {
            LogManager.addLog("ERROR", "video", "video close attempted self join id=$id"); "Video close cannot join its worker"
        }
        try { worker.join(250) } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
            LogManager.addLog("ERROR", "video", "video close join interrupted id=$id; owner retained: $e")
            throw e
        }
        check(!worker.isAlive) {
            LogManager.addLog("ERROR", "video", "video close pending id=$id worker=${worker.state}; owner retained")
            "Video worker cleanup pending id=$id"
        }
        releaseDecoder()
    }

    private fun releaseDecoder() {
        synchronized(lock) { decoderEvents = null }
        decoderResources?.close(); decoderResources = null
    }

    private inner class DecoderEvents(private val revision: Long) : MediaCodec.Callback() {
        private val indices = ArrayDeque<Int>()
        private val outputs = ArrayDeque<StreamDecodePump.Output>()
        private var error: MediaCodec.CodecException? = null
        private fun accept(change: () -> Unit): Boolean = synchronized(lock) {
            if (decoderEvents !== this || !running || activeGeneration != generation) return@synchronized false
            change(); notifyLocked(); true
        }
        override fun onInputBufferAvailable(codec: MediaCodec, index: Int) { accept { indices.addLast(index) } }
        override fun onOutputBufferAvailable(codec: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
            val at = System.nanoTime() / 1000
            val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
            val output = StreamDecodePump.Output(index, info.presentationTimeUs, eos, eos && info.size == 0)
            if (accept { outputs.addLast(output) })
                LogManager.videoTrace("fast decoded id=$id revision=$revision pts=${output.pts} atUs=$at eos=$eos")
        }
        override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) {
            if (accept {}) LogManager.videoTrace("fast decoder output id=$id revision=$revision format=$format")
        }
        override fun onError(codec: MediaCodec, error: MediaCodec.CodecException) { accept { this.error = error } }
        fun takeInput(): Int = synchronized(lock) { error?.let { throw it }; indices.pollFirst() ?: -1 }
        fun takeOutput(): StreamDecodePump.Output? = synchronized(lock) { error?.let { throw it }; outputs.pollFirst() }
    }

    private fun nextInput(codec: MediaCodec): Int = if (immediate) checkNotNull(decoderEvents).takeInput() else codec.dequeueInputBuffer(0)
    private fun step(now: Long) = video.step(position, now, immediate, ready)

    private fun run() {
        var reported = 0L
        var workMaxUs = 0L
        try {
            if (immediate) callbackThread = HandlerThread("stream-codec-$id").apply { start() }
            LogManager.addLog("INFO", "video", "viewer video worker started id=$id mailbox=2 immediate=$immediate")
            while (running) {
                val version = synchronized(lock) { wakeVersion }
                val requestedGeneration = generation
                if (activeGeneration != requestedGeneration) {
                    releaseDecoder(); video = createVideoPump(); firstInputAtUs = 0
                    eosQueued = false; videoRevision = 0; lastShownPts = -1
                    activeGeneration = requestedGeneration
                }
                val started = System.nanoTime() / 1000
                step(started)
                val frame = synchronized(lock) {
                    if (activeGeneration == generation && video.wantsInput) input.pollFirst() else null
                }
                if (frame != null) {
                    if (videoRevision != frame.revision) {
                        check(frame.key) { "Video revision does not start at KEY" }
                        releaseDecoder(); video = createVideoPump(); firstInputAtUs = 0
                        eosQueued = false; videoRevision = frame.revision; rotation.reset()
                    }
                    video.offer(frame, started); step(System.nanoTime() / 1000)
                }
                val finishing = synchronized(lock) { activeGeneration == generation && inputEnded && input.isEmpty() }
                val codec = decoder
                if (finishing && codec != null && video.input == null && video.output == null && !eosQueued) {
                    val index = nextInput(codec)
                    if (index >= 0) {
                        codec.queueInputBuffer(index, 0, 0, video.lastInputPts.coerceAtLeast(0), MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                        eosQueued = true
                    }
                }
                step(System.nanoTime() / 1000)
                video.checkProgress(System.nanoTime() / 1000, finishing)
                check(!video.ended || video.firstOutputPts != null || video.inputCount == 0L) { "Decoder ended without producing an image" }
                val next = State(video.firstOutputPts, video.ended || (finishing && codec == null),
                    video.inputCount, video.outputCount, video.shown, video.discarded, video.inflight,
                    video.decoderLeadUs, lastShownPts, video.output?.pts, video.decodedPts,
                    video.output == null && (video.inflight > 0 || video.input != null), shownRotation)
                val changed = synchronized(lock) {
                    if (activeGeneration == generation && state != next) { state = next; true } else false
                }
                if (changed || frame != null) wake()
                val now = System.nanoTime() / 1000
                workMaxUs = maxOf(workMaxUs, now - started)
                if (now - reported >= 1_000_000) {
                    reported = now
                    LogManager.videoTrace("android video worker id=$id generation=$activeGeneration revision=$videoRevision " +
                        "inputs=${video.inputCount} decoded=${video.outputCount} shown=${video.shown} discarded=${video.discarded} " +
                        "inflight=${video.inflight} decoderLeadUs=${video.decoderLeadUs} workMaxUs=$workMaxUs " +
                        "clock=$position shownPTS=$lastShownPts displayLagUs=${if (lastShownPts >= 0) position - lastShownPts else -1}")
                    workMaxUs = 0
                }
                synchronized(lock) {
                    if (running && activeGeneration == generation && (input.isEmpty() || !video.wantsInput)) {
                        val pending = video.input != null || video.output != null || video.inflight > 0 || (finishing && !next.ended)
                        if (!immediate || version == wakeVersion) lock.wait(if (immediate) 100 else if (pending) 5 else 50)
                    }
                }
            }
        } catch (e: Exception) {
            val report = running; running = false
            if (report) {
                failure = e
                LogManager.addLog("ERROR", "video", "viewer video worker failed id=$id generation=$activeGeneration: ${e.message}")
                wake()
            }
        } finally {
            running = false
            try { releaseDecoder() } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "viewer decoder cleanup pending id=$id; retained until close: $e")
            }
            callbackThread?.quitSafely()
            LogManager.addLog("INFO", "video", "viewer video worker exited id=$id decoderPending=${decoderResources != null}")
        }
    }

    private fun createVideoPump() = StreamDecodePump<Frame>(
        submit = { frame ->
            if (decoder == null) {
                val openingAtUs = System.nanoTime() / 1000
                check(frame.key)
                // TextureView поворачивает изображение по PTS. MediaCodec сохраняет размеры сенсора.
                val format = frame.codec.decoderFormat(frame.width, frame.height, 0, frame.config)
                val codecs = MediaCodecList(MediaCodecList.REGULAR_CODECS)
                val preferred = codecs.findDecoderForFormat(format)
                val candidates = codecs.codecInfos.filter { !it.isEncoder && frame.codec.mime in it.supportedTypes &&
                    (!immediate || (Build.VERSION.SDK_INT >= 29 && it.isHardwareAccelerated)) }
                    .sortedBy { if (it.name == preferred) 0 else 1 }
                if (candidates.isEmpty()) throw UnsupportedCodec("Unsupported decoder ${frame.codec.label}")
                var failure: Exception? = null
                for (candidate in candidates) {
                    try {
                        val capabilities = candidate.getCapabilitiesForType(frame.codec.mime)
                        if (!capabilities.isFormatSupported(format)) continue
                        val lowLatency = Build.VERSION.SDK_INT >= 30 &&
                            capabilities.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)
                        if (Build.VERSION.SDK_INT >= 30) format.setInteger(MediaFormat.KEY_LOW_LATENCY, if (lowLatency) 1 else 0)
                        val attempt = VideoCodecResources(MediaCodec.createByCodecName(candidate.name), candidate.name)
                        decoderResources = attempt
                        val codec = attempt.codec
                        if (immediate) {
                            val events = DecoderEvents(frame.revision)
                            synchronized(lock) { decoderEvents = events }
                            codec.setCallback(events, Handler(checkNotNull(callbackThread).looper))
                            check(checkNotNull(surfaceGate).submit { codec.configure(format, surface, null, 0); codec.start() }) { "Surface revoked" }
                        } else { codec.configure(format, surface, null, 0); codec.start() }
                        var firstRendered = true
                        val codecRevision = frame.revision
                        try {
                            codec.setOnFrameRenderedListener({ codec, pts, renderedNs ->
                                if (firstRendered) {
                                    firstRendered = false
                                    val callbackUs = System.nanoTime() / 1000
                                    val renderedUs = renderedNs / 1000
                                    val renderClockValid = renderedUs in requestedAtUs..callbackUs
                                    if (!renderClockValid) LogManager.addLog("WARN", "stream",
                                        "viewer surface timestamp outside request interval id=$id PTS=$pts renderedNs=$renderedNs " +
                                            "requestedUs=$requestedAtUs callbackUs=$callbackUs; using callback time")
                                    LogManager.addLog("INFO", "stream", "android first surface frame id=$id revision=$codecRevision " +
                                        "stage=surface_callback PTS=$pts elapsedUs=${callbackUs - requestedAtUs} " +
                                        "renderElapsedUs=${if (renderClockValid) renderedUs - requestedAtUs else -1} " +
                                        "callbackDelayUs=${if (renderClockValid) callbackUs - renderedUs else -1}")
                                    try { codec.setOnFrameRenderedListener(null, null) }
                                    catch (e: Exception) {
                                        LogManager.addLog("WARN", "stream", "viewer surface diagnostics detach id=$id: ${e.message}")
                                    }
                                }
                            }, main)
                        } catch (e: Exception) {
                            LogManager.addLog("WARN", "stream", "viewer presentation diagnostics unavailable id=$id: ${e.message}")
                        }
                        LogManager.addLog("INFO", "video", "viewer codec id=$id type=${frame.codec.label} decoder=${candidate.name} " +
                            "config=${frame.config.size} lowLatency=$lowLatency revision=$videoRevision " +
                            "elapsedUs=${System.nanoTime() / 1000 - requestedAtUs} openUs=${System.nanoTime() / 1000 - openingAtUs}")
                        break
                    } catch (e: Exception) {
                        failure = e
                        LogManager.addLog("WARN", "video", "viewer decoder unavailable id=$id codec=${candidate.name}: ${e.message}")
                        try { releaseDecoder() } catch (release: Exception) {
                            e.addSuppressed(release)
                            LogManager.addLog("ERROR", "video", "decoder fallback cleanup pending id=$id; aborting replacement: $release")
                            throw e
                        }
                        if (!surface.isValid) throw e
                    }
                }
                if (decoder == null) {
                    if (failure == null) throw UnsupportedCodec("Unsupported decoder format ${frame.codec.label} ${frame.width}x${frame.height}")
                    throw IllegalStateException("No available ${frame.codec.label} decoder", failure)
                }
            }
            val index = nextInput(decoder!!)
            if (index < 0) false else {
                val input = decoder!!.getInputBuffer(index) ?: error("Missing decoder input")
                frame.writeTo(input)
                if (firstInputAtUs == 0L) firstInputAtUs = System.nanoTime() / 1000
                if (immediate) LogManager.videoTrace("fast decode submit id=$id revision=$videoRevision pts=${frame.pts} atUs=${System.nanoTime() / 1000}")
                rotation.offer(frame)
                timing.input(frame.pts, 0)
                decoder!!.queueInputBuffer(index, 0, frame.length, frame.pts, 0); true
            }
        },
        receive = {
            var output: StreamDecodePump.Output? = null
            val codec = decoder
            if (codec != null && immediate) output = checkNotNull(decoderEvents).takeOutput()
            else if (codec != null) {
                for (attempt in 0 until 3) {
                    val index = codec.dequeueOutputBuffer(info, 0)
                    if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        LogManager.addLog("INFO", "video", "viewer output format id=$id revision=$videoRevision ${codec.outputFormat}")
                        continue
                    }
                    if (index >= 0) {
                        val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                        output = StreamDecodePump.Output(index, info.presentationTimeUs, eos, eos && info.size == 0)
                        if (!output.empty && video.firstOutputPts == null) {
                            val decodedAtUs = System.nanoTime() / 1000
                            LogManager.addLog("INFO", "video", "viewer first decoded frame id=$id revision=$videoRevision " +
                                "PTS=${output.pts} inputs=${video.inputCount} decoderLeadUs=${maxOf(0, video.lastInputPts - output.pts)} " +
                                "elapsedUs=${decodedAtUs - requestedAtUs} decodeUs=${decodedAtUs - firstInputAtUs}")
                        }
                    }
                    break
                }
            }
            if (output != null && !output.empty) {
                timing.decoded(output.pts, 0)
                if (!immediate && output.pts > position) timing.find(output.pts)?.waiting = System.nanoTime()
            }
            output
        },
        release = { output, render ->
            val current = running && activeGeneration == generation
            if (render && current && !firstShown) {
                firstShown = true
                LogManager.addLog("INFO", "stream", "android first frame id=$id stage=display_submit " +
                    "elapsedUs=${System.nanoTime() / 1000 - requestedAtUs} PTS=${output.pts} clockUs=$position " +
                    "readyUs=$ready readyAheadUs=${ready - output.pts} avUs=${output.pts - position} " +
                    "deviceLeadUs=${clock.leadUs}")
            }
            if (!output.empty) timing.find(output.pts)?.let {
                it.due = System.nanoTime()
                if (render && current) it.lanes[0].release = it.due else it.result = "discarded"
            }
            val displayed = if (render && current && immediate) {
                checkNotNull(surfaceGate).submit { decoder!!.releaseOutputBuffer(output.index, System.nanoTime()) }.also {
                    if (!it) decoder!!.releaseOutputBuffer(output.index, false)
                }
            } else {
                decoder!!.releaseOutputBuffer(output.index, render && current); render && current
            }
            if (immediate && !output.empty) LogManager.videoTrace("fast surface decision id=$id revision=$videoRevision pts=${output.pts} " +
                "atUs=${System.nanoTime() / 1000} submitted=$displayed requested=$render readyPts=$ready")
            if (displayed && immediate) timing.stats?.frame(StreamStats.Output.SUBMIT)
            val angle = rotation.at(output.pts)
            if (displayed) {
                shownRotation = angle
                timing.submitted(output.pts, "codecSurface"); lastShownPts = output.pts; onRendered()
            }
        }
    )
}

package com.utun.chat.data

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.view.Surface
import java.util.ArrayDeque
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/** Полосы расшифровывает родной reader, здесь только codec callbacks и GPU-показ. Внешний worker владеет
 * ограниченным mailbox, EGL/декодерами владеет один handler. На каждую текстуру приходится не более одного ожидаемого callback. */
internal class StreamStripedPlayback(
    private val id: Long, private val surface: Surface, private val gate: StreamVideoSurfaceGate?,
    private val wake: () -> Unit, private val onRendered: () -> Unit,
    private val wholeFrame: Boolean = false
) : StreamVideoSink {
    override val timing = StreamViewerTrace(id)
    private val lock = Any()
    private val incoming = ArrayDeque<StreamVideoPlayback.Frame>()
    private var queued = 0
    private var finishing = false
    @Volatile private var generation = 0L
    @Volatile private var closing = false
    @Volatile private var position = -1L
    @Volatile private var readyPts = -1L
    private var framePeriodUs = 33333L
    @Volatile private var anchor = -1L
    @Volatile override var state = StreamVideoPlayback.State()
        private set
    @Volatile override var failure: Exception? = null
        private set
    private val thread = HandlerThread("stream-stripes-$id")
    private lateinit var handler: Handler
    private val scheduled = AtomicBoolean()
    private var active = -1L
    private var graphics: StreamStripeGraphics? = null
    private var lifecycle = CountDownLatch(1)
    @Volatile private var closeFailure: Exception? = null

    private class Picture(val index: Int, val pts: Long)
    private inner class Lane(val stripe: StreamStripe) {
        val input = ArrayDeque<StreamVideoPlayback.Frame>()
        val indices = ArrayDeque<Int>()
        val output = ArrayDeque<Picture>()
        var owner: VideoCodecResources? = null
        var target: StreamStripeGraphics.Target? = null
        val part by lazy { listOf(stripe to checkNotNull(target)) }
        var lastPts = -1L
        var eos = false
        var ended = false
        var inflight = 0
        val codec get() = owner?.codec
    }
    private val lanes = mutableListOf<Lane>()
    private var format: StreamVideoPlayback.Frame? = null
    private var parts: List<Pair<StreamStripe, StreamStripeGraphics.Target>>? = null
    private var expected = 0
    private var framePts = -1L
    private val rotation = StreamFrameRotation()
    private var pendingRotation = 0
    private var readyRotation = 0
    private var shownRotation = 0
    private var first: Long? = null
    private var decodedPts = -1L
    private var pending = -1L
    private var requested = 0
    private var latched = 0
    private var ready = -1L
    private var replaced = 0L
    private var busy = 0L
    private var skipped = false
    private var inputs = 0L
    private var complete = 0L
    private var shown = 0L
    private var dropped = 0L
    private var staleStripes = 0L
    private var lastShown = -1L
    private var reportAt = 0L
    private val watchdog = Runnable { guarded { check(requested == latched) { "Stripe texture timeout pts=$pending requested=$requested latched=$latched" } } }

    override fun start() { thread.start(); handler = Handler(thread.looper) }
    override val wantsInput: Boolean get() = synchronized(lock) { !closing && failure == null && !finishing && queued < 8 }
    override fun offer(frame: StreamVideoPlayback.Frame) {
        synchronized(lock) {
            check(!closing && !finishing && queued < 8) { "Stripe mailbox closed/full queued=$queued" }
            timing.offer(frame, position == Long.MAX_VALUE)
            incoming.addLast(frame); queued++
        }
        schedule()
    }
    override fun update(position: Long, ready: Long, leadUs: Long) {
        readyPts = ready
        if (this.position != position) { this.position = position; schedule() }
    }
    fun anchor(pts: Long) { if (anchor != pts) { anchor = pts; schedule() } }
    override fun finish() { synchronized(lock) { finishing = true }; schedule() }
    override fun reset() {
        synchronized(lock) {
            timing.reset()
            generation++; incoming.clear(); queued = 0; finishing = false; state = StreamVideoPlayback.State()
        }
        schedule()
    }

    private fun schedule() {
        if (closing || failure != null || !scheduled.compareAndSet(false, true)) return
        if (!handler.post { scheduled.set(false); guarded(::drive) }) {
            scheduled.set(false); fail(IllegalStateException("Stripe worker rejected work"))
        }
    }
    private fun fail(e: Exception) {
        if (!closing) {
            failure = e
            LogManager.addLog("ERROR", "video", "stripe worker failed id=$id generation=$active: ${e.message}")
            wake()
        }
    }
    private fun guarded(action: () -> Unit) {
        if (!closing && failure == null) try { action() } catch (e: Exception) { fail(e) }
    }

    private fun drive() {
        val token = generation
        if (active != token) { releaseLanes(); active = token }
        val finish = synchronized(lock) {
            if (token != generation) return
            while (incoming.isNotEmpty()) route(incoming.removeFirst())
            finishing
        }
        // Подготавливаем текстуры заранее. При наличии часов аудио только показ ждёт PTS.
        if (ready >= 0 && active == generation) {
            val sample = timing.find(ready)
            val clock = position
            if (ready < anchor || (clock != Long.MAX_VALUE && ready < clock - 100_000)) {
                graphics?.discardViewer()
                sample?.result = "stale"
                ready = -1
                dropped++
            } else if (ready > clock) {
                if (sample != null && sample.waiting == 0L) sample.waiting = System.nanoTime()
            } else {
                if (sample != null && sample.due == 0L) sample.due = System.nanoTime()
                if (graphics?.submitViewer(ready, readyRotation, sample) == true) {
                    rendered(checkNotNull(format), ready, readyRotation)
                    ready = -1
                }
            }
        }
        present()
        var returned = 0
        for (lane in lanes) {
            while (lane.input.isNotEmpty() && lane.output.size < 2) {
                val frame = lane.input.first
                if (lane.owner == null) {
                    if (!frame.key) { lane.input.removeFirst(); returned++; continue }
                    open(lane, frame, token)
                }
                val slot = lane.indices.pollFirst() ?: break
                val codec = checkNotNull(lane.codec)
                frame.writeTo(checkNotNull(codec.getInputBuffer(slot)))
                timing.input(frame.pts, lane.stripe.index)
                codec.queueInputBuffer(slot, 0, frame.length, frame.pts, 0)
                if (lane.stripe.index == 0 && lane.lastPts >= 0) framePeriodUs = (frame.pts - lane.lastPts).coerceIn(1, 1_000_000)
                lane.input.removeFirst(); lane.inflight++; lane.lastPts = frame.pts; inputs++; returned++
            }
            if (finish && lane.input.isEmpty() && !lane.eos) {
                val codec = lane.codec
                if (codec == null) { lane.eos = true; lane.ended = true }
                else lane.indices.pollFirst()?.let {
                    codec.queueInputBuffer(it, 0, 0, lane.lastPts.coerceAtLeast(0), MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                    lane.eos = true
                }
            }
        }
        synchronized(lock) { if (token == generation) queued -= returned }
        val fullLayout = lanes.size == format?.stripe?.count
        val ended = finish && lanes.all { it.ended && it.input.isEmpty() } && requested == latched && ready < 0 &&
            (!fullLayout || lanes.any { it.output.isEmpty() && requested and (1 shl it.stripe.index) == 0 })
        if (ended) {
            pending = -1
            for (lane in lanes) while (lane.output.isNotEmpty()) drop(lane)
        }
        publish(ended || (finish && lanes.isEmpty()), returned != 0)
    }

    /** Native сохраняет порядок полос внутри кадра. Проверяем всю геометрию, не дожидаясь остальных полос перед decode. */
    private fun route(frame: StreamVideoPlayback.Frame) {
        val stripe = checkNotNull(frame.stripe)
        check(stripe.count in 1..4 && stripe.index in 0 until stripe.count) { "Invalid stripe index/count $stripe" }
        val previous = format
        if (previous == null) format = frame.copy(data = byteArrayOf(), config = byteArrayOf(), offset = 0, length = 0)
        else check(previous.revision == frame.revision && previous.width == frame.width && previous.height == frame.height &&
            previous.codec == frame.codec && previous.stripe?.count == stripe.count) { "Stripe format changed without reset" }
        if (frame.abortPrevious) {
            check(stripe.index == 0 && stripe.count > 1) { "Invalid ABORT_PREVIOUS stripe=$stripe" }
            if (expected != 0) {
                // Все входы нужны как опоры. present отсеет неполный набор выходов по несовпадающим PTS.
                LogManager.addLog("WARN", "video", "skip incomplete frame id=$id pts=$framePts stripes=$expected next=${frame.pts}")
                expected = 0
            }
        }
        check(stripe.index == expected && (expected == 0 || frame.pts == framePts)) { "Stripe order pts=${frame.pts}/$framePts index=${stripe.index}/$expected" }
        if (expected == 0) { check(frame.pts > framePts); framePts = frame.pts; rotation.offer(frame) }
        val top = if (stripe.index == 0) 0 else lanes[stripe.index - 1].stripe.let { it.top + it.height }
        check(stripe.top == top && stripe.height >= 16 && stripe.height % 2 == 0 && top + stripe.height <= frame.height &&
            (stripe.index + 1 != stripe.count || top + stripe.height == frame.height)) { "Invalid stripe geometry $stripe frameHeight=${frame.height}" }
        if (stripe.index == lanes.size) lanes.add(Lane(stripe))
        val lane = lanes[stripe.index]; check(lane.stripe == stripe) { "Stripe layout changed without revision" }
        lane.input.addLast(frame)
        expected = (expected + 1) % stripe.count
    }

    private fun open(lane: Lane, frame: StreamVideoPlayback.Frame, token: Long) {
        val started = System.nanoTime()
        val gpu = graphics ?: StreamStripeGraphics(surface, gate).also {
            graphics = it
            check(it.open()) { "Stripe output Surface unavailable" }
        }
        if (lanes.none { it.target != null }) {
            gpu.configureViewer(frame, handler, ::schedule)
            LogManager.addLog("INFO", "video", "viewer EGL id=$id stripes=${lane.stripe.count} buffered=${gpu.bufferedViewer} immediate=${position == Long.MAX_VALUE}")
        }
        val target = lane.target ?: gpu.target(frame.width, lane.stripe.height, handler) {
            if (valid(lane, token)) guarded { textureReady(lane) }
        }.also { lane.target = it }
        val mime = frame.codec.mime
        // Вендор может зарегистрировать отдельный low-latency decoder после обычного аппаратного.
        val candidates = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.mapNotNull { candidate ->
            if (candidate.isEncoder || mime !in candidate.supportedTypes) return@mapNotNull null
            val hw = Build.VERSION.SDK_INT >= 29 && candidate.isHardwareAccelerated
            if (!hw && gate?.hardwareOnly == true) return@mapNotNull null
            try {
                val config = frame.codec.decoderFormat(frame.width, lane.stripe.height, 0, frame.config)
                val caps = candidate.getCapabilitiesForType(mime)
                if (!caps.isFormatSupported(config)) return@mapNotNull null
                val low = Build.VERSION.SDK_INT >= 30 && caps.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)
                Triple(candidate, low, (if (hw) 0 else 2) + (if (low) 0 else 1))
            } catch (e: Exception) {
                LogManager.addLog("WARN", "video", "stripe decoder capabilities id=$id codec=${candidate.name}: $e")
                null
            }
        }.sortedBy { it.third }
        var cause: Exception? = null
        for ((candidate, low) in candidates) try {
            val config = frame.codec.decoderFormat(frame.width, lane.stripe.height, 0, frame.config)
            if (low) config.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            val codec = MediaCodec.createByCodecName(candidate.name)
            lane.owner = VideoCodecResources(codec, candidate.name)
            codec.setCallback(object : MediaCodec.Callback() {
                private fun accept(c: MediaCodec) = valid(lane, token) && lane.codec === c
                override fun onInputBufferAvailable(codec: MediaCodec, index: Int) {
                    if (accept(codec)) { lane.indices.addLast(index); schedule() }
                }
                override fun onOutputBufferAvailable(codec: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
                    if (!accept(codec)) return
                    guarded {
                        val end = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                        if (!end || info.size != 0) {
                            lane.inflight = (lane.inflight - 1).coerceAtLeast(0)
                            timing.decoded(info.presentationTimeUs, lane.stripe.index)
                            lane.output.addLast(Picture(index, info.presentationTimeUs))
                        } else codec.releaseOutputBuffer(index, false)
                        if (end) lane.ended = true
                        schedule()
                    }
                }
                override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) {
                    if (accept(codec)) LogManager.videoTrace("stripe format id=$id index=${lane.stripe.index} $format")
                }
                override fun onError(codec: MediaCodec, error: MediaCodec.CodecException) {
                    if (accept(codec)) fail(IllegalStateException("stripe=${lane.stripe.index} decoder=${codec.name}: ${error.diagnosticInfo}", error))
                }
            }, handler)
            codec.configure(config, target.input, null, 0); codec.start()
            LogManager.addLog("INFO", "video", "stripe decoder id=$id revision=${frame.revision} index=${lane.stripe.index}/${lane.stripe.count} " +
                "size=${frame.width}x${lane.stripe.height} codec=${candidate.name} lowLatency=$low pts=${frame.pts} " +
                "openUs=${(System.nanoTime() - started) / 1000}")
            return
        } catch (e: Exception) {
            LogManager.addLog("WARN", "video", "stripe decoder rejected id=$id index=${lane.stripe.index} codec=${candidate.name}: $e")
            cause = e; lane.owner?.close(); lane.owner = null
        }
        throw StreamVideoPlayback.UnsupportedCodec("No ${frame.codec.label} decoder for stripe ${frame.width}x${lane.stripe.height}: ${cause?.message ?: "no candidate"}")
    }

    private fun valid(lane: Lane, token: Long) = !closing && failure == null && token == generation && lanes.getOrNull(lane.stripe.index) === lane

    private fun drop(lane: Lane) {
        timing.find(lane.output.first.pts)?.result = "discarded"
        checkNotNull(lane.codec).releaseOutputBuffer(lane.output.removeFirst().index, false); staleStripes++
    }

    /** Одновременно собираем один PTS. Пока есть callback предыдущего PTS, не меняем назначение OES. */
    private fun present() {
        val current = format ?: return
        val count = checkNotNull(current.stripe).count
        val gpu = graphics ?: return
        if (requested != latched) {
            // У каждой полосы собственная OES. Пока другие текстуры в пути, можно отдать
            // новые выходы только этого же PTS. Смена кадра и отмена ждут всех callback.
            requestTextures(count)
            return
        }
        val immediate = position == Long.MAX_VALUE
        val early = gpu.bufferedViewer
        if (!immediate && ready >= 0) return
        for (lane in lanes) while (lane.output.isNotEmpty() && lane.output.first.pts < maxOf(anchor, pending)) drop(lane)
        if (!early && lanes.size != count) return
        if (wholeFrame && immediate) {
            val lane = lanes.single()
            while (lane.output.isNotEmpty() && lane.output.first.pts < readyPts - 2 * framePeriodUs) {
                decodedPts = lane.output.first.pts
                if (first == null) first = decodedPts
                drop(lane); dropped++; complete++
            }
        }
        if (pending >= 0) {
            // Отсутствующая полоса перешла к следующему кадру (например, после ABORT_PREVIOUS).
            val missing = lanes.any { requested and (1 shl it.stripe.index) == 0 && it.output.isNotEmpty() && it.output.first.pts > pending }
            if (missing || pending < anchor) {
                LogManager.videoTrace { "stripe incomplete id=$id pts=$pending mask=$latched" }
                staleStripes += Integer.bitCount(latched)
                pending = -1
                requested = 0
                latched = 0
            }
        }
        while (pending < 0) {
            if (!early && lanes.any { it.output.isEmpty() }) return
            var pts = lanes.maxOfOrNull { it.output.peekFirst()?.pts ?: -1 } ?: return
            if (pts < 0) return
            if (lanes.any { it.output.isNotEmpty() && it.output.first.pts < pts }) {
                for (lane in lanes) while (lane.output.isNotEmpty() && lane.output.first.pts < pts) drop(lane)
                continue
            }
            if (first == null && lanes.size == count && lanes.all { it.output.isNotEmpty() }) first = pts
            if (immediate && lanes.size == count && lanes.all { it.output.size > 1 }) {
                val latest = lanes[0].output.descendingIterator()
                while (latest.hasNext()) {
                    val candidate = latest.next().pts
                    if (lanes.all { lane -> lane.output.any { it.pts == candidate } }) { pts = candidate; break }
                }
                for (lane in lanes) while (lane.output.first.pts < pts) drop(lane)
            }
            if (!early && !immediate && pts > position) {
                timing.find(pts)?.let { if (it.waiting == 0L) it.waiting = System.nanoTime() }
                return
            }
            if (!early) timing.find(pts)?.due = System.nanoTime()
            if (pts <= maxOf(lastShown, ready) || (!immediate && pts < position - 100_000)) {
                for (lane in lanes) if (lane.output.peekFirst()?.pts == pts) drop(lane)
                dropped++; continue
            }
            pending = pts
            pendingRotation = rotation.at(pts)
            // Если декодеры уже получили следующий кадр и сильно отстали, экономим GPU.
            // Раз в 100 мс по шкале видео всё же показываем прогресс при постоянной перегрузке.
            skipped = immediate && early && pts < readyPts - 2 * framePeriodUs && lastShown >= 0 && pts - lastShown < 100_000 &&
                lanes.size == count && lanes.all { it.lastPts > pts }
            if (!skipped && gpu.bufferedViewer && !gpu.beginViewer()) {
                skipped = true
                busy++
                if (busy % 60L == 1L) LogManager.addLog("WARN", "video", "viewer slots busy id=$id pts=$pts skipped=$busy")
            }
        }
        requestTextures(count)
    }

    private fun requestTextures(count: Int) {
        val waiting = requested != latched
        for (lane in lanes) {
            val bit = 1 shl lane.stripe.index
            if (requested and bit != 0) continue
            if (lane.output.peekFirst()?.pts != pending) continue
            if (waiting) LogManager.videoTrace { "viewer overlapping textures id=$id pts=$pending lane=${lane.stripe.index} pendingMask=${requested xor latched}" }
            requested = requested or bit
            timing.find(pending)?.let {
                if (skipped) it.result = "skipped" else it.lanes[lane.stripe.index].release = System.nanoTime()
            }
            StreamFrameTrace.mark { "VC viewRelease $pending ${lane.stripe.index} ${System.nanoTime()}" }
            checkNotNull(lane.codec).releaseOutputBuffer(lane.output.removeFirst().index, !skipped)
            if (skipped) latched = requested
        }
        if (!waiting && requested != latched) check(handler.postDelayed(watchdog, 1000)) { "Stripe texture watchdog rejected" }
        if (skipped && latched == (1 shl count) - 1) {
            dropped++
            completed()
            schedule()
        }
    }

    private fun completed() {
        if (first == null) first = pending
        decodedPts = pending
        if (!skipped) complete++
        pending = -1
        requested = 0
        latched = 0
    }

    private fun textureReady(lane: Lane) {
        val current = format ?: return
        val bit = 1 shl lane.stripe.index
        if (requested and bit == 0 || latched and bit != 0) return
        checkNotNull(lane.target).latch()
        val index = lane.stripe.index
        val trace = timing.find(pending)?.lanes?.get(index)
        trace?.texture = System.nanoTime()
        StreamFrameTrace.mark { "VC viewTexture $pending $index ${System.nanoTime()}" }
        latched = latched or bit
        if (latched == requested) handler.removeCallbacks(watchdog)
        val full = latched == (1 shl checkNotNull(current.stripe).count) - 1
        val gpu = checkNotNull(graphics)
        if (gpu.bufferedViewer) {
            if (gpu.draw(current.height, 0, lane.part, finish = full) && full) {
                if (ready >= 0) { timing.find(ready)?.result = "replaced"; replaced++ }
                ready = pending; readyRotation = pendingRotation
            }
            trace?.draw = System.nanoTime()
            StreamFrameTrace.mark { "VC viewDraw $pending $index ${System.nanoTime()}" }
        } else if (full) {
            val layout = parts ?: lanes.map { it.stripe to checkNotNull(it.target) }.also { parts = it }
            if (gpu.draw(current.height, pendingRotation, layout)) rendered(current, pending, pendingRotation)
        }
        if (full) completed()
        if (latched == requested) drive()
    }

    private fun rendered(current: StreamVideoPlayback.Frame, pts: Long, angle: Int) {
        shownRotation = angle
        if (gate != null && graphics?.bufferedViewer != true) timing.stats?.frame(StreamStats.Output.SUBMIT)
        timing.submitted(pts, if (graphics?.bufferedViewer == true) "surfaceControl" else "egl")
        lastShown = pts; shown++; onRendered()
        val now = System.nanoTime() / 1000
        if (shown == 1L || now - reportAt >= 1_000_000) {
            LogManager.addLog(if (shown == 1L) "INFO" else "DEBUG", "video", "stripe composite id=$id revision=${current.revision} " +
                "pts=$lastShown shown=$shown count=${lanes.size} replaced=$replaced slotsBusy=$busy dropped=$dropped discardedOutputs=$staleStripes")
            reportAt = now
        }
    }

    private fun publish(ended: Boolean, room: Boolean) {
        val awaiting = ready.takeIf { it >= 0 } ?: pending.takeIf { it >= 0 }
        val next = StreamVideoPlayback.State(first, ended, inputs, complete, shown, dropped,
            lanes.sumOf { it.inflight }, shownPts = lastShown, shownRotation = shownRotation, outputPts = awaiting,
            decodedPts = decodedPts, waitingDecoder = requested == latched && lanes.size == format?.stripe?.count &&
                lanes.any { requested and (1 shl it.stripe.index) == 0 && it.output.isEmpty() && it.inflight > 0 })
        val changed = synchronized(lock) { if (active == generation && next != state) { state = next; true } else false }
        if (changed || room) wake()
    }

    private fun releaseLanes() {
        handler.removeCallbacks(watchdog)
        for (lane in lanes) {
            lane.owner?.close(); lane.owner = null
            lane.target?.close(); lane.target = null
        }
        graphics?.resetViewer()
        rotation.reset()
        requested = 0; ready = -1; replaced = 0; busy = 0
        lanes.clear(); format = null; parts = null; expected = 0; framePts = -1; first = null; pending = -1; latched = 0
        framePeriodUs = 33333L
        inputs = 0; complete = 0; shown = 0; dropped = 0; staleStripes = 0; lastShown = -1; decodedPts = -1; reportAt = 0
    }

    override fun close() {
        if (!::handler.isInitialized) return
        if (!closing || lifecycle.count == 0L && closeFailure != null) {
            closing = true; lifecycle = CountDownLatch(1); closeFailure = null
            if (!handler.post {
                try { releaseLanes(); graphics?.close(); graphics = null; thread.quitSafely() }
                catch (e: Exception) { closeFailure = e }
                finally { lifecycle.countDown() }
            }) {
                val error = IllegalStateException("Stripe shutdown post rejected id=$id")
                closeFailure = error; lifecycle.countDown(); throw error
            }
        }
        check(lifecycle.await(250, TimeUnit.MILLISECONDS)) { "Stripe cleanup pending id=$id" }
        closeFailure?.let { throw it }
        thread.join(250)
        check(!thread.isAlive) { "Stripe worker still exiting id=$id" }
    }
}

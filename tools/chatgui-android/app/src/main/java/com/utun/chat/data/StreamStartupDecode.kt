package com.utun.chat.data

/** Начальная синхронизация одного viewer. Reader измеряет продвижение готовых кадров,
 * сетка раз в 250 мс выбирает одну перегруженную плитку. Время и PTS в микросекундах. */
internal class StreamStartupDecode(private val id: Long) {
    private var codec = StreamVideoCodec.H264
    private var width = 0
    private var height = 0
    private var stripes = 0
    private var drained = false
    private var generation = 0L
    private var handle = 0L
    private var peerEpoch = 0L
    private var localEpoch = 0L
    private var firstOutputAt = -1L
    private var since = -1L
    private var firstPts = -1L
    private var firstLag = 0L
    private var firstCount = 0L
    private var lastPts = -1L
    private var previous = 0L
    private var pending = false
    private var busy = 0L
    private var slow = 0
    private var report = ""
    @Volatile var active = true
        private set
    @Volatile var stopped = false
        private set

    @Synchronized fun format(codec: StreamVideoCodec, width: Int, height: Int, stripes: Int) {
        this.codec = codec; this.width = width; this.height = height; this.stripes = stripes
        firstOutputAt = -1
        reset("format")
    }

    // nativeStreamStatus[8..12] — возраст свежей малой очереди, идентификатор выдачи и признак своего эфира.
    @Synchronized fun delivery(meta: LongArray, elapsedMs: Long) {
        if (generation != meta[4]) {
            generation = meta[4]; firstOutputAt = -1; reset("generation")
        }
        if (handle != meta[9] || peerEpoch != meta[10] || localEpoch != meta[11]) {
            handle = meta[9]; peerEpoch = meta[10]; localEpoch = meta[11]
            drained = false; reset("hop_changed")
        }
        if (!drained && (meta[8] in 0..elapsedMs || meta[12] != 0L)) {
            drained = true
            LogManager.addLog("DEBUG", "video", "startup delivery ready id=$id handle=$handle ageMs=${meta[8]}")
        }
    }

    @Synchronized fun reset(reason: String) {
        if (since >= 0) LogManager.addLog("DEBUG", "video", "startup decoder reset id=$id reason=$reason slowWindows=$slow")
        since = -1; slow = 0; busy = 0; lastPts = -1
    }

    /** MediaCodec асинхронный. Считаем время, когда ждём выход при поданном входе,
     * исключая удержание готового кадра по часам показа, ожидание текстур и сети. */
    @Synchronized fun observe(now: Long, target: Long, frame: StreamVideoPlayback.State) {
        if (!active || stopped) return
        val pts = frame.decodedPts
        if (pts < 0 || target < 0 || frame.ended) { reset("waiting_for_video"); return }
        if (firstOutputAt < 0) firstOutputAt = now
        val lag = target - pts
        if (lag <= 100_000) {
            // Android начинает показ сразу. Один первый вовремя показанный KEY ещё не доказывает синхронизацию.
            if (frame.shown > 0 && now - firstOutputAt >= 1_000_000) {
                active = false
                LogManager.addLog("DEBUG", "video", "startup decoder synchronized id=$id pts=$pts lagUs=$lag")
            }
            reset("caught_up")
            return
        }
        if (!drained) return
        if (since >= 0 && pending) busy += now - previous
        previous = now; pending = frame.waitingDecoder
        // Reader просыпается и по звуку. Подтверждение возможно только на новом выходе MediaCodec.
        if (pts == lastPts) return
        lastPts = pts
        val duration = now - since
        val count = frame.decoded + (if (stripes > 0) frame.discarded else 0)
        if (since >= 0) {
            if (duration < 1_000_000) return
            val advance = pts - firstPts
            val frames = count - firstCount
            if (advance <= 0 || frames <= 0) { reset("timeline_changed"); return }
            slow = if (advance <= duration + 10_000 && busy * 10 >= duration * 9 && lag + 10_000 >= firstLag) slow + 1 else 0
            fun fps(us: Long) = (frames * 10_000_000 / us) / 10.0
            report = "id=$id codec=${codec.label} size=${width}x$height stripes=$stripes slowWindows=$slow " +
                "pendingUs=$busy intervalUs=$duration lagUs=$firstLag->$lag frames=$frames ptsAdvanceUs=$advance " +
                "inflight=${frame.inflight} inputFps=${fps(advance)} decodedFps=${fps(duration)}"
            LogManager.addLog("DEBUG", "video", "startup decoder $report")
        }
        since = now; firstPts = pts; firstCount = count; firstLag = lag; busy = 0
    }

    private fun fresh(now: Long) = active && !stopped && slow > 0 && now - since <= 1_500_000
    @Synchronized private fun priority(now: Long): Long {
        if (!fresh(now)) return 0
        val weight = when (codec) {
            StreamVideoCodec.H264 -> 1
            StreamVideoCodec.VP9, StreamVideoCodec.H265 -> 2
            StreamVideoCodec.AV1 -> 3
            StreamVideoCodec.H266 -> 4
        }
        // При равном весе сначала выбираем подтверждённое отставание.
        return width.toLong() * height * weight * 2 + (if (slow >= 2) 1 else 0)
    }

    @Synchronized fun stopIfConfirmed(now: Long): Boolean {
        if (!fresh(now) || slow < 2) return false
        stopped = true
        LogManager.addLog("ERROR", "video", "startup decoder stopped $report")
        return true
    }

    companion object {
        fun checkGrid(viewers: List<StreamStartupDecode>, now: Long) {
            val candidate = viewers.maxByOrNull { it.priority(now) } ?: return
            if (!candidate.stopIfConfirmed(now)) return
            LogManager.addLog("WARN", "video", "multiview stopped decoder id=${candidate.id} rechecking remaining viewers")
            for (other in viewers) if (other !== candidate) other.reset("another_viewer_stopped")
        }
    }
}

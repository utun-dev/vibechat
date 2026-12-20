package com.utun.chat.data

import android.os.SystemClock
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import org.json.JSONObject
import java.nio.ByteBuffer
import java.util.Base64
import kotlin.math.abs
import kotlin.math.expm1
import kotlin.math.pow

/** Та же траектория, что VideoPlaybackRamp на ПК. Время и позиции в мс, скорость со знаком. */
internal data class PlaybackRamp(
    val start: Double, val factor: Double, val stop: Double, val duration: Double, val elapsed: Double
) {
    fun position(dt: Double, play: Boolean, speed: Double): Double {
        val span = duration * (if (play) 1 - factor else factor)
        val time = elapsed + dt
        if (!play && stop >= 0) {
            if (time >= span) return stop
            val power = speed * factor * span / (stop - start)
            return stop - (stop - start) * (1 - time / span).pow(power)
        }
        val t = minOf(time, span)
        val current = factor + (if (play) t else -t) / duration
        return start + speed * (t * (factor + current) / 2 + if (play) time - t else 0.0)
    }

    companion object {
        fun read(r: JSONObject): PlaybackRamp {
            val a = r.getJSONObject("ramp")
            val ramp = PlaybackRamp(a.getDouble("start"), a.getDouble("factor"), a.getDouble("stop"),
                a.getDouble("duration"), a.getDouble("elapsed"))
            require(ramp.factor in 0.0..1.0 && ramp.duration > 0 && ramp.elapsed in 0.0..ramp.duration)
            if (ramp.stop >= 0) require(!r.getBoolean("playing") && (ramp.stop - ramp.start) * r.getDouble("speed") > 0)
            return ramp
        }
    }
}

/** Выбег на паузе или возврат к ползунку. Время в мс, у общей кривой FileTempoReturn — в мкс. */
internal class JogCoast(private val decay: Double, private val curve: FileTempoReturn?, private val phase: Double,
                        private val scale: Double, val correction: Double) {
    fun distance(dt: Double, speed: Double): Double {
        val travel = if (curve == null) -speed * decay * expm1(-dt / decay)
            else scale * curve.distanceUs(phase * 1000, dt * 1000) / 1000
        // Убираем расхождение фаз плавно. Поправка за шаг не может развернуть ленту.
        val limit = abs(travel) * .5
        return travel + correction - (correction * (dt / 120).coerceAtMost(1.0)).coerceIn(-limit, limit)
    }

    companion object {
        fun read(r: JSONObject, old: VideoState?, now: Long): JogCoast {
            val c = r.getJSONObject("coast")
            val decay = c.optDouble("decay", 0.0)
            val curve = if (c.has("decay")) null else FileTempoReturn(c.getDouble("start").toFloat(), c.getDouble("target").toFloat())
            val phase = c.optDouble("elapsed", 0.0)
            val scale = c.optDouble("scale", 1.0)
            require((curve != null || decay > 0) && phase >= 0 && scale in 0.0..1.0)
            val previous = old?.coast
            val continuous = previous != null && previous.decay == decay && previous.curve?.target == curve?.target &&
                phase >= previous.phase && now - old.seen <= 600
            val correction = if (continuous) old.projected(now) - r.getDouble("display") else 0.0
            return JogCoast(decay, curve, phase, scale, correction)
        }
    }
}

internal data class VideoState(
    val session: String, val seq: Long, val seen: Long, val duration: Int, val position: Int, val display: Double,
    val playing: Boolean, val speed: Double, val rate: Int, val mode: Int, val smooth: Boolean, val audio: Int, val volume: Int,
    val start: Int, val stop: Int, val frame: Long, val exact: Boolean, val selected: Int, val rev: Int, val count: Int,
    val marks: List<Int>, val keys: ByteArray?, val strip: FrameStrip?, val rejected: Long,
    val stamp: Long, val ramp: PlaybackRamp?, val coast: JogCoast?, val grab: Long, val anchor: Double, val compressorDb: Int, val history: Boolean
) {
    val slow get() = mode == 2
    fun projected(now: Long): Double {
        val elapsed = (now - seen).coerceIn(0, if (coast == null) 400 else 600).toDouble()
        val ms = when {
            ramp != null -> ramp.position(elapsed, playing, speed)
            coast != null -> display + coast.distance(elapsed, speed)
            playing -> display + elapsed * speed
            else -> display
        }
        return ms.coerceIn(0.0, duration.toDouble())
    }

    companion object {
        val compressorOptions = 0..50 step 10

        fun read(r: JSONObject, last: VideoState?, now: Long): VideoState {
            val session = r.getString("session")
            val old = last?.takeIf { it.session == session }
            val stamp = r.getLong("stamp")
            val play = r.getBoolean("playing")
            val speed = r.getDouble("speed")
            val ramp = if (!r.has("ramp")) null else {
                val incoming = PlaybackRamp.read(r)
                val previous = old?.ramp
                // Повтор фазы с другой сетевой задержкой не должен сдвигать уже запущенный переход.
                if (previous != null && old.playing == play && old.speed == speed && previous.copy(elapsed = incoming.elapsed) == incoming)
                    previous.copy(elapsed = previous.elapsed + (now - old.seen))
                else incoming
            }
            if (r.has("event")) {
                require(old != null && ramp != null && r.getString("event") == "ramp")
                return old.copy(stamp = stamp, seen = now, ramp = ramp, coast = null, playing = play, speed = speed)
            }
            val coast = if (r.has("coast")) JogCoast.read(r, old, now) else null
            val rev = r.getInt("rev")
            val count = r.getInt("count")
            val duration = r.getInt("duration")
            val mode = r.getInt("mode")
            val compressorDb = r.getInt("compressor")
            require(compressorDb in compressorOptions) { "Invalid video compressor max gain $compressorDb" }
            require(duration >= 0 && count >= 0 && mode in 0..2)
            var marks = old?.takeIf { it.rev == rev }?.marks.orEmpty()
            fun decode(field: String) = Base64.getDecoder().decode(r.getString(field))
            if (r.has("marks") && r.getInt("first") == marks.size) {
                val buf = ByteBuffer.wrap(decode("marks"))
                require(buf.remaining() % 4 == 0)
                val page = List(buf.remaining() / 4) { buf.int }
                require(marks.size + page.size <= count && page.isNotEmpty() && page.first() > (marks.lastOrNull() ?: -1))
                require(page.zipWithNext().all { it.first < it.second })
                marks = marks + page
            }
            val strip = if (mode != 2) null else if (r.has("frames")) {
                val buf = ByteBuffer.wrap(decode("frames"))
                require(buf.remaining() in 5..640 && buf.remaining() % 5 == 0)
                val keys = mutableListOf<Boolean>()
                val times = List(buf.remaining() / 5) { buf.int.also { keys.add(buf.get().toInt() != 0) } }
                require(times.zipWithNext().all { it.first < it.second })
                val page = FrameStrip(times, keys, r.getBoolean("left"), r.getBoolean("right"))
                old?.strip?.merge(page) ?: page
            } else old?.strip
            val keys = if (r.has("keys")) decode("keys").also { require(it.size == 256) } else old?.keys
            return VideoState(session, r.getLong("seq"), now, duration,
                r.getInt("position"), r.getDouble("display"), play, speed, r.getInt("rate"),
                mode, r.getBoolean("smooth"), r.getInt("audio"), r.getInt("volume"), r.getInt("start"), r.getInt("stop"),
                r.getLong("frame"), r.getBoolean("exact"), r.getInt("selected"), rev, count, marks, keys, strip,
                if (!r.optBoolean("ok", true)) r.getLong("seq") else old?.rejected ?: 0, stamp, ramp, coast,
                r.optLong("grab"), r.optDouble("anchor", 0.0), compressorDb, r.optBoolean("history", old?.history ?: false))
        }
    }
}

/** Оповещения и резервный опрос обновляют один список. Ответ, отправленный до закрытия или смены
 * ролика, может прийти позже события. Запоминаем завершённые сессии на время жизни ответа. */
internal class VideoPresence {
    data class Source(val session: String, val seen: Long)
    private val sources = MutableStateFlow<Map<VideoRemote.Target, Source>>(emptyMap())
    private val retired = mutableMapOf<Pair<VideoRemote.Target, String>, Long>()
    val available = sources.asStateFlow()

    fun clear() {
        retired.clear()
        sources.value = emptyMap()
    }

    fun observe(key: VideoRemote.Target, session: String, now: Long): Boolean {
        retired.entries.removeAll { now - it.value >= VideoRemote.TTL }
        if (retired.containsKey(key to session)) return false
        val old = sources.value[key]
        if (old != null && old.session != session) retired[key to old.session] = now
        sources.value = sources.value.filterValues { now - it.seen < VideoRemote.TTL } + (key to Source(session, now))
        return true
    }

    fun close(key: VideoRemote.Target, session: String, now: Long) {
        retired.entries.removeAll { now - it.value >= VideoRemote.TTL }
        retired[key to session] = now
        if (sources.value[key]?.session == session) sources.value = sources.value - key
    }
}

/** Главный поток Android. Запросы адресуются только паре группа + устройство, вне экрана нет фоновой службы. */
internal object VideoRemote {
    data class Target(val group: String, val peer: String)
    private const val LOG = "Video remote"
    private const val HEADER = 73 // CHAT_MP3_EVENT_SIZE
    private const val LANE = 4 // CHAT_VIDEO_REMOTE
    const val TTL = 15_000L
    private val presence = VideoPresence()
    val available = presence.available
    private val player = MutableStateFlow<VideoState?>(null)
    val state = player.asStateFlow()
    private var target: Target? = null
    private var onClosed: (() -> Unit)? = null
    private var seq = System.currentTimeMillis() * 1000
    private var opened = seq
    private var packets = 0
    private var traffic = 0
    private var reportAt = 0L

    fun attach(next: Target?, closed: (() -> Unit)? = null) {
        target = next
        onClosed = closed
        opened = seq
        player.value = null
        LogManager.addLog("INFO", LOG, "Target changed peer=${next?.peer?.take(12)}")
    }

    private fun send(to: Target, op: String, args: JSONObject): Long {
        val id = ++seq
        val data = args.put("v", 1).put("op", op).put("seq", id).toString().encodeToByteArray()
        if (data.size > 1600 || !NativeLib.isReady() || !MemberFilesProtocol.validAddress(to.group) ||
            !MemberFilesProtocol.validAddress(to.peer) || !NativeLib.nativeVideoRemoteSend(MemberFilesProtocol.addressBytes(to.group),
                MemberFilesProtocol.addressBytes(to.peer), data)) {
            LogManager.addLog("WARN", LOG, "Could not queue op=$op peer=${to.peer.take(12)}")
            return 0
        }
        traffic += data.size
        return id
    }

    fun probe(to: Target) = send(to, "probe", JSONObject())

    fun refresh(to: Target, frameAt: Int? = null) {
        if (target != to) return
        val p = player.value
        val request = JSONObject().put("session", p?.session.orEmpty()).put("rev", p?.rev ?: -1)
            .put("first", p?.marks?.size ?: 0).put("keys", p?.keys != null)
        if (frameAt != null) request.put("frameAt", frameAt).put("sent", SystemClock.elapsedRealtime())
        send(to, "state", request)
    }

    fun requestFrames(p: VideoState, frameAt: Int) {
        val to = target ?: return
        if (player.value?.session != p.session || !p.slow) return
        LogManager.videoTrace { "Remote strip request at=$frameAt display=${p.display} speed=${p.speed}" }
        refresh(to, frameAt)
    }

    fun command(p: VideoState, op: String, value: Int = 0, from: Int = -1, kind: String = "",
                grab: Long = 0, delta: Int? = null): Long {
        val to = target ?: return 0
        val current = player.value ?: return 0
        if (current.session != p.session || SystemClock.elapsedRealtime() - current.seen >= 2000) {
            LogManager.addLog("WARN", LOG, "Stale session op=$op grab=$grab")
            return 0
        }
        if (op == "adjacent") LogManager.videoDebug("Remote adjacent direction=$value session=${p.session}")
        return send(to, op, JSONObject().put("session", p.session).put("value", value).put("rev", p.rev)
            .put("from", from).put("kind", kind).put("grab", grab).put("delta", delta))
    }

    fun onEvent(type: Int, bytes: ByteArray?) {
        if (type == 13) {
            presence.clear()
            attach(null)
            return
        }
        try {
            require(bytes != null && bytes.size in HEADER + 1..HEADER + 1600 && bytes[0].toInt() == LANE)
            val key = Target(MemberFilesProtocol.addressHex(bytes.copyOfRange(1, 33)), MemberFilesProtocol.addressHex(bytes.copyOfRange(33, 65)))
            val now = SystemClock.elapsedRealtime()
            val r = JSONObject(bytes.decodeToString(HEADER))
            val old = player.value
            val event = r.has("event")
            val session = r.getString("session")
            require(r.getInt("v") == 1 && session.length in 1..16)
            val action = r.optString("event")
            if (action == "opened") {
                LogManager.addLog("INFO", LOG, "Player opened session=$session peer=${key.peer.take(12)}")
                presence.observe(key, session, now)
                return
            }
            if (action == "closed") {
                val current = available.value[key]?.session
                presence.close(key, session, now)
                if (key != target || session != (current ?: old?.session)) return
                LogManager.addLog("INFO", LOG, "Player closed session=$session peer=${key.peer.take(12)}")
                val dismiss = onClosed
                attach(null)
                dismiss?.invoke()
                return
            }
            if (event && (key != target || session != old?.session)) return
            val n = if (event) 0L else r.getLong("seq").also { require(it in 1..seq) }
            if (!event && !r.has("position")) {
                presence.observe(key, session, now)
                return
            }
            if (key != target || !event && (n <= opened || n <= (old?.seq ?: 0))) return
            if (old?.session == session && r.getLong("stamp") <= old.stamp) return
            val state = VideoState.read(r, old, now)
            if (available.value[key]?.session != session && !presence.observe(key, session, now)) return
            if (state.compressorDb != old?.compressorDb) LogManager.videoDebug("Remote compressor maxGain=${state.compressorDb}dB")
            if ((old?.coast == null) != (state.coast == null))
                LogManager.videoDebug("Remote coast active=${state.coast != null} at=${state.display} speed=${state.speed}")
            if (state.coast != null) LogManager.videoTrace {
                "Remote coast seq=$n at=${state.display} speed=${state.speed} correction=${state.coast.correction}ms"
            }
            if (r.has("frameAt")) LogManager.videoTrace {
                val strip = state.strip
                "Remote strip seq=$n at=${r.getInt("frameAt")} rtt=${now - r.optLong("sent")}ms hit=${r.has("frames")} " +
                    "range=${strip?.times?.first()}..${strip?.times?.last()}"
            }
            if (state.grab != 0L && state.grab != old?.grab)
                LogManager.videoDebug("Remote jog grab=${state.grab} anchor=${state.anchor} display=${state.display}")
            if (event) LogManager.addLog("DEBUG", LOG, "Ramp stamp=${state.stamp} play=${state.playing} speed=${state.speed} ${state.ramp}")
            if (state.session != player.value?.session) LogManager.addLog("INFO", LOG, "Session=${state.session} duration=${state.duration}")
            if (!event && state.rejected == n) LogManager.addLog("WARN", LOG, "Command refused seq=$n revision=${state.rev}")
            player.value = state
            traffic += bytes.size - HEADER
            packets++
            if (now - reportAt >= 10000) {
                LogManager.addLog("DEBUG", LOG, "Replies=$packets payload=$traffic bytes marks=${state.marks.size}/${state.count} " +
                    "frames=${state.strip?.times?.size ?: 0} covered=${state.strip?.covers(state.display)}")
                packets = 0
                traffic = 0
                reportAt = now
            }
        } catch (e: Exception) {
            LogManager.addLog("WARN", LOG, "Invalid response bytes=${bytes?.size}: ${e.message}")
        }
    }
}

package com.utun.chat.data

import android.os.SystemClock
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeoutOrNull
import org.json.JSONArray
import org.json.JSONObject
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicLong

/** Пульт не получает и не декодирует звук. Узел проверяет devgroup до доставки каждого пакета. */
object Mp3Remote {
    private const val HEADER = 73
    private const val PRESENCE_LANE = 0
    private const val LANE = 3
    internal const val TTL = 15_000L
    internal const val STATE_ONLY = Int.MAX_VALUE // Desktop ограничит first концом плейлиста.
    private const val MAX_PAYLOAD = 1600 // CHAT_MP3_MAX_PAYLOAD

    enum class SendResult { Queued, TooLarge, Unavailable }

    enum class PlaybackMode(val wire: Int) {
        Single(0), RepeatTrack(1), RepeatList(2), ShuffleList(3);

        fun next(): PlaybackMode = entries[(ordinal + 1) % entries.size]
    }

    data class Track(val id: String, val name: String)
    data class SourceKey(val group: String, val peer: String)
    data class Source(val session: String, val seen: Long) {
        fun available(now: Long) = now - seen < TTL
    }
    data class Player(
        val session: String,
        val seen: Long,
        val revision: String = "",
        val count: Int = 0,
        val tracks: Map<Int, Track> = emptyMap(),
        val selected: Int = -1,
        val active: String = "",
        val playing: Boolean = false,
        val position: Int = 0,
        val volume: Int = 70,
        val duration: Double = 0.0,
        val snapshotAt: Long = 0,
        val mode: PlaybackMode = PlaybackMode.Single,
        val activeTitle: String = "",
        val paused: Boolean = false,
        val canNext: Boolean = false,
    ) {
        fun available(now: Long) = session.isNotEmpty() && now - seen < TTL
        fun firstMissing(): Int = (0 until count).firstOrNull { !tracks.containsKey(it) } ?: 0
    }

    private val _players = MutableStateFlow<Map<String, Player>>(emptyMap())
    val players = _players.asStateFlow()
    private val _sources = MutableStateFlow<Map<SourceKey, Source>>(emptyMap())
    val sources = _sources.asStateFlow()
    /** Одна страница раскладки принадлежит конкретной сессии, окну и версии ручного выбора. */
    data class Speakers(val session: String, val view: String, val revision: String, val seen: Long, val sequence: Long,
                        val active: Int, val pin: Int, val count: Int, val numbers: Map<Int, Int>) {
        fun nextPage() = (0 until count).firstOrNull { it !in numbers } ?: 0

        companion object {
            fun read(old: Speakers?, session: String, json: JSONObject, now: Long): Speakers {
                val sequence = json.getLong("sequence")
                if (old?.session == session && old.sequence >= sequence) return old
                val view = json.optString("view")
                val revision = json.optString("revision")
                val count = json.optInt("count")
                val first = json.optInt("first")
                val page = json.optJSONArray("numbers") ?: JSONArray()
                require(count in 0..65_536 && first in 0..count && page.length() <= minOf(64, count - first))
                val known = old?.takeIf { it.session == session && it.view == view && it.revision == revision && it.count == count }?.numbers.orEmpty()
                val numbers = (0 until page.length()).associate { i -> first + i to page.getInt(i).also { require(it > 0) } }
                return Speakers(session, view, revision, now, sequence, json.optInt("active"), json.optInt("pin"), count, known + numbers)
            }
        }
    }

    /** Последовательные касания ждут подтверждения предыдущего выбора, включая два быстрых нажатия одного номера. */
    class SpeakerKeys {
        private val gestures = Mutex()
        suspend fun press(peer: String, shown: Speakers, number: Int, states: StateFlow<Map<String, Speakers>>,
                          send: (Speakers, Int) -> SendResult): SendResult {
            val queued = gestures.isLocked
            return gestures.withLock {
                val state = if (queued) states.value[peer] else shown
                if (state == null || state.session != shown.session || state.view != shown.view) return@withLock SendResult.Unavailable
                val pin = if (state.pin == number) 0 else number
                val sent = send(state, pin)
                if (sent != SendResult.Queued) return@withLock sent
                val reply = withTimeoutOrNull(2000) {
                    states.first { all ->
                        val next = all[peer]
                        next == null || next.session != state.session || next.view != state.view || next.revision != state.revision
                    }
                }?.get(peer)
                if (reply?.session == state.session && reply.view == state.view && reply.pin == pin) return@withLock sent
                LogManager.addLog("WARN", "MP3 remote", "Speaker selection unconfirmed pin=$pin view=${state.view} revision=${state.revision}")
                SendResult.Unavailable
            }
        }
    }
    private val _speakers = MutableStateFlow<Map<String, Speakers>>(emptyMap())
    val speakers = _speakers.asStateFlow()
    private val speakerSequence = AtomicLong()

    fun requestSpeakers(peer: String, session: String, previous: Speakers?, pin: Int? = null): SendResult {
        val packet = JSONObject().put("type", "speakers").put("session", session).put("sequence", speakerSequence.incrementAndGet())
            .put("first", previous?.nextPage() ?: 0)
        if (pin != null && previous != null) {
            packet.put("view", previous.view).put("revision", previous.revision).put("pin", pin)
            LogManager.addLog("INFO", "MP3 remote", "Speaker selection requested pin=$pin view=${previous.view} revision=${previous.revision}")
        }
        return send(peer, packet)
    }

    private fun send(peer: String, packet: JSONObject): SendResult {
        val payload = packet.put("v", 1).toString().encodeToByteArray()
        val op = packet.optString("op", packet.optString("type"))
        if (payload.size > MAX_PAYLOAD) {
            LogManager.addLog("WARN", "MP3 remote", "Payload too large op=$op bytes=${payload.size} limit=$MAX_PAYLOAD")
            return SendResult.TooLarge
        }
        if (!NativeLib.isReady() || !MemberFilesProtocol.validAddress(peer)) {
            if (op == "move" || op == "mode" || packet.has("pin"))
                LogManager.addLog("WARN", "MP3 remote", "Player unavailable op=$op session=${packet.optString("session")}")
            return SendResult.Unavailable
        }
        if (!NativeLib.nativeMp3RemoteSend(MemberFilesProtocol.addressBytes(peer), payload)) {
            LogManager.addLog("WARN", "MP3 remote", "Could not queue op=$op session=${packet.optString("session")}")
            return SendResult.Unavailable
        }
        return SendResult.Queued
    }

    fun refresh(peer: String, session: String, first: Int) =
        send(peer, JSONObject().put("type", "state").put("session", session).put("first", first))

    fun command(peer: String, session: String, op: String, id: String = "", value: Int = 0, first: Int = 0) = send(peer,
        JSONObject().put("type", "command").put("session", session).put("op", op).put("id", id).put("value", value).put("first", first))

    fun move(peer: String, session: String, ids: Set<String>, before: String, revision: String): SendResult {
        val packet = JSONObject().put("type", "command").put("session", session).put("op", "move").put("before", before).put("revision", revision)
        if (ids.size == 1) packet.put("id", ids.first()) else packet.put("ids", JSONArray(ids))
        return send(peer, packet)
    }

    fun onEvent(type: Int, bytes: ByteArray?) {
        if (type == 13) { _players.value = emptyMap(); _sources.value = emptyMap(); _speakers.value = emptyMap(); return }
        if (bytes == null || bytes.size !in (HEADER + 1)..(HEADER + MAX_PAYLOAD)) return
        if (bytes[0].toInt() == PRESENCE_LANE) { recordSource(bytes); return }
        if (bytes[0].toInt() != LANE) return
        try {
            val peer = MemberFilesProtocol.addressHex(bytes.copyOfRange(33, 65))
            val json = JSONObject(bytes.decodeToString(HEADER))
            val session = json.getString("session")
            require(MemberFilesProtocol.validAddress(peer) && json.getInt("v") == 1 && session.length <= 16)
            val now = SystemClock.elapsedRealtime()
            when (json.getString("type")) {
                "speakers" -> {
                    if (_players.value[peer]?.session != session) return
                    _speakers.update { all ->
                        all.filterValues { now - it.seen < TTL } + (peer to Speakers.read(all[peer], session, json, now))
                    }
                }
                "presence" -> _players.update { all ->
                    val fresh = all.filterValues { it.available(now) }
                    // Ответ без снимка означает, что запрошенная сессия закрылась или сменилась.
                    fresh - peer
                }
                "state" -> {
                    val revision = json.getString("revision")
                    val count = json.getInt("count"); val first = json.getInt("first")
                    val page = json.getJSONArray("tracks")
                    require(count in 0..65_536 && first in 0..count && page.length() <= minOf(3, count - first))
                    val modeCode = json.optInt("mode", PlaybackMode.Single.wire)
                    val mode = PlaybackMode.entries.firstOrNull { it.wire == modeCode } ?: error("Invalid playback mode $modeCode")
                    val tracks = (0 until page.length()).associate { i ->
                        val track = page.getJSONObject(i)
                        (first + i) to Track(track.getString("id"), track.getString("name"))
                    }
                    _players.update { all ->
                        val previous = all[peer]?.takeIf { it.session == session && it.revision == revision }
                        all + (peer to Player(session, now, revision, count, previous?.tracks.orEmpty() + tracks,
                            json.getInt("selected"), json.getString("active"), json.getBoolean("playing"),
                            json.getInt("position").coerceIn(0, 10_000), json.getInt("volume").coerceIn(0, 100),
                            json.getDouble("duration").coerceIn(0.0, 86_400.0), now, mode,
                            json.getString("activeTitle"), json.getBoolean("paused"), json.getBoolean("canNext")))
                    }
                }
            }
        } catch (e: Exception) {
            LogManager.addLog("WARN", "MP3 remote", "Rejected reply bytes=${bytes.size}: ${e.message}")
        }
    }

    private fun recordSource(bytes: ByteArray) {
        if (bytes.size != HEADER + 8) { LogManager.addLog("WARN", "MP3 remote", "Invalid group announcement size=${bytes.size}"); return }
        val group = MemberFilesProtocol.addressHex(bytes.copyOfRange(1, 33))
        val peer = MemberFilesProtocol.addressHex(bytes.copyOfRange(33, 65))
        val session = ByteBuffer.wrap(bytes, HEADER, 8).long.toULong()
        if (group.isEmpty() || peer.isEmpty() || session == 0UL) {
            LogManager.addLog("WARN", "MP3 remote", "Invalid group announcement address/session"); return
        }
        val now = SystemClock.elapsedRealtime()
        val key = SourceKey(group, peer)
        val value = Source(session.toString(16), now)
        _sources.update { all ->
            val fresh = all.filterValues { it.available(now) }
            if (key in fresh || fresh.size < 256) fresh + (key to value) else fresh
        }
    }
}

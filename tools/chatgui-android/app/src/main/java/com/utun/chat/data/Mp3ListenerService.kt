package com.utun.chat.data

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.widget.Toast
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import com.utun.chat.MainActivity
import com.utun.chat.R
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.withContext
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/** Сеанс принадлежит foreground service. Worker последовательно владеет JNI, очередью PCM и AudioTrack. */
internal class Mp3ListenerService : Service() {
    data class Source(val group: String, val peer: String, val session: String, val label: String) {
        val key get() = Mp3Remote.SourceKey(group, peer)
        fun available() = Mp3Remote.sources.value[key]?.let { it.session == session && it.available(SystemClock.elapsedRealtime()) } == true
    }

    private data class Request(val id: Long, val source: Source)
    private enum class Stop(val text: Int, val fade: Boolean = false) {
        User(R.string.mp3_listen_disconnected, true),
        Core(R.string.mp3_listen_core_stopped), Call(R.string.mp3_listen_call), Focus(R.string.mp3_listen_focus),
        Destroyed(R.string.mp3_listen_disconnected), Error(R.string.mp3_listen_error),
    }
    data class View(
        val id: Long, val source: Source, val status: Int = R.string.mp3_listen_connecting,
        val active: Boolean = true, val title: String = "", val position: Long = 0, val duration: Long = 0,
        val volume: Int = 70, val advance: Int = 0, val outputs: Outputs = Outputs(), val duck: VadDuck = VadDuck(),
    )
    data class VadDuck(val db: Int = 10, val holdTenths: Int = 7) {
        companion object { const val MAX_DB = 60; const val MAX_HOLD_TENTHS = 30 }
    }
    data class Outputs(
        val devices: List<Mp3OutputDevice> = emptyList(), val selectedId: Int? = null,
        val actual: Mp3OutputDevice? = null, val switching: Boolean = false, val fallback: Boolean = false,
    )
    data class Meter(val id: Long, val level: Mp3LevelMeter.Level)

    companion object {
        const val OPEN_EXTRA = "com.utun.chat.extra.MP3_LISTENER"
        private const val ACTION_START = "com.utun.chat.mp3.START"
        private const val ACTION_STOP = "com.utun.chat.mp3.STOP"
        private const val CHANNEL = "mp3_listener"
        private const val NOTIFICATION = 1007
        private val main = Handler(Looper.getMainLooper())
        private val _view = MutableStateFlow<View?>(null)
        val view = _view.asStateFlow()
        private val _window = MutableStateFlow<String?>(null)
        val window = _window.asStateFlow()
        private val _meter = MutableStateFlow<Meter?>(null)
        val meter = _meter.asStateFlow()
        @Volatile private var meterGroup: String? = null

        // Эти поля меняются только в main. Worker публикуется для native event callback.
        private var serial = 0L
        private var pending: Request? = null
        private var owner: Mp3ListenerService? = null
        @Volatile private var running: Worker? = null

        private fun preferences(context: Context) = context.getSharedPreferences(CHANNEL, MODE_PRIVATE)

        fun open(context: Context, source: Source) {
            val previous = _view.value?.takeIf { it.active }
            if (previous != null && previous.source.key == source.key) { show(previous.id); return }
            val request = Request(++serial, source)
            val prefs = preferences(context)
            val view = View(request.id, source, volume = prefs.getInt("volume", 70).coerceIn(0, 100),
                advance = prefs.getInt("advance", 0).coerceIn(0, 200),
                duck = VadDuck(prefs.getInt("duck_db", VadDuck().db).coerceIn(0, VadDuck.MAX_DB),
                    prefs.getInt("duck_hold_tenths", VadDuck().holdTenths).coerceIn(0, VadDuck.MAX_HOLD_TENTHS)))
            if (!source.available() || !NativeLib.isReady() || NativeLib.isCoreStopping() || CallController.blocksMedia()) {
                LogManager.addLog("WARN", "MP3 listener", "Join rejected group=${source.group.take(12)} peer=${source.peer.take(12)}")
                if (previous != null) Toast.makeText(context, R.string.mp3_listen_unavailable, Toast.LENGTH_SHORT).show()
                else { _view.value = view.copy(status = R.string.mp3_listen_unavailable, active = false); show(request.id) }
                return
            }
            val previousPending = pending
            _view.value = view; show(request.id)
            pending = request
            try {
                ContextCompat.startForegroundService(context, Intent(context, Mp3ListenerService::class.java)
                    .setAction(ACTION_START).putExtra(OPEN_EXTRA, request.id))
            } catch (e: Exception) {
                LogManager.addLog("ERROR", "MP3 listener", "Cannot start foreground service id=${request.id}: $e")
                pending = previousPending
                if (previous != null) {
                    _view.value = previous; show(previous.id)
                    Toast.makeText(context, R.string.mp3_listen_error, Toast.LENGTH_SHORT).show()
                } else _view.value = view.copy(status = R.string.mp3_listen_error, active = false)
            }
        }

        fun show(id: Long) { _view.value?.takeIf { it.id == id }?.let { showGroup(it.source.group) } }
        fun showGroup(group: String) { _window.value = group }
        fun hide(group: String) { if (_window.value == group) _window.value = null }
        fun meterVisible(group: String, visible: Boolean) {
            if (visible) meterGroup = group else if (meterGroup == group) meterGroup = null
        }

        fun volume(id: Long, value: Int) {
            val view = _view.value?.takeIf { it.id == id && it.active } ?: return
            val volume = value.coerceIn(0, 100)
            _view.value = view.copy(volume = volume)
            running?.takeIf { it.request.id == id }?.volume?.set(volume)
        }

        fun saveVolume(context: Context, id: Long) {
            _view.value?.takeIf { it.id == id }?.let { preferences(context).edit().putInt("volume", it.volume).apply() }
        }

        fun vadDuck(context: Context, id: Long, settings: VadDuck) {
            val view = _view.value?.takeIf { it.id == id && it.active } ?: return
            _view.value = view.copy(duck = settings)
            running?.takeIf { it.request.id == id }?.duck?.set(settings)
            preferences(context).edit().putInt("duck_db", settings.db).putInt("duck_hold_tenths", settings.holdTenths).apply()
        }

        fun advance(context: Context, id: Long, value: Int) {
            val view = _view.value?.takeIf { it.id == id && it.active } ?: return
            val advance = value.coerceIn(0, 200)
            _view.value = view.copy(advance = advance)
            running?.takeIf { it.request.id == id }?.advance?.set(advance)
            preferences(context).edit().putInt("advance", advance).apply()
        }

        fun selectOutput(id: Long, deviceId: Int?) {
            running?.takeIf { it.request.id == id && _view.value?.active == true && _view.value?.id == id }?.devices?.select(deviceId)
        }

        fun disconnect(id: Long) {
            if (_view.value?.id == id) stop(Stop.User)
        }

        fun onPacket(packet: ByteArray) { running?.offer(packet) }

        fun coreStopped() { stop(Stop.Core) }

        suspend fun stopForCore() = stopAndWait(Stop.Core)
        suspend fun stopForCall() = stopAndWait(Stop.Call)

        private suspend fun stopAndWait(reason: Stop) = withContext(Dispatchers.Main.immediate) {
            val worker = running
            stop(reason)
            worker?.released?.await()
        }

        private fun stop(reason: Stop) {
            pending = null
            val worker = running
            val state = _view.value
            if (state?.active == true && worker?.request?.id != state.id) _view.value = state.copy(status = reason.text, active = false)
            worker?.stop(reason)
        }
    }

    private var foreground = false
    private var requestedId = 0L
    private var wake: PowerManager.WakeLock? = null
    private var lastNotification: Pair<Int, String>? = null

    override fun onCreate() {
        super.onCreate()
        owner = this
        getSystemService(NotificationManager::class.java).createNotificationChannel(
            NotificationChannel(CHANNEL, AppLanguage.text(R.string.mp3_listen_title), NotificationManager.IMPORTANCE_LOW))
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val id = intent?.getLongExtra(OPEN_EXTRA, 0) ?: 0
        when (intent?.action) {
            ACTION_START -> {
                val state = _view.value?.takeIf { it.id == id && it.active }
                if (state != null && pending?.id == id) try {
                    ServiceCompat.startForeground(this, NOTIFICATION, notification(state), ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK)
                    foreground = true; requestedId = id; lastNotification = state.status to state.title
                    running?.takeIf { it.request.id != id }?.stop(Stop.User)
                } catch (e: Exception) {
                    LogManager.addLog("ERROR", "MP3 listener", "Foreground start failed id=$id: $e")
                    pending = null
                    _view.value = state.copy(status = R.string.mp3_listen_error, active = false)
                    running?.stop(Stop.Error)
                }
            }
            ACTION_STOP -> disconnect(id)
        }
        reconcile()
        return START_NOT_STICKY
    }

    /** Не открывать следующий AudioTrack до полного освобождения предыдущего, в том числе при смене сервера. */
    private fun reconcile() {
        if (owner !== this || running != null) return
        val request = pending
        val view = _view.value
        if (request != null && request.id != requestedId) return // Ждём доставку startForegroundService.
        pending = null
        if (foreground && request != null && view?.id == request.id && view.active) try {
            check(NativeLib.isReady() && !NativeLib.isCoreStopping() && !CallController.blocksMedia()) {
                "MP3 core or audio unavailable"
            }
            if (wake == null) wake = getSystemService(PowerManager::class.java)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "utun:mp3Listener").apply { setReferenceCounted(false); acquire() }
            CoreActivity.mp3(true)
            // С момента нажатия до запуска сервиса сессия могла смениться. Выбор устройства остаётся прежним.
            val fresh = Mp3Remote.sources.value[request.source.key]?.takeIf { it.available(SystemClock.elapsedRealtime()) }
            val source = if (fresh == null) request.source else request.source.copy(session = fresh.session)
            val worker = Worker(this, request.copy(source = source), view.copy(source = source))
            running = worker; worker.start()
            return
        } catch (e: Exception) {
            LogManager.addLog("ERROR", "MP3 listener", "Session start failed id=${request.id}: $e")
            running = null
            _view.value = view.copy(status = R.string.mp3_listen_error, active = false)
        }
        endForeground()
        stopSelf()
    }

    private fun endForeground() {
        try { CoreActivity.mp3(false) }
        catch (e: Exception) { LogManager.addLog("ERROR", "MP3 listener", "Core activity release failed: $e") }
        try { wake?.let { if (it.isHeld) it.release() } }
        catch (e: Exception) { LogManager.addLog("ERROR", "MP3 listener", "Wake lock release failed: $e") }
        wake = null
        if (foreground) stopForeground(STOP_FOREGROUND_REMOVE)
        foreground = false
    }

    override fun onDestroy() {
        if (owner === this) {
            owner = null
            if (pending?.id == requestedId) pending = null
            running?.stop(Stop.Destroyed)
            endForeground()
        }
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun notification(view: View): Notification {
        val flags = PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        val open = PendingIntent.getActivity(this, NOTIFICATION, Intent(this, MainActivity::class.java)
            .addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP).putExtra(OPEN_EXTRA, view.id), flags)
        val stop = PendingIntent.getService(this, NOTIFICATION, Intent(this, Mp3ListenerService::class.java)
            .setAction(ACTION_STOP).putExtra(OPEN_EXTRA, view.id), flags)
        return NotificationCompat.Builder(this, CHANNEL).setSmallIcon(android.R.drawable.ic_media_play)
            .setContentTitle(view.title.ifBlank { AppLanguage.text(R.string.mp3_listen_title) })
            .setContentText("${view.source.label} · ${AppLanguage.text(view.status)}")
            .setContentIntent(open).setOngoing(true).setOnlyAlertOnce(true)
            .addAction(android.R.drawable.ic_menu_close_clear_cancel, AppLanguage.text(R.string.mp3_listen_disconnect), stop).build()
    }

    private fun update(worker: Worker, update: View) {
        val current = _view.value ?: return
        if (running !== worker || current.id != worker.request.id) return
        val value = update.copy(volume = current.volume, advance = current.advance, duck = current.duck)
        if (value.status != current.status) LogManager.addLog("DEBUG", "MP3 listener",
            "Playback state id=${value.id} status=${resources.getResourceEntryName(value.status)} frame=${value.position}")
        _view.value = value
        val text = value.status to value.title
        if (foreground && text != lastNotification) try {
            getSystemService(NotificationManager::class.java).notify(NOTIFICATION, notification(value))
            lastNotification = text
        } catch (e: Exception) { LogManager.addLog("WARN", "MP3 listener", "Notification update failed: $e") }
    }

    private class Worker(private val service: Mp3ListenerService, val request: Request, initial: View) {
        val volume = AtomicInteger(initial.volume)
        val advance = AtomicInteger(initial.advance)
        val duck = AtomicReference(initial.duck)
        val released = CompletableDeferred<Unit>()
        private var latest = initial
        private val stopRequest = AtomicReference<Stop?>(null)
        private val events = LinkedBlockingQueue<ByteArray>(256)
        private val overflow = AtomicBoolean()
        private val group = MemberFilesProtocol.addressBytes(request.source.group)
        private val peer = MemberFilesProtocol.addressBytes(request.source.peer)
        private val manager = service.getSystemService(AudioManager::class.java)
        val devices = Mp3OutputDevices(manager, main)
        private val focus = AtomicInteger(AudioManager.AUDIOFOCUS_NONE)
        @Volatile private var focusRequest: AudioFocusRequest? = null

        fun start() = Thread(::run, "MP3 listener").start()

        fun stop(reason: Stop) {
            stopRequest.updateAndGet { previous -> if (previous == null || !reason.fade && previous.fade) reason else previous }
        }

        fun offer(packet: ByteArray) {
            if (stopRequest.get() != null || packet.size !in 74..1673) return
            for (i in group.indices) if (packet[i + 1] != group[i] || packet[i + 33] != peer[i]) return
            if (!events.offer(packet) && overflow.compareAndSet(false, true))
                LogManager.addLog("WARN", "MP3 listener", "Receiver queue full id=${request.id}; waiting for block retransmit")
        }

        private fun requestFocus() {
            lateinit var request: AudioFocusRequest
            request = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN).setAudioAttributes(Mp3ListenerOutput.attributes)
                .setWillPauseWhenDucked(true).setOnAudioFocusChangeListener({ change ->
                    if (focusRequest === request) focus.set(change)
                }, main).build()
            focusRequest = request
            focus.set(AudioManager.AUDIOFOCUS_GAIN)
            check(manager.requestAudioFocus(request) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED) { "MP3 audio focus denied" }
        }

        private fun abandonFocus() {
            val request = focusRequest ?: return
            focusRequest = null; focus.set(AudioManager.AUDIOFOCUS_NONE)
            if (manager.abandonAudioFocusRequest(request) != AudioManager.AUDIOFOCUS_REQUEST_GRANTED)
                LogManager.addLog("WARN", "MP3 listener", "Audio focus release not confirmed id=${this.request.id}")
        }

        private fun run() {
            var handle = 0L
            var output: Mp3ListenerOutput? = null
            var reason = Stop.Error
            try {
                android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO)
                devices.start()
                handle = Mp3ListenerNative.open(group, peer, request.source.session.toULong(16).toLong())
                check(handle != 0L) { "MP3 listener native open failed" }
                val state = LongArray(5)
                var lastUi = 0L
                var lastMeterUs = 0L
                var lastVolume = -1
                var lastDuck: VadDuck? = null
                var lastOutputRecoveryMs = -10_000L
                while (true) {
                    val stop = stopRequest.get()
                    if (stop != null) { reason = stop; break }
                    if (CallController.blocksMedia()) { reason = Stop.Call; break }
                    if (NativeLib.isCoreStopping() || !NativeLib.isReady()) { reason = Stop.Core; break }
                    var event = events.poll(if (output != null) 4 else 20, TimeUnit.MILLISECONDS)
                    repeat(8) {
                        val packet = event ?: return@repeat
                        check(Mp3ListenerNative.receive(handle, packet)) { "MP3 receive failed" }
                        event = if (it < 7) events.poll() else null
                    }
                    if (events.remainingCapacity() > 128) overflow.set(false)
                    check(Mp3ListenerNative.tick(handle)) { "MP3 tick failed" }
                    val volume = volume.get()
                    if (volume != lastVolume) { Mp3ListenerNative.volume(handle, volume); lastVolume = volume }
                    val duck = duck.get()
                    if (duck != lastDuck) { Mp3ListenerNative.vadDuck(handle, duck.db, duck.holdTenths * 100); lastDuck = duck }
                    val need = Mp3ListenerNative.needsOutput(handle)
                    if (need && focusRequest == null) requestFocus()
                    val audioFocus = focus.get()
                    if (audioFocus == AudioManager.AUDIOFOCUS_LOSS) { reason = Stop.Focus; break }
                    val showMeter = meterGroup == request.source.group && _window.value == meterGroup && _view.value?.id == request.id
                    val routes = devices.snapshot(output?.route?.id)
                    if (need && audioFocus == AudioManager.AUDIOFOCUS_GAIN && output == null) output = Mp3ListenerOutput.open(routes)
                    try {
                        if (output != null) {
                            if (audioFocus != AudioManager.AUDIOFOCUS_GAIN) {
                                output.close(); output = null; Mp3ListenerNative.reprime(handle)
                            } else if (output.step(handle, need, advance.get(), routes, showMeter) && !need) {
                                output.close(); output = null; abandonFocus()
                            }
                        } else if (!need) abandonFocus()
                    } catch (e: Mp3OutputLost) {
                        val now = SystemClock.elapsedRealtime()
                        if (now - lastOutputRecoveryMs < 2_000) throw e
                        lastOutputRecoveryMs = now
                        LogManager.addLog("WARN", "MP3 listener", "Reopening output without restarting network session: ${e.message}")
                        output?.close(); output = null; Mp3ListenerNative.reprime(handle)
                    }
                    val nowUs = SystemClock.elapsedRealtimeNanos() / 1000
                    if (showMeter && nowUs - lastMeterUs >= 33_000) {
                        lastMeterUs = nowUs
                        _meter.value = Meter(request.id, output?.levels(nowUs) ?: Mp3LevelMeter.silent)
                    } else if (!showMeter && lastMeterUs != 0L) {
                        lastMeterUs = 0
                        _meter.value = null
                    }
                    val now = nowUs / 1000
                    val actual = output?.route
                    val routing = output?.routing
                    val outputs = Outputs(routes.devices, routes.selectedId, actual, output != null && (actual == null || routing?.waiting == true),
                        routing?.fallback == true && actual?.id != routes.target.id)
                    if (now - lastUi >= 250 || outputs != latest.outputs) {
                        lastUi = now
                        val title = checkNotNull(Mp3ListenerNative.snapshot(handle, state)).decodeToString()
                        val status = when {
                            state[0] == 5L -> R.string.mp3_listen_reconnecting
                            need && audioFocus != AudioManager.AUDIOFOCUS_GAIN -> R.string.mp3_listen_focus_wait
                            state[0] == 1L -> R.string.mp3_listen_buffering
                            state[0] == 2L -> R.string.mp3_listen_playing
                            state[0] == 3L -> R.string.mp3_listen_paused
                            else -> R.string.mp3_listen_connecting
                        }
                        val source = latest.source.copy(session = state[4].toULong().toString(16))
                        val value = latest.copy(source = source, status = status, title = title, position = state[1], duration = state[2], outputs = outputs)
                        latest = value
                        main.post { service.update(this, value) }
                    }
                }
                Mp3ListenerNative.stop(handle)
                val until = SystemClock.elapsedRealtime() + 400
                if (reason.fade && output != null) while (SystemClock.elapsedRealtime() < until && stopRequest.get()?.fade != false) {
                    val need = Mp3ListenerNative.needsOutput(handle)
                    if (output.step(handle, need, advance.get(), devices.snapshot(output.route?.id)) && !need) break
                    Thread.sleep(4)
                }
            } catch (e: Exception) {
                reason = Stop.Error
                LogManager.addLog("ERROR", "MP3 listener", "Session failed id=${request.id}: $e")
            } finally {
                if (_meter.value?.id == request.id) _meter.value = null
                if (handle != 0L) Mp3ListenerNative.stop(handle)
                try { output?.close() }
                catch (e: Exception) { LogManager.addLog("ERROR", "MP3 listener", "Audio cleanup failed id=${request.id}: $e") }
                try { abandonFocus() }
                catch (e: Exception) { LogManager.addLog("ERROR", "MP3 listener", "Focus cleanup failed id=${request.id}: $e") }
                if (handle != 0L) Mp3ListenerNative.destroy(handle)
                try { devices.close() }
                catch (e: Exception) { LogManager.addLog("ERROR", "MP3 listener", "Audio device monitoring cleanup failed id=${request.id}: $e") }
                LogManager.addLog("INFO", "MP3 listener", "Session ended id=${request.id} reason=${reason.name}")
                val status = reason.text
                main.post {
                    if (running === this) running = null
                    val view = _view.value
                    if (view?.id == request.id) _view.value = view.copy(status = status, active = false, outputs = Outputs())
                    try { owner?.reconcile() } finally { released.complete(Unit) }
                }
            }
        }
    }
}

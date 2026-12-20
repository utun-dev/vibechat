package com.utun.chat.data

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.media.MediaMetadata
import android.media.VolumeProvider
import android.media.session.MediaSession
import android.media.session.PlaybackState
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import com.utun.chat.MainActivity
import com.utun.chat.R
import com.utun.chat.headless.HeadlessService
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.launch
import java.util.UUID

/** Main thread. Открытый диалог владеет опросом и MediaSession, даже когда Activity не видна. */
internal object Mp3RemoteMediaSession {
    private const val LOG = "MP3 remote"
    private const val CHANNEL = "mp3_remote"
    private const val NOTIFICATION = 1008
    private const val TOKEN = "mp3_remote_token"
    private val main = Handler(Looper.getMainLooper())
    private var current: Attachment? = null

    fun open(context: Context, key: Mp3Remote.SourceKey, session: String, label: String): Attachment {
        current?.close("target replaced")
        return Attachment(context.applicationContext, key, session, label).also { current = it; it.start() }
    }

    fun coreStopped() { current?.close("core stopped") }

    fun notificationAction(intent: Intent) {
        val op = intent.action ?: return
        val token = intent.getStringExtra(TOKEN) ?: return
        current?.dispatch(token, op)
    }

    internal class Attachment(
        private val context: Context, private val key: Mp3Remote.SourceKey, private val session: String, private val label: String,
    ) {
        private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        private val manager = context.getSystemService(NotificationManager::class.java)
        private val openedAt = SystemClock.elapsedRealtime()
        private var lastReply = openedAt
        private var leased = false
        private var wake: PowerManager.WakeLock? = null
        private var published: Published? = null
        private var mediaFailed = false
        private var visible = true
        private val target = "peer=${key.peer.take(12)} session=$session"

        fun start() {
            LogManager.addLog("INFO", LOG, "System remote attached $target")
            scope.launch {
                combine(Mp3Remote.players, Mp3Remote.sources) { _, _ -> Unit }.collect { reconcile() }
            }
            scope.launch {
                while (current === this@Attachment) {
                    if (!reconcile()) break
                    val player = freshPlayer(SystemClock.elapsedRealtime())
                    val loadingPage = visible && player != null && player.tracks.size < player.count
                    val first = when {
                        !visible -> Mp3Remote.STATE_ONLY
                        player == null -> 0
                        loadingPage -> player.firstMissing()
                        else -> Mp3Remote.STATE_ONLY
                    }
                    platform("request state") { Mp3Remote.refresh(key.peer, session, first) }
                    delay(if (!visible) 1_000 else if (loadingPage) 150 else 500)
                }
            }
        }

        fun setVisible(value: Boolean) { visible = value }

        fun close(reason: String = "dialog closed") {
            if (current !== this) return
            current = null
            scope.cancel()
            releaseMedia(reason)
            setLease(false)
            LogManager.addLog("INFO", LOG, "System remote detached $target reason=$reason")
        }

        private fun coreReady() = HeadlessService.isActive() && NativeLib.isReady() && !NativeLib.isCoreStopping()

        private fun sourceChanged(now: Long) =
            Mp3Remote.sources.value[key]?.let { it.available(now) && it.session != session } == true

        private fun freshPlayer(now: Long) = Mp3Remote.players.value[key.peer]?.takeIf {
            it.session == session && it.snapshotAt >= openedAt && it.available(now)
        }

        private fun reconcile(): Boolean {
            if (current !== this) return false
            val now = SystemClock.elapsedRealtime()
            if (sourceChanged(now)) { close("desktop session changed"); return false }
            if (!coreReady()) { close("core unavailable"); return false }
            val player = freshPlayer(now)
            if (player != null) lastReply = player.snapshotAt
            val timedOut = now - lastReply >= Mp3Remote.TTL
            if (player == null || player.count == 0) {
                releaseMedia(if (timedOut) "snapshot expired" else if (player == null) "no matching snapshot" else "playlist empty")
                mediaFailed = false
            }
            setLease(!timedOut)
            if (player != null && player.count > 0 && !mediaFailed) try {
                val media = published ?: Published(player.volume).also { published = it }
                media.update(Mp3RemoteMediaState(player))
            } catch (e: Exception) {
                mediaFailed = true
                LogManager.addLog("ERROR", LOG, "MediaSession update failed $target: $e")
                releaseMedia("platform error")
            }
            return true
        }

        private fun setLease(value: Boolean) {
            if (leased == value) return
            leased = value
            platform("core activity=$value") { CoreActivity.mp3Remote(value) }
            if (value) platform("wake lock acquire") {
                wake = context.getSystemService(PowerManager::class.java).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "utun:mp3Remote")
                    .apply { setReferenceCounted(false); acquire() }
            } else {
                platform("wake lock release") { wake?.let { if (it.isHeld) it.release() } }
                wake = null
            }
            LogManager.addLog("DEBUG", LOG, "Remote activity=$value $target")
        }

        private fun releaseMedia(reason: String) {
            val media = published ?: return
            published = null
            platform("media notification cancel") { manager.cancel(NOTIFICATION) }
            platform("MediaSession release") { media.session.release() }
            LogManager.addLog("INFO", LOG, "MediaSession released $target reason=$reason")
        }

        private inline fun platform(operation: String, block: () -> Unit) {
            try { block() }
            catch (e: Exception) { LogManager.addLog("ERROR", LOG, "$operation failed $target: $e") }
        }

        fun dispatch(token: String, op: String, value: Long = 0) {
            val now = SystemClock.elapsedRealtime()
            val player = if (current === this && coreReady() && !sourceChanged(now)) freshPlayer(now) else null
            val command = player?.let { Mp3RemoteMediaState(it).command(published?.token, token, op, value) }
            if (command == null) {
                LogManager.addLog("WARN", LOG, "System command ignored op=$op $target: stale session or unavailable action")
                return
            }
            platform("system command $op") {
                val result = Mp3Remote.command(key.peer, session, command.op, command.id, command.value, Mp3Remote.STATE_ONLY)
                LogManager.addLog(if (result == Mp3Remote.SendResult.Queued) "DEBUG" else "WARN", LOG,
                    "System command op=$op $target track=${command.id} value=${command.value} queue=$result")
            }
        }

        private inner class Published(initialVolume: Int) {
            val token = UUID.randomUUID().toString()
            private val volume = object : VolumeProvider(VolumeProvider.VOLUME_CONTROL_ABSOLUTE, 100, initialVolume) {
                override fun onSetVolumeTo(value: Int) { main.post { dispatch(token, "volume", value.toLong()) } }
                override fun onAdjustVolume(direction: Int) {
                    if (direction != 0) main.post { dispatch(token, "adjustVolume", direction.toLong()) }
                }
            }
            private val open = PendingIntent.getActivity(context, NOTIFICATION, Intent(context, MainActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP), PendingIntent.FLAG_IMMUTABLE)
            private var lastMetadata: Triple<String, String, Long>? = null
            private var lastNotification: Triple<String, Boolean, Boolean>? = null
            private var lastPlayer: Mp3Remote.Player? = null
            val session = MediaSession(context, "VibeChat MP3 remote")

            fun update(state: Mp3RemoteMediaState) {
                val player = state.player
                if (player === lastPlayer) return
                val title = player.activeTitle.ifBlank { AppLanguage.text(R.string.mp3_remote_idle) }
                val paused = player.paused || !state.hasTrack
                val playback = when {
                    !state.hasTrack -> PlaybackState.STATE_STOPPED
                    player.paused -> PlaybackState.STATE_PAUSED
                    player.playing -> PlaybackState.STATE_PLAYING
                    else -> PlaybackState.STATE_BUFFERING
                }
                var actions = PlaybackState.ACTION_PLAY or PlaybackState.ACTION_PLAY_PAUSE
                if (state.hasTrack) actions = actions or PlaybackState.ACTION_PAUSE
                if (state.canNext) actions = actions or PlaybackState.ACTION_SKIP_TO_NEXT
                if (state.canSeek) actions = actions or PlaybackState.ACTION_SEEK_TO
                val metadata = Triple(player.active, title, state.durationMs)
                if (metadata != lastMetadata) {
                    session.setMetadata(MediaMetadata.Builder().putString(MediaMetadata.METADATA_KEY_MEDIA_ID, player.active)
                        .putString(MediaMetadata.METADATA_KEY_TITLE, title).putString(MediaMetadata.METADATA_KEY_ARTIST, label)
                        .putLong(MediaMetadata.METADATA_KEY_DURATION, state.durationMs).build())
                    lastMetadata = metadata
                }
                session.setPlaybackState(PlaybackState.Builder().setActions(actions)
                    .setState(playback, state.positionMs, if (player.playing) 1f else 0f, player.snapshotAt).build())
                if (volume.currentVolume != player.volume) volume.setCurrentVolume(player.volume)
                if (!session.isActive) {
                    session.setCallback(object : MediaSession.Callback() {
                        override fun onPlay() = dispatch(token, "play")
                        override fun onPause() = dispatch(token, "pause")
                        override fun onSkipToNext() = dispatch(token, "next")
                        override fun onSeekTo(pos: Long) = dispatch(token, "seek", pos)
                    }, main)
                    session.setPlaybackToRemote(volume)
                    session.setSessionActivity(open)
                    session.isActive = true
                    LogManager.addLog("INFO", LOG, "MediaSession published $target")
                }
                val notification = Triple(title, paused, state.canNext)
                if (notification != lastNotification) {
                    val channel = NotificationChannel(CHANNEL, AppLanguage.text(R.string.mp3_remote_title), NotificationManager.IMPORTANCE_LOW)
                    manager.createNotificationChannel(channel)
                    manager.notify(NOTIFICATION, notification(title, paused, state.canNext))
                    lastNotification = notification
                }
                lastPlayer = player
            }

            private fun notification(title: String, paused: Boolean, next: Boolean): Notification {
                val style = Notification.MediaStyle().setMediaSession(session.sessionToken)
                val builder = Notification.Builder(context, CHANNEL).setStyle(style).setOngoing(true).setOnlyAlertOnce(true)
                    .setSmallIcon(android.R.drawable.ic_media_play).setContentTitle(title).setContentText(label)
                    .setContentIntent(open).setVisibility(Notification.VISIBILITY_PUBLIC).setColorized(false)
                builder.addAction(action(if (paused) "play" else "pause",
                    if (paused) android.R.drawable.ic_media_play else android.R.drawable.ic_media_pause,
                    if (paused) R.string.mp3_remote_play else R.string.mp3_remote_pause))
                if (next) builder.addAction(action("next", android.R.drawable.ic_media_next, R.string.mp3_remote_next))
                if (next) style.setShowActionsInCompactView(0, 1) else style.setShowActionsInCompactView(0)
                return builder.build()
            }

            private fun action(op: String, icon: Int, title: Int): Notification.Action {
                val intent = Intent(context, Mp3RemoteMediaActionReceiver::class.java).setAction(op)
                    .setData(Uri.fromParts("utun-mp3-remote", token, null)).putExtra(TOKEN, token)
                val pending = PendingIntent.getBroadcast(context, 0, intent, PendingIntent.FLAG_IMMUTABLE)
                return Notification.Action.Builder(android.graphics.drawable.Icon.createWithResource(context, icon),
                    AppLanguage.text(title), pending).build()
            }
        }
    }
}

/** Кнопки MediaStyle на старых версиях Android. Не запускает ядро и не восстанавливает закрытый пульт. */
class Mp3RemoteMediaActionReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) = Mp3RemoteMediaSession.notificationAction(intent)
}

package com.utun.chat.ui.screens

import android.os.SystemClock
import android.view.WindowManager
import androidx.compose.foundation.layout.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.*
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.compose.ui.window.DialogWindowProvider
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.repeatOnLifecycle
import com.utun.chat.R
import com.utun.chat.data.ChatMember
import com.utun.chat.data.MemberDeviceType
import com.utun.chat.data.VideoRemote
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest

/** Только устройства текущего канала. Неизвестный тип допустим до получения NODEINFO. */
@Composable
internal fun GroupVideoRemoteButton(group: String, members: List<ChatMember>) {
    val lifecycle = LocalLifecycleOwner.current.lifecycle
    val devices = remember(group, members) {
        val own = members.firstOrNull { it.isSelf && !it.isDeleted }?.devgroup.orEmpty()
        members.filter { own.isNotEmpty() && it.devgroup == own && !it.isSelf && !it.isDeleted && it.deviceType != MemberDeviceType.PHONE }
    }
    val peers = devices.map { it.ed25519 }
    val sources by VideoRemote.available.collectAsState()
    var now by remember { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    var selected by rememberSaveable(group) { mutableStateOf<String?>(null) }
    var choose by remember(group) { mutableStateOf(false) }
    LaunchedEffect(lifecycle, group, peers) {
        if (peers.isEmpty()) return@LaunchedEffect
        lifecycle.repeatOnLifecycle(Lifecycle.State.STARTED) {
            var next = 0L
            while (true) {
                now = SystemClock.elapsedRealtime()
                if (now >= next) {
                    peers.forEach { VideoRemote.probe(VideoRemote.Target(group, it)) }
                    next = now + 5000
                }
                delay(500)
            }
        }
    }
    val active = devices.filter { device ->
        sources[VideoRemote.Target(group, device.ed25519)]?.let { now - it.seen < VideoRemote.TTL } == true
    }
    fun label(device: ChatMember): String = if (device.name.isNotBlank() && devices.count { it.name == device.name } == 1) device.name
        else "${device.name} · ${device.ed25519.take(8)}"
    if (active.isNotEmpty()) Box {
        IconButton(onClick = { if (active.size == 1) selected = active.single().ed25519 else choose = true }) {
            RemoteIcon("V", stringResource(R.string.vr_title), tint = Mp3PanelSkin.Signal)
        }
        DropdownMenu(choose, { choose = false }) {
            active.forEach { device ->
                DropdownMenuItem(text = { Text(label(device)) }, onClick = { choose = false; selected = device.ed25519 })
            }
        }
    }
    val device = devices.firstOrNull { it.ed25519 == selected }
    if (device == null) {
        LaunchedEffect(selected, peers) { selected = null }
        return
    }
    val target = VideoRemote.Target(group, device.ed25519)
    val player by VideoRemote.state.collectAsState()
    LaunchedEffect(target, lifecycle) {
        lifecycle.repeatOnLifecycle(Lifecycle.State.STARTED) {
            VideoRemote.attach(target) { selected = null }
            try {
                var last = SystemClock.elapsedRealtime()
                while (true) {
                    val p = VideoRemote.state.value
                    if (p != null) last = p.seen
                    if (SystemClock.elapsedRealtime() - last >= VideoRemote.TTL) {
                        selected = null
                        break
                    }
                    VideoRemote.refresh(target)
                    delay(when {
                        p == null || p.marks.size < p.count -> 120L
                        p.coast != null -> 100L
                        p.playing -> 200L
                        else -> 500L
                    })
                }
            } finally { VideoRemote.attach(null) }
        }
    }
    val close = { selected = null }
    Dialog(onDismissRequest = close, properties = DialogProperties(decorFitsSystemWindows = false, dismissOnClickOutside = false)) {
        val window = (LocalView.current.parent as DialogWindowProvider).window
        val awake = WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
        var touched by remember { mutableLongStateOf(SystemClock.elapsedRealtime()) }
        DisposableEffect(window) {
            // В Compose 1.6 usePlatformDefaultWidth=false даёт высоту дисплея вместе с системными панелями.
            window.setLayout(WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT)
            onDispose { window.clearFlags(awake) }
        }
        LaunchedEffect(window) {
            snapshotFlow { touched }.collectLatest {
                window.addFlags(awake)
                delay(600_000)
                window.clearFlags(awake)
            }
        }
        Surface(Modifier.fillMaxSize().pointerInput(Unit) {
            awaitPointerEventScope {
                while (true) {
                    val event = awaitPointerEvent(PointerEventPass.Initial)
                    if (event.type == PointerEventType.Press || SystemClock.elapsedRealtime() - touched > 1000)
                        touched = SystemClock.elapsedRealtime()
                }
            }
        }, color = Mp3PanelSkin.Case, contentColor = Mp3PanelSkin.Text) {
            val state = player?.takeIf { now - it.seen < 2000 }
            key(state?.session) { VideoRemoteScreen(state, label(device), close) }
        }
    }
}

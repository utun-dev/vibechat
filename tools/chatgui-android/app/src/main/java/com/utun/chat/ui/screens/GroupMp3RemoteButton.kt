package com.utun.chat.ui.screens

import android.os.SystemClock
import androidx.compose.foundation.layout.Box
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.IconButton
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.res.stringResource
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import com.utun.chat.R
import com.utun.chat.data.ChatMember
import com.utun.chat.data.LogManager
import com.utun.chat.data.Mp3Remote
import com.utun.chat.data.Mp3RemoteMediaSession
import kotlinx.coroutines.delay

private data class RemoteTarget(val peer: String, val session: String, val label: String)

/** Серверы только этой группы и только из подтверждённого списка собственных устройств. */
@Composable
internal fun GroupMp3RemoteButton(group: String, members: List<ChatMember>) {
    val sources by Mp3Remote.sources.collectAsState()
    val players by Mp3Remote.players.collectAsState()
    var now by remember(group) { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    val devices = remember(group, members) {
        val own = members.firstOrNull { it.isSelf && !it.isDeleted }?.devgroup.orEmpty()
        if (own.isEmpty()) emptyList() else members.filter { it.devgroup == own && !it.isSelf && !it.isDeleted }
    }
    // Используем monotonic прямо после нового объявления, а таймер нужен только для истечения срока.
    LaunchedEffect(group, sources.isNotEmpty()) {
        while (sources.isNotEmpty()) { now = SystemClock.elapsedRealtime(); delay(1_000) }
    }
    val candidates = devices.mapNotNull { device ->
        val source = sources[Mp3Remote.SourceKey(group, device.ed25519)]?.takeIf { it.available(now) }
        source?.let { device to it.session }
    }
    var choose by remember(group) { mutableStateOf(false) }
    var target by remember(group) { mutableStateOf<RemoteTarget?>(null) }
    LaunchedEffect(group, candidates.map { it.first.ed25519 }) {
        if (candidates.isEmpty()) choose = false
        LogManager.addLog("DEBUG", "MP3 remote", "Group header group=$group sources=${candidates.size}")
    }
    fun open(device: ChatMember, session: String) {
        choose = false; target = RemoteTarget(device.ed25519, session, device.name.ifBlank { device.ed25519.take(8) })
        LogManager.addLog("INFO", "MP3 remote", "Opened from group header group=$group peer=${device.ed25519.take(12)}")
    }
    if (candidates.isNotEmpty()) Box {
        IconButton(onClick = {
            if (candidates.size == 1) candidates.single().let { (device, session) -> open(device, session) }
            else choose = true
        }) {
            RemoteIcon("A", stringResource(R.string.mp3_remote_title), tint = Color(0xFF4CAF50))
        }
        DropdownMenu(expanded = choose, onDismissRequest = { choose = false }) {
            for ((device, session) in candidates) {
                val label = if (candidates.count { it.first.name == device.name } == 1 && device.name.isNotBlank()) device.name
                    else "${device.name} · ${device.ed25519.take(8)}"
                DropdownMenuItem(text = { Text(label) }, onClick = { open(device, session) })
            }
        }
    }
    target?.let { selected ->
        if (devices.none { it.ed25519 == selected.peer }) {
            LaunchedEffect(selected) {
                LogManager.addLog("WARN", "MP3 remote", "Selected device no longer belongs to devgroup peer=${selected.peer.take(12)}")
                target = null
            }
        } else {
            val context = LocalContext.current
            val lifecycle = LocalLifecycleOwner.current.lifecycle
            DisposableEffect(group, selected, lifecycle) {
                val connection = Mp3RemoteMediaSession.open(context, Mp3Remote.SourceKey(group, selected.peer), selected.session, selected.label)
                val observer = LifecycleEventObserver { _, _ ->
                    connection.setVisible(lifecycle.currentState.isAtLeast(Lifecycle.State.STARTED))
                }
                lifecycle.addObserver(observer)
                onDispose { lifecycle.removeObserver(observer); connection.close() }
            }
            Mp3RemoteDialog(selected.peer, selected.session, players[selected.peer]) { target = null }
        }
    }
}

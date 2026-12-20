package com.utun.chat.ui.screens

import android.os.SystemClock
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowDropDown
import androidx.compose.material.icons.filled.Autorenew
import androidx.compose.material.icons.filled.BluetoothAudio
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.GraphicEq
import androidx.compose.material.icons.filled.Headphones
import androidx.compose.material.icons.filled.LinkOff
import androidx.compose.material.icons.filled.Speaker
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.lifecycle.compose.LifecycleResumeEffect
import com.utun.chat.ChatApplication
import com.utun.chat.R
import com.utun.chat.data.MemberKey
import com.utun.chat.data.Mp3LevelMeter
import com.utun.chat.data.Mp3ListenerService
import com.utun.chat.data.Mp3OutputKind
import com.utun.chat.data.Mp3Remote
import com.utun.chat.data.mp3PreferredOutput
import kotlinx.coroutines.delay

/** Свежие объявления этой CHAT-группы. Право на пульт не требуется. */
@Composable
private fun mp3Sources(group: String): List<Mp3ListenerService.Source> {
    val known by Mp3Remote.sources.collectAsState()
    val members by ChatApplication.instance.members.members.collectAsState()
    var now by remember(group) { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    LaunchedEffect(group, known.isNotEmpty()) {
        while (known.isNotEmpty()) { now = SystemClock.elapsedRealtime(); delay(1000) }
    }
    return remember(group, known, members, now) {
        known.entries.mapNotNull { (key, source) ->
            if (key.group != group || !source.available(now)) return@mapNotNull null
            val member = members[MemberKey(group, key.peer)]
            if (member?.isDeleted == true) return@mapNotNull null
            val name = member?.name.orEmpty().ifBlank { key.peer.take(12) }
            Mp3ListenerService.Source(key.group, key.peer, source.session, name)
        }.sortedWith(compareBy({ it.label }, { it.peer }))
    }
}

@Composable
internal fun GroupMp3ListenerButton(group: String) {
    val context = LocalContext.current
    val sources = mp3Sources(group)
    val view by Mp3ListenerService.view.collectAsState()
    val active = view?.let { it.active && it.source.group == group } == true
    if (sources.isEmpty() && !active) return
    IconButton(onClick = {
        val single = sources.singleOrNull()
        if (!active && single != null) Mp3ListenerService.open(context, single)
        else Mp3ListenerService.showGroup(group)
    }) {
        Icon(Icons.Filled.Headphones, stringResource(R.string.mp3_listen_title), tint = if (active) MaterialTheme.colorScheme.primary
            else MaterialTheme.colorScheme.onSurface)
    }
}

private fun time(frames: Long): String {
    val seconds = frames / 48000
    val hours = seconds / 3600
    val minutes = (if (hours == 0L) seconds / 60 else seconds / 60 % 60).toString().padStart(2, '0')
    val remainder = (seconds % 60).toString().padStart(2, '0')
    return if (hours == 0L) "$minutes:$remainder" else "$hours:$minutes:$remainder"
}

/** Окно открывается из шапки группы и уведомления. Крестик не останавливает звук. */
@Composable
internal fun Mp3ListenerWindow() {
    val opened by Mp3ListenerService.window.collectAsState()
    val group = opened ?: return
    val view by Mp3ListenerService.view.collectAsState()
    val player = view?.takeIf { it.source.group == group }
    LifecycleResumeEffect(group) {
        Mp3ListenerService.meterVisible(group, true)
        onPauseOrDispose { Mp3ListenerService.meterVisible(group, false) }
    }
    val sources = mp3Sources(group)
    val choices = if (player?.active == true && sources.none { it.key == player.source.key }) sources + player.source else sources
    val context = LocalContext.current
    val outputs = player?.outputs
    val preferred = outputs?.let { mp3PreferredOutput(it.devices, it.selectedId, it.actual?.id) }
    val bluetooth = (outputs?.actual ?: preferred)?.bluetooth == true
    var draftAdvance by remember(player?.id, player?.advance, bluetooth) { mutableIntStateOf(player?.advance ?: 0) }
    val close = { Mp3ListenerService.hide(group) }
    val title = stringResource(R.string.mp3_listen_title)
    Dialog(onDismissRequest = close) {
        Surface(modifier = Modifier.fillMaxWidth(), shape = Mp3PanelShape, color = Mp3PanelSkin.Case, contentColor = Mp3PanelSkin.Text,
            border = BorderStroke(1.dp, Mp3PanelSkin.Frame)) {
            Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(7.dp)) {
                Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(7.dp), verticalAlignment = Alignment.CenterVertically) {
                    Icon(Icons.Filled.GraphicEq, null, Modifier.size(19.dp), tint = Mp3PanelSkin.Signal)
                    Text(title, Modifier.weight(1f), style = MaterialTheme.typography.titleMedium, maxLines = 2, overflow = TextOverflow.Ellipsis)
                    if (player?.active == true) Mp3PanelKey(Icons.Filled.LinkOff, stringResource(R.string.mp3_listen_disconnect),
                        { Mp3ListenerService.disconnect(player.id) }, Modifier.size(48.dp))
                    Mp3PanelKey(Icons.Filled.Close, stringResource(R.string.close), close, Modifier.size(48.dp))
                }
                Column(Modifier.fillMaxWidth().verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.spacedBy(7.dp)) {
                    Mp3SourceSelect(group, choices, player) { Mp3ListenerService.open(context, it) }
                    if (player != null) {
                        Column(Modifier.fillMaxWidth().mp3Panel().padding(horizontal = 9.dp, vertical = 7.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            if (player.title.isNotBlank()) Text(player.title, color = Mp3PanelSkin.Signal, fontFamily = FontFamily.Monospace,
                                maxLines = 2, overflow = TextOverflow.Ellipsis, style = MaterialTheme.typography.titleSmall)
                            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                                Text(stringResource(player.status), Modifier.weight(1f), color = Mp3PanelSkin.Muted,
                                    style = MaterialTheme.typography.labelMedium)
                                if (player.duration > 0) Text("${time(player.position)} / ${time(player.duration)}", color = Mp3PanelSkin.Muted,
                                    fontFamily = FontFamily.Monospace, maxLines = 1, style = MaterialTheme.typography.labelSmall)
                            }
                            if (player.active) Mp3StereoMeter(player.id)
                        }
                        if (player.active) {
                            val volumeLabel = stringResource(R.string.mp3_listen_volume, player.volume)
                            Text(volumeLabel, color = Mp3PanelSkin.Muted, style = MaterialTheme.typography.labelMedium)
                            Mp3VolumeControl(value = player.volume, description = volumeLabel, modifier = Modifier.fillMaxWidth(),
                                onMove = { Mp3ListenerService.volume(player.id, it) },
                                onCommit = { Mp3ListenerService.saveVolume(context, player.id) })
                            Mp3VadDuckControls(player) { Mp3ListenerService.vadDuck(context, player.id, it) }
                            Mp3OutputSelector(player.outputs) { Mp3ListenerService.selectOutput(player.id, it) }
                            if (bluetooth) {
                                val label = stringResource(R.string.mp3_listen_advance, draftAdvance)
                                Column(Modifier.fillMaxWidth().mp3Panel().padding(start = 9.dp, top = 7.dp, end = 9.dp)) {
                                    Text(label, color = Mp3PanelSkin.Muted, style = MaterialTheme.typography.labelMedium)
                                    LiveMp3Slider(value = draftAdvance.toFloat(), maximum = 200, description = label, modifier = Modifier.fillMaxWidth(),
                                        compact = true, onMove = { draftAdvance = it },
                                        onCommit = { Mp3ListenerService.advance(context, player.id, it) })
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun Mp3VadDuckControls(player: Mp3ListenerService.View, save: (Mp3ListenerService.VadDuck) -> Unit) {
    var db by remember(player.id, player.duck.db) { mutableIntStateOf(player.duck.db) }
    var hold by remember(player.id, player.duck.holdTenths) { mutableIntStateOf(player.duck.holdTenths) }
    val depthLabel = if (db == 0) stringResource(R.string.mp3_listen_duck_off) else stringResource(R.string.mp3_listen_duck_db, db)
    val holdLabel = stringResource(R.string.mp3_listen_duck_hold, hold / 10.0)
    Column(Modifier.fillMaxWidth().mp3Panel().padding(horizontal = 9.dp, vertical = 7.dp)) {
        Text(depthLabel, color = Mp3PanelSkin.Muted, style = MaterialTheme.typography.labelMedium)
        LiveMp3Slider(value = db.toFloat(), maximum = Mp3ListenerService.VadDuck.MAX_DB, description = depthLabel,
            modifier = Modifier.fillMaxWidth(), compact = true, onMove = { db = it }, onCommit = { save(player.duck.copy(db = it)) })
        Text(holdLabel, color = Mp3PanelSkin.Muted, style = MaterialTheme.typography.labelMedium)
        LiveMp3Slider(value = hold.toFloat(), maximum = Mp3ListenerService.VadDuck.MAX_HOLD_TENTHS, description = holdLabel,
            modifier = Modifier.fillMaxWidth(), compact = true, onMove = { hold = it }, onCommit = { save(player.duck.copy(holdTenths = it)) })
    }
}

@Composable
private fun Mp3OutputSelector(outputs: Mp3ListenerService.Outputs, onSelect: (Int?) -> Unit) {
    val groups = listOf(
        Triple(Mp3OutputKind.Speaker, Icons.Filled.Speaker, R.string.media_audio_phone),
        Triple(Mp3OutputKind.Wired, Icons.Filled.Headphones, R.string.media_audio_wired),
        Triple(Mp3OutputKind.Bluetooth, Icons.Filled.BluetoothAudio, R.string.media_audio_bluetooth),
    )
    val chosen = outputs.devices.firstOrNull { it.id == outputs.selectedId }
    val automatic = outputs.selectedId == null
    val actual = outputs.actual
    Column(Modifier.fillMaxWidth().mp3Panel().padding(6.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(5.dp)) {
            Mp3PanelKey(Icons.Filled.Autorenew, stringResource(R.string.media_audio_auto), { onSelect(null) },
                Modifier.size(48.dp).semantics { selected = automatic }, accent = automatic)
            for ((kind, icon, description) in groups) {
                val options = outputs.devices.filter { it.kind == kind }
                if (options.isEmpty()) continue
                val kindSelected = chosen?.kind == kind
                var expand by remember(kind, options.size > 1) { mutableStateOf(false) }
                Box {
                    Mp3PanelKey(icon, stringResource(description), {
                        if (options.size == 1) onSelect(options.single().id) else expand = true
                    }, Modifier.size(48.dp).semantics { selected = kindSelected }, accent = actual?.kind == kind)
                    if (options.size > 1) DropdownMenu(expanded = expand, onDismissRequest = { expand = false },
                        modifier = Modifier.background(Mp3PanelSkin.Field)) {
                        for (device in options) DropdownMenuItem(text = {
                            Text(device.name, color = if (actual?.id == device.id) Mp3PanelSkin.Signal else Mp3PanelSkin.Text)
                        }, onClick = { expand = false; onSelect(device.id) })
                    }
                }
            }
        }
        val name = actual?.name ?: chosen?.name
        if (name != null) Text(name, color = Mp3PanelSkin.Muted, style = MaterialTheme.typography.labelSmall,
            maxLines = 1, overflow = TextOverflow.Ellipsis)
        if (outputs.switching || outputs.fallback) Text(
            stringResource(if (outputs.switching) R.string.media_audio_switching else R.string.mp3_listen_output_fallback),
            color = Mp3PanelSkin.Muted, style = MaterialTheme.typography.labelSmall)
    }
}

@Composable
private fun Mp3SourceSelect(group: String, choices: List<Mp3ListenerService.Source>, player: Mp3ListenerService.View?,
    onSelect: (Mp3ListenerService.Source) -> Unit) {
    var expanded by remember(group, choices.size > 1) { mutableStateOf(false) }
    fun name(source: Mp3ListenerService.Source): String =
        if (choices.count { it.label == source.label } > 1) "${source.label} · ${source.peer.take(8)}" else source.label
    val selected = player?.source?.let { source -> choices.firstOrNull { it.key == source.key } ?: source }
    val selectable = choices.singleOrNull()?.takeUnless { player?.active == true && player.source.key == it.key }
    val label = (selectable ?: selected ?: choices.singleOrNull())?.let(::name) ?: stringResource(
        if (choices.isEmpty()) R.string.mp3_listen_unavailable else R.string.mp3_listen_choose_source)
    val menu = choices.size > 1
    val panel = Modifier.fillMaxWidth()
    val labelContent: @Composable () -> Unit = {
        Row(Modifier.padding(horizontal = 9.dp, vertical = 7.dp), verticalAlignment = Alignment.CenterVertically) {
            Text(label, Modifier.weight(1f), color = Mp3PanelSkin.Text, style = MaterialTheme.typography.labelLarge,
                maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (menu) Icon(Icons.Filled.ArrowDropDown, stringResource(R.string.mp3_listen_choose_source), tint = Mp3PanelSkin.Signal)
        }
    }
    if (!menu && selectable == null) Box(panel.mp3Panel(), content = { labelContent() })
    else Box(panel) {
        Surface(onClick = { if (menu) expanded = true else selectable?.let(onSelect) }, modifier = Modifier.fillMaxWidth().heightIn(min = 40.dp),
            color = Mp3PanelSkin.Well, shape = Mp3PanelShape, border = BorderStroke(1.dp, Mp3PanelSkin.Frame)) {
            Box(contentAlignment = Alignment.CenterStart) { labelContent() }
        }
        if (menu) DropdownMenu(expanded = expanded, onDismissRequest = { expanded = false }, modifier = Modifier.background(Mp3PanelSkin.Field)) {
            for (source in choices) DropdownMenuItem(text = {
                Text(name(source), color = if (player?.active == true && player.source.key == source.key) Mp3PanelSkin.Signal else Mp3PanelSkin.Text)
            }, onClick = { expanded = false; onSelect(source) })
        }
    }
}

private val meterTicks = listOf(-48, -36, -24, -12, -6)
private val meterGrid = Color(0xFF344558)
private val meterGreen = Color(0xFF8BE2AD)
private val meterGold = Color(0xFFFFC373)
private val meterRed = Color(0xFFFF8E98)
private fun fraction(db: Float) = ((db - Mp3LevelMeter.FLOOR) / -Mp3LevelMeter.FLOOR).coerceIn(0f, 1f)

@Composable
private fun Mp3StereoMeter(session: Long) {
    val meter by Mp3ListenerService.meter.collectAsState()
    val level = meter?.takeIf { it.id == session }?.level ?: Mp3LevelMeter.silent
    Column(Modifier.fillMaxWidth()) {
        Text("dBFS", color = Mp3PanelSkin.Muted, style = MaterialTheme.typography.labelSmall)
        MeterBar("L", level.left, level.clipLeft)
        MeterBar("R", level.right, level.clipRight)
        BoxWithConstraints(Modifier.fillMaxWidth().padding(start = 16.dp).height(18.dp)) {
            val labelWidth = 28.dp
            for (db in listOf(-60) + meterTicks + 0) {
                val x = (maxWidth * fraction(db.toFloat()) - labelWidth / 2).coerceIn(0.dp, (maxWidth - labelWidth).coerceAtLeast(0.dp))
                Text(if (db < 0) "−${-db}" else "0",
                    Modifier.offset(x = x).width(labelWidth), color = Mp3PanelSkin.Muted, fontFamily = FontFamily.Monospace,
                    style = MaterialTheme.typography.labelSmall, maxLines = 1,
                    textAlign = if (db == -60) TextAlign.Start else if (db == 0) TextAlign.End else TextAlign.Center)
            }
        }
    }
}

@Composable
private fun MeterBar(channel: String, peak: Float, clip: Boolean) {
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        Text(channel, Modifier.width(16.dp), color = Mp3PanelSkin.Muted, fontFamily = FontFamily.Monospace,
            style = MaterialTheme.typography.labelSmall)
        Canvas(Modifier.weight(1f).height(6.dp)) {
            val right = size.width * fraction(peak)
            val hot = size.width * fraction(-12f)
            drawRect(meterGrid)
            if (right > 0) drawRect(meterGreen, size = Size(minOf(hot, right), size.height))
            if (right > hot) drawRect(meterGold, topLeft = Offset(hot, 0f), size = Size(right - hot, size.height))
            for (db in meterTicks) {
                val x = size.width * fraction(db.toFloat())
                drawLine(Mp3PanelSkin.Well, Offset(x, 0f), Offset(x, size.height), strokeWidth = 1.dp.toPx())
            }
            if (clip) {
                val clipWidth = 3.dp.toPx().coerceAtMost(size.width)
                drawRect(meterRed, topLeft = Offset(size.width - clipWidth, 0f), size = Size(clipWidth, size.height))
            }
        }
    }
}

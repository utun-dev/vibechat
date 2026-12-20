package com.utun.chat.ui.screens

import android.os.SystemClock
import android.view.WindowManager
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.gestures.ScrollableDefaults
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.LazyListLayoutInfo
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.DragIndicator
import androidx.compose.material.icons.filled.GraphicEq
import androidx.compose.material.icons.filled.Pause
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Repeat
import androidx.compose.material.icons.filled.RepeatOne
import androidx.compose.material.icons.filled.Shuffle
import androidx.compose.material.icons.filled.SkipNext
import androidx.compose.material.icons.filled.StopCircle
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.PointerEventType
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.CustomAccessibilityAction
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.customActions
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.compose.ui.window.DialogWindowProvider
import com.utun.chat.R
import com.utun.chat.data.LogManager
import com.utun.chat.data.Mp3Remote
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import kotlin.math.roundToInt

private const val RemoteAwakeMs = 10 * 60 * 1000L
/** Положение ползунка и звук меняются при касании и перемещении. Отпускание фиксирует финальное положение. */
@Composable
fun Mp3RemoteDialog(peer: String, session: String, reply: Mp3Remote.Player?, onClose: () -> Unit) {
    val current by rememberUpdatedState(reply)
    var now by remember { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    LaunchedEffect(peer, session) {
        while (true) {
            now = SystemClock.elapsedRealtime()
            val player = current?.takeIf { it.session == session }
            delay(if (player != null && player.tracks.size < player.count) 150 else 500)
        }
    }
    val player = reply?.takeIf { it.session == session && it.available(now) }
    val speakerStates by Mp3Remote.speakers.collectAsState()
    val speakers = speakerStates[peer]?.takeIf { it.session == session && now - it.seen < Mp3Remote.TTL }
    val latestSpeakers by rememberUpdatedState(speakers)
    val speakerKeys = remember(peer, session) { Mp3Remote.SpeakerKeys() }
    LaunchedEffect(peer, session, player != null) {
        if (player == null) return@LaunchedEffect
        while (true) {
            val state = latestSpeakers
            Mp3Remote.requestSpeakers(peer, session, state)
            delay(if (state != null && state.numbers.size < state.count) 150 else 500)
        }
    }
    val activeEntry = player?.tracks?.entries?.firstOrNull { it.value.id == player.active }
    val active = activeEntry?.value
    var seek by remember(peer, session, player?.active) { mutableStateOf<Int?>(null) }
    var seekReleasedAt by remember(peer, session, player?.active) { mutableLongStateOf(Long.MAX_VALUE) }
    var volume by remember(peer, session) { mutableStateOf<Int?>(null) }
    var volumeReleasedAt by remember(peer, session) { mutableLongStateOf(Long.MAX_VALUE) }
    var playlistCursor by remember(peer, session) { mutableStateOf<String?>(null) }
    var playlistSelection by remember(peer, session) { mutableStateOf(emptySet<String>()) }
    var pendingMode by remember(peer, session) { mutableStateOf<Pair<Mp3Remote.PlaybackMode, Long>?>(null) }
    val snackbar = remember(peer, session) { SnackbarHostState() }
    val scope = rememberCoroutineScope()
    val moveTooLarge = stringResource(R.string.mp3_remote_move_too_large)
    val moveUnavailable = stringResource(R.string.mp3_remote_move_unavailable)
    val speakerUnavailable = stringResource(R.string.mp3_remote_speaker_unavailable)
    LaunchedEffect(player?.snapshotAt) {
        val stamp = player?.snapshotAt ?: 0L
        if (stamp > seekReleasedAt) seek = null
        if (stamp > volumeReleasedAt) volume = null
        pendingMode?.let { (mode, requestedAt) -> if (stamp >= requestedAt && player?.mode == mode) pendingMode = null }
    }
    LaunchedEffect(player?.revision, player?.tracks?.size) {
        if (player != null && player.tracks.size == player.count && playlistSelection.isNotEmpty()) {
            val known = player.tracks.values.mapTo(HashSet()) { it.id }
            playlistSelection = playlistSelection.intersect(known)
        }
    }
    fun send(op: String, id: String = "", value: Int = 0) = Mp3Remote.command(peer, session, op, id, value)
    fun selectTrack(id: String) {
        if (playlistCursor == id) return
        playlistCursor = id
        LogManager.addLog("DEBUG", "MP3 remote", "Playlist cursor session=$session track=$id")
    }
    fun playTrack(id: String) {
        selectTrack(id)
        LogManager.addLog("INFO", "MP3 remote", "Playlist play requested session=$session track=$id")
        send("play", id)
    }

    val position = player?.let {
        val advance = if (it.playing && it.duration > 0) ((now - it.snapshotAt).coerceIn(0L, 750L) * 10 / it.duration).toFloat() else 0f
        (it.position + advance).coerceIn(0f, 10_000f)
    } ?: 0f

    Dialog(onDismissRequest = onClose, properties = DialogProperties(decorFitsSystemWindows = false, dismissOnClickOutside = false)) {
        val window = (LocalView.current.parent as DialogWindowProvider).window
        var lastInteraction by remember(window, peer, session) { mutableLongStateOf(SystemClock.elapsedRealtime()) }
        val keepScreenOn = WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
        DisposableEffect(window) {
            // Compose 1.6 измеряет usePlatformDefaultWidth=false по всему дисплею, включая нижнюю системную панель.
            window.setLayout(WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT)
            onDispose { window.clearFlags(keepScreenOn) }
        }
        LaunchedEffect(window, peer, session) {
            snapshotFlow { lastInteraction }.collectLatest { touchedAt ->
                if (window.attributes.flags and keepScreenOn == 0) {
                    window.addFlags(keepScreenOn)
                    LogManager.addLog("DEBUG", "MP3 remote", "Keeping screen awake session=$session timeout_ms=$RemoteAwakeMs")
                }
                delay((touchedAt + RemoteAwakeMs - SystemClock.elapsedRealtime()).coerceAtLeast(0L))
                window.clearFlags(keepScreenOn)
                LogManager.addLog("DEBUG", "MP3 remote", "Screen awake lease expired session=$session")
            }
        }
        Surface(modifier = Modifier.fillMaxSize().pointerInput(window, peer, session) {
            // Слушаем до дочерних контролов, не поглощая события ползунков и плейлиста.
            awaitPointerEventScope {
                while (true) {
                    val event = awaitPointerEvent(PointerEventPass.Initial)
                    val touchedAt = SystemClock.elapsedRealtime()
                    val touchChanged = event.changes.any { it.pressed != it.previousPressed }
                    val dragging = touchedAt - lastInteraction >= 1_000L && event.changes.any { it.pressed && it.position != it.previousPosition }
                    if (touchChanged || dragging || event.type == PointerEventType.Scroll) lastInteraction = touchedAt
                }
            }
        }.onPreviewKeyEvent { lastInteraction = SystemClock.elapsedRealtime(); false }, color = Mp3PanelSkin.Case, contentColor = Mp3PanelSkin.Text) {
            Box {
                Column(Modifier.fillMaxSize().safeDrawingPadding().padding(horizontal = 10.dp, vertical = 6.dp).onSizeChanged {
                    LogManager.addLog("DEBUG", "MP3 remote", "Fullscreen content ${it.width}x${it.height}")
                }, verticalArrangement = Arrangement.spacedBy(7.dp)) {
                    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(7.dp), verticalAlignment = Alignment.CenterVertically) {
                        Icon(Icons.Default.GraphicEq, null, modifier = Modifier.size(19.dp), tint = Mp3PanelSkin.Signal)
                        Text(stringResource(R.string.mp3_remote_title), modifier = Modifier.weight(1f), style = MaterialTheme.typography.titleMedium,
                            maxLines = 1, overflow = TextOverflow.Ellipsis)
                        if (player != null) {
                            Mp3VolumeControl(value = volume ?: player.volume, description = stringResource(R.string.mp3_remote_volume),
                                modifier = Modifier.width(108.dp),
                                onMove = { volume = it; volumeReleasedAt = Long.MAX_VALUE },
                                onPreview = { send("volumePreview", value = it) },
                                onCommit = { volumeReleasedAt = SystemClock.elapsedRealtime(); send("volume", value = it) })
                        }
                        Mp3PanelKey(Icons.Default.Close, stringResource(R.string.mp3_remote_close), onClose, Modifier.size(48.dp))
                    }
                    if (player == null) Text(stringResource(R.string.mp3_remote_unavailable), color = Mp3PanelSkin.Signal)
                    else {
                        val cursor = seek?.toFloat() ?: position
                        val playingTitle = player.activeTitle.ifBlank { active?.name ?: stringResource(R.string.mp3_remote_idle) }
                        Column(Modifier.fillMaxWidth().mp3Panel().padding(start = 9.dp, top = 7.dp, end = 9.dp)) {
                            Row(horizontalArrangement = Arrangement.spacedBy(7.dp), verticalAlignment = Alignment.CenterVertically) {
                                Text(playingTitle, Modifier.weight(1f), color = Mp3PanelSkin.Signal, fontFamily = FontFamily.Monospace,
                                    maxLines = 1, overflow = TextOverflow.Ellipsis, style = MaterialTheme.typography.titleSmall)
                                Text("${mp3Time(player.duration * cursor / 10_000)} / ${mp3Time(player.duration)}", color = Mp3PanelSkin.Muted,
                                    fontFamily = FontFamily.Monospace, maxLines = 1, style = MaterialTheme.typography.labelSmall)
                            }
                            key(player.active) {
                                LiveMp3Slider(value = cursor, maximum = 10_000, description = stringResource(R.string.mp3_remote_position),
                                    enabled = player.active.isNotEmpty(), keepAlive = true, modifier = Modifier.fillMaxWidth(),
                                    onMove = { seek = it; seekReleasedAt = Long.MAX_VALUE },
                                    onPreview = { send("seekPreview", id = player.active, value = it) },
                                    onCommit = { seekReleasedAt = SystemClock.elapsedRealtime(); send("seek", id = player.active, value = it) })
                            }
                        }
                        Row(Modifier.fillMaxWidth().mp3Panel().padding(7.dp), horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically) {
                            val sideSize = 56.dp
                            val playHeight = 72.dp
                            val sideInset = (playHeight - sideSize) / 2
                            val leftKey = Modifier.padding(start = sideInset).size(sideSize)
                            val rightKey = Modifier.padding(end = sideInset).size(sideSize)
                            val mode = pendingMode?.takeIf { now < it.second + 2_000L }?.first ?: player.mode
                            val (modeIcon, modeLabel) = when (mode) {
                                Mp3Remote.PlaybackMode.Single -> Icons.Default.StopCircle to R.string.mp3_remote_mode_single
                                Mp3Remote.PlaybackMode.RepeatTrack -> Icons.Default.RepeatOne to R.string.mp3_remote_mode_repeat_track
                                Mp3Remote.PlaybackMode.RepeatList -> Icons.Default.Repeat to R.string.mp3_remote_mode_repeat_list
                                Mp3Remote.PlaybackMode.ShuffleList -> Icons.Default.Shuffle to R.string.mp3_remote_mode_shuffle_list
                            }
                            Mp3PanelKey(modeIcon, stringResource(modeLabel), modifier = leftKey, accent = mode != Mp3Remote.PlaybackMode.Single, onClick = {
                                val next = (pendingMode?.takeIf { now < it.second + 2_000L }?.first ?: player.mode).next()
                                if (send("mode", value = next.wire) == Mp3Remote.SendResult.Queued) {
                                    pendingMode = next to SystemClock.elapsedRealtime()
                                    LogManager.addLog("DEBUG", "MP3 remote", "Requested playback mode session=$session mode=$next")
                                }
                            })
                            Mp3PanelKey(if (player.playing) Icons.Default.Pause else Icons.Default.PlayArrow, stringResource(R.string.mp3_remote_toggle),
                                modifier = Modifier.size(width = 112.dp, height = playHeight), enabled = player.count > 0, primary = true, onClick = {
                                    val id = playlistCursor
                                    if (player.active.isEmpty() && id != null && player.tracks.values.any { it.id == id }) send("toggle", id = id)
                                    else send("toggle")
                                })
                            val loopsList = mode == Mp3Remote.PlaybackMode.RepeatList || mode == Mp3Remote.PlaybackMode.ShuffleList
                            val canAdvance = player.active.isNotEmpty() && (loopsList && player.count > 1 || activeEntry?.key != player.count - 1)
                            Mp3PanelKey(Icons.Default.SkipNext, stringResource(R.string.mp3_remote_next), { send("next") }, rightKey, enabled = canAdvance)
                        }
                        if (speakers != null && speakers.numbers.isNotEmpty()) {
                            Row(Modifier.fillMaxWidth().mp3Panel().padding(4.dp), verticalAlignment = Alignment.CenterVertically) {
                                Text(stringResource(R.string.mp3_remote_speaker), Modifier.padding(horizontal = 4.dp))
                                LazyRow(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                    for ((_, number) in speakers.numbers.toSortedMap()) item(key = number) {
                                        val pinned = number == speakers.pin
                                        val label = stringResource(if (pinned) R.string.mp3_remote_unpin else R.string.mp3_remote_pin, number)
                                        FilterChip(selected = pinned, onClick = {
                                            scope.launch {
                                                val sent = speakerKeys.press(peer, speakers, number, Mp3Remote.speakers) { current, value ->
                                                    Mp3Remote.requestSpeakers(peer, session, current, value)
                                                }
                                                if (sent != Mp3Remote.SendResult.Queued) snackbar.showSnackbar(speakerUnavailable)
                                            }
                                        }, label = { Text(number.toString(), color = if (number == speakers.active)
                                            Mp3PanelSkin.Signal else Mp3PanelSkin.Text) },
                                            modifier = Modifier.semantics { contentDescription = label })
                                    }
                                }
                            }
                        }
                        RemotePlaylist(player, playlistCursor, playlistSelection, modifier = Modifier.weight(1f),
                            onSelect = { playlistSelection = emptySet(); selectTrack(it) }, onPlay = ::playTrack,
                            onSelection = { playlistSelection = it }, onMove = { ids, before, revision ->
                                val message = when (Mp3Remote.move(peer, session, ids, before, revision)) {
                                    Mp3Remote.SendResult.Queued -> null
                                    Mp3Remote.SendResult.TooLarge -> moveTooLarge
                                    Mp3Remote.SendResult.Unavailable -> moveUnavailable
                                }
                                if (message != null) scope.launch { snackbar.showSnackbar(message) }
                            })
                    }
                }
                SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).safeDrawingPadding())
            }
        }
    }
}

private fun LazyListLayoutInfo.dropBefore(y: Float): Int? {
    return visibleItemsInfo.firstOrNull { y < it.offset + it.size * 0.5f }?.index
        ?: visibleItemsInfo.lastOrNull()?.let { it.index + 1 }
}

// Рисуем поверх строк, не меняя размеры списка и не участвуя в обработке жестов.
private fun Modifier.playlistScrollIndicator(list: LazyListState, tint: Color) = drawWithContent {
    drawContent()
    if (!list.canScrollBackward && !list.canScrollForward) return@drawWithContent
    val layout = list.layoutInfo
    val rows = layout.visibleItemsInfo
    val first = rows.firstOrNull() ?: return@drawWithContent
    val spacing = layout.mainAxisItemSpacing
    val rowPitch = rows.sumOf { it.size }.toFloat() / rows.size + spacing
    val content = rowPitch * layout.totalItemsCount - spacing
    val viewport = (layout.viewportEndOffset - layout.viewportStartOffset).toFloat()
    val scroll = first.index * rowPitch + layout.viewportStartOffset - first.offset
    val progress = when {
        !list.canScrollBackward -> 0f
        !list.canScrollForward -> 1f
        else -> (scroll / (content - viewport).coerceAtLeast(1f)).coerceIn(0f, 1f)
    }

    val width = 3.dp.toPx()
    val inset = 2.dp.toPx()
    val height = size.height - 2 * inset
    if (height <= 0f || content <= 0f) return@drawWithContent
    val thumb = (height * viewport / content).coerceIn(16.dp.toPx().coerceAtMost(height), height)
    val x = size.width - width - inset
    val radius = CornerRadius(width / 2)
    drawRoundRect(tint.copy(alpha = 0.13f), Offset(x, inset), Size(width, height), radius)
    drawRoundRect(tint.copy(alpha = 0.70f), Offset(x, inset + (height - thumb) * progress), Size(width, thumb), radius)
}

/** Тап ставит курсор, двойной тап запускает трек. Удержание начинает перестановку. */
@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun RemotePlaylist(player: Mp3Remote.Player, cursor: String?, selection: Set<String>, modifier: Modifier = Modifier,
    onSelect: (String) -> Unit, onPlay: (String) -> Unit, onSelection: (Set<String>) -> Unit, onMove: (Set<String>, String, String) -> Unit) {
    val list = rememberLazyListState()
    var dragY by remember(player.session, player.revision) { mutableStateOf<Float?>(null) }
    val current by rememberUpdatedState(player)
    val latestSelection by rememberUpdatedState(selection)
    val select by rememberUpdatedState(onSelection)
    val move by rememberUpdatedState(onMove)
    val edge = with(LocalDensity.current) { 24.dp.toPx() }
    val fling = ScrollableDefaults.flingBehavior()
    val dragging = dragY != null
    val before = dragY?.let { list.layoutInfo.dropBefore(it) }
    val playLabel = stringResource(R.string.mp3_remote_play_track)
    val led = Mp3PanelSkin.Signal
    Box(modifier.fillMaxWidth().mp3Panel().padding(5.dp)) {
        LazyColumn(
            state = list,
            userScrollEnabled = !dragging,
            verticalArrangement = Arrangement.spacedBy(4.dp),
            modifier = Modifier.fillMaxSize().playlistScrollIndicator(list, led)
                .pointerInput(player.session, player.revision, edge, fling) {
                    val revision = player.revision
                    playlistGestures(list, edge, fling, trackAt = { point ->
                        val row = list.layoutInfo.visibleItemsInfo.firstOrNull { point.y >= it.offset && point.y < it.offset + it.size }
                        row?.let { current.tracks[it.index]?.id }
                    }, selection = { latestSelection }, onSelection = { ids ->
                        if (current.revision == revision) select(ids)
                    }, onDrag = { dragY = it }, onDrop = drop@{ ids, y ->
                        if (current.revision != revision) {
                            LogManager.addLog("WARN", "MP3 remote", "Drop cancelled revision=$revision current=${current.revision}")
                            return@drop
                        }
                        val target = list.layoutInfo.dropBefore(y)
                        val anchor = target?.let { if (it == current.count) "" else current.tracks[it]?.id }
                        if (target == null || anchor == null) {
                            LogManager.addLog("WARN", "MP3 remote", "Drop target not loaded index=$target revision=$revision")
                            return@drop
                        }
                        if (ids.size == 1 && (anchor in ids || current.tracks[target - 1]?.id == ids.first())) return@drop
                        LogManager.addLog("DEBUG", "MP3 remote", "Playlist drop revision=$revision count=${ids.size} index=$target before=$anchor")
                        move(ids, anchor, revision)
                    })
                }
        ) {
            items(player.count, key = { index -> player.tracks[index]?.id ?: "pending:$index" }) { index ->
                val track = player.tracks[index]
                val active = track != null && player.active == track.id
                val isCursor = track != null && cursor == track.id
                val isSelected = track != null && track.id in selection
                val dragSource = dragging && isSelected
                val bg = when {
                    isSelected -> Mp3PanelSkin.Selection
                    isCursor || active -> Mp3PanelSkin.Active
                    else -> Color.Transparent
                }
                val border = if (!active && (isSelected || isCursor)) Mp3PanelSkin.Frame else Mp3PanelSkin.Field
                val actions = if (track != null) Modifier.combinedClickable(
                    enabled = !dragging,
                    onClick = { onSelect(track.id) },
                    onDoubleClick = { onPlay(track.id) },
                ).semantics {
                    selected = isCursor || isSelected
                    if (!dragging) customActions = listOf(CustomAccessibilityAction(playLabel) { onPlay(track.id); true })
                } else Modifier
                Row(
                    Modifier.fillMaxWidth().heightIn(min = 60.dp).clip(Mp3PanelShape).background(bg).border(1.dp, border, Mp3PanelShape).drawBehind {
                        val width = 2.dp.toPx()
                        if (isCursor && !active) drawLine(led, Offset(width / 2, 0f), Offset(width / 2, size.height), width)
                        if (before == index) drawLine(led, Offset(0f, width / 2), Offset(size.width, width / 2), width)
                        if (before == player.count && index == player.count - 1)
                            drawLine(led, Offset(0f, size.height - width / 2), Offset(size.width, size.height - width / 2), width)
                    }.then(actions).padding(horizontal = 8.dp, vertical = 7.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text(if (active) "▶" else " ", color = if (dragSource) led.copy(alpha = 0.45f) else led, modifier = Modifier.width(22.dp))
                    Text(track?.name ?: "…", color = (if (active) led else Mp3PanelSkin.Text).let { if (dragSource) it.copy(alpha = 0.45f) else it },
                        fontFamily = FontFamily.Monospace,
                        maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f))
                    if (track != null) Icon(Icons.Default.DragIndicator, stringResource(R.string.mp3_remote_drag),
                        tint = if (dragSource) led else Mp3PanelSkin.Muted, modifier = Modifier.padding(start = 4.dp).size(24.dp))
                }
            }
        }
        if (dragging && selection.size > 1) {
            val names = remember(player.tracks, selection) {
                player.tracks.entries.filter { it.value.id in selection }.sortedBy { it.key }.take(4).map { it.value.name }
            }
            var height by remember { mutableIntStateOf(0) }
            Surface(color = Mp3PanelSkin.Selection, shape = Mp3PanelShape, border = BorderStroke(1.dp, Mp3PanelSkin.Frame),
                shadowElevation = 6.dp, modifier = Modifier.align(Alignment.TopEnd)
                .padding(end = 14.dp).fillMaxWidth(0.47f).offset {
                    val bottom = (list.layoutInfo.viewportSize.height - height).coerceAtLeast(0)
                    IntOffset(0, ((dragY ?: 0f) - height / 2f).roundToInt().coerceIn(0, bottom))
                }.onSizeChanged { height = it.height }.clearAndSetSemantics { }) {
                Column(Modifier.padding(horizontal = 8.dp, vertical = 4.dp)) {
                    names.forEach { Text(it, color = led, maxLines = 1, overflow = TextOverflow.Ellipsis, style = MaterialTheme.typography.bodySmall) }
                    if (selection.size > names.size) Text("+${selection.size - names.size}", color = led, style = MaterialTheme.typography.bodySmall)
                }
            }
        }
    }
}

private fun mp3Time(duration: Double): String {
    val seconds = duration.toInt().coerceAtLeast(0)
    return "${(seconds / 60).toString().padStart(2, '0')}:${(seconds % 60).toString().padStart(2, '0')}"
}

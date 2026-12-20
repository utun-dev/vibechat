package com.utun.chat.ui.screens

import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.*
import androidx.compose.material.icons.automirrored.filled.VolumeOff
import androidx.compose.material.icons.automirrored.filled.VolumeUp
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.path
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.TextUnit
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.utun.chat.R
import com.utun.chat.data.VideoRemote
import com.utun.chat.data.VideoState
import java.util.Locale

internal val MarkerGold = Color(0xFFFFBD46)

@Composable
internal fun VideoRemoteScreen(p: VideoState?, device: String, close: () -> Unit) {
    val snackbar = remember { SnackbarHostState() }
    val refused = stringResource(R.string.vr_failed)
    LaunchedEffect(p?.rejected) {
        if (p != null && p.rejected != 0L) snackbar.showSnackbar(refused)
    }
    BoxWithConstraints(Modifier.fillMaxSize().safeDrawingPadding().padding(horizontal = 10.dp, vertical = 5.dp)) {
        val wide = maxWidth > maxHeight && maxWidth >= 520.dp
        val compact = wide || maxHeight < 790.dp
        val short = wide || maxHeight < 705.dp
        val space = if (compact) 3.dp else 6.dp
        Column(verticalArrangement = Arrangement.spacedBy(space)) {
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(space)) {
                if (!compact) Icon(Icons.Default.DesktopWindows, null, tint = Mp3PanelSkin.Signal, modifier = Modifier.size(32.dp))
                Column(Modifier.weight(1f)) {
                    Text(stringResource(R.string.vr_title), fontSize = if (compact) 15.sp else 19.sp,
                        fontWeight = FontWeight.Bold, maxLines = 1, overflow = TextOverflow.Ellipsis)
                    Text(device, fontSize = 13.sp, color = Mp3PanelSkin.Muted, maxLines = 1, overflow = TextOverflow.Ellipsis)
                }
                if (wide && p != null) Volume(p, Modifier.weight(2.1f))
                if (p != null) SlowToggle(p)
                IconButton(onClick = close) { Icon(Icons.Default.Close, stringResource(R.string.close)) }
            }
            if (p == null) {
                Text(stringResource(R.string.vr_wait), color = Mp3PanelSkin.Signal)
            } else {
                // На коротком экране прокручивается всё под шапкой. Без прокрутки режимы звука прижаты к низу.
                Column(Modifier.weight(1f).verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.SpaceBetween) {
                    val playSize = when {
                        short -> 56.dp
                        compact -> 76.dp
                        else -> 82.dp
                    }
                    Column(verticalArrangement = Arrangement.spacedBy(space)) {
                        if (!wide) Volume(p)
                        VideoTimelines(p, compact, wide, short)
                        SpeedPanel(p, wide, short)
                        if (wide) PanelPair(true, { MarkerButtons(p) }, { Transport(p, playSize) })
                        else Transport(p, playSize)
                    }
                    if (!wide) MarkerButtons(p)
                    Column(Modifier.padding(top = space)) { AudioModes(p) }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.TopCenter))
    }
}

/** На широком экране две части одной зоны занимают по половине ширины. */
@Composable
internal fun PanelPair(wide: Boolean, first: @Composable () -> Unit, second: @Composable () -> Unit) {
    if (wide) Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        Column(Modifier.weight(1f)) { first() }
        Column(Modifier.weight(1f)) { second() }
    } else Column(Modifier.fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(3.dp)) {
        first()
        second()
    }
}

/** До ответа на отпускание оставляем последнее значение пальца, даже если пришла старая позиция. */
private class SliderInput(private val op: String) {
    private var value by mutableIntStateOf(0)
    private var until by mutableLongStateOf(0)

    fun shown(p: VideoState, actual: Int) = if (p.seq < until) value else actual
    fun move(next: Int) { value = next; until = Long.MAX_VALUE }
    fun commit(p: VideoState, next: Int) {
        value = next
        until = VideoRemote.command(p, op, next)
    }
}

@Composable
private fun Volume(p: VideoState, modifier: Modifier = Modifier) {
    val input = remember { SliderInput("volume") }
    val percent = input.shown(p, p.volume)
    Row(modifier.fillMaxWidth().mp3Panel(), verticalAlignment = Alignment.CenterVertically) {
        IconButton(onClick = { VideoRemote.command(p, "mute") }) {
            Icon(if (p.volume == 0) Icons.AutoMirrored.Filled.VolumeOff else Icons.AutoMirrored.Filled.VolumeUp, stringResource(R.string.vr_mute),
                tint = Mp3PanelSkin.Signal)
        }
        LiveMp3Slider(percent.toFloat(), 100, stringResource(R.string.mp3_remote_volume), Modifier.weight(1f), compact = true,
            onMove = input::move,
            onCommit = { input.commit(p, it) },
            onPreview = { VideoRemote.command(p, "volume", it) })
        Text("$percent%", Modifier.padding(start = 4.dp), fontSize = 15.sp)
        CompressorMenu(p)
    }
}

@Composable
private fun CompressorMenu(p: VideoState) {
    var expanded by remember { mutableStateOf(false) }
    val title = stringResource(R.string.vr_compressor)
    @Composable fun limit(db: Int) = if (db == 0) stringResource(R.string.vr_off) else stringResource(R.string.vr_db, db)
    Box {
        IconButton(onClick = { expanded = true }) {
            Icon(Icons.Default.GraphicEq, "$title · ${limit(p.compressorDb)}",
                tint = if (p.compressorDb == 0) Mp3PanelSkin.Muted else Mp3PanelSkin.Signal)
        }
        DropdownMenu(expanded, { expanded = false }) {
            Text(title, Modifier.padding(horizontal = 16.dp, vertical = 6.dp), fontWeight = FontWeight.Bold)
            Text(stringResource(R.string.vr_max_gain), Modifier.padding(horizontal = 16.dp), style = MaterialTheme.typography.labelMedium)
            for (db in VideoState.compressorOptions) {
                DropdownMenuItem(text = { Text(limit(db)) }, trailingIcon = {
                    if (db == p.compressorDb) Icon(Icons.Default.Check, null)
                }, onClick = {
                    expanded = false
                    VideoRemote.command(p, "compressor", db)
                })
            }
        }
    }
}

@Composable
private fun RowScope.Option(text: String, active: Boolean, enabled: Boolean, size: TextUnit = 14.sp, click: () -> Unit) {
    Surface(onClick = click, enabled = enabled, modifier = Modifier.weight(1f).heightIn(min = 48.dp), shape = Mp3PanelShape,
        border = androidx.compose.foundation.BorderStroke(1.dp, if (active) Mp3PanelSkin.Signal else Mp3PanelSkin.Frame),
        color = if (active) Mp3PanelSkin.Active else Mp3PanelSkin.Field,
        contentColor = if (active) Mp3PanelSkin.Signal else Mp3PanelSkin.Text) {
        Box(contentAlignment = Alignment.Center) {
            Text(text, fontSize = size, fontWeight = FontWeight.Medium, maxLines = 1)
        }
    }
}

private fun rateText(value: Int) = String.format(Locale.ROOT, "%.2f", value / 100.0).trimEnd('0').trimEnd('.') + "×"

@Composable
private fun SlowToggle(p: VideoState) {
    Row(Modifier.heightIn(min = 48.dp).toggleable(value = p.slow, role = Role.Switch,
        onValueChange = { VideoRemote.command(p, "slow", if (it) 1 else 0) }),
        horizontalArrangement = Arrangement.spacedBy(5.dp), verticalAlignment = Alignment.CenterVertically) {
        Text("SloMo", fontWeight = FontWeight.Bold, maxLines = 1, color = if (p.slow) Mp3PanelSkin.Signal else Mp3PanelSkin.Text)
        Switch(p.slow, onCheckedChange = null,
            colors = SwitchDefaults.colors(checkedTrackColor = Mp3PanelSkin.Signal, checkedThumbColor = Mp3PanelSkin.Well))
    }
}

@Composable
private fun AudioModes(p: VideoState) {
    Row(Modifier.fillMaxWidth().alpha(if (p.slow) 1f else .42f), horizontalArrangement = Arrangement.spacedBy(5.dp)) {
        Option("DJ Scratch", p.audio == 1, p.slow) { VideoRemote.command(p, "audio", 1) }
        Option(stringResource(R.string.vr_repeat), p.audio == 0, p.slow) { VideoRemote.command(p, "audio", 0) }
        Option("PaulStretch", p.audio == 2, p.slow) { VideoRemote.command(p, "audio", 2) }
    }
}

@Composable
private fun NormalSpeed(p: VideoState) {
    var menu by remember { mutableStateOf(false) }
    Box {
        TextButton(onClick = { menu = true }) {
            Text(if (p.mode == 1) "Smooth Motion" else "${stringResource(R.string.vr_speed)}  ${rateText((p.speed * 100).toInt())}",
                color = Mp3PanelSkin.Signal)
            Icon(Icons.Default.ArrowDropDown, null, tint = Mp3PanelSkin.Signal)
        }
        DropdownMenu(menu, { menu = false }) {
            if (p.smooth) DropdownMenuItem(text = { Text("Smooth Motion · 1×") },
                onClick = { menu = false; VideoRemote.command(p, "smooth") })
            for (rate in listOf(25, 50, 75, 100, 125, 150, 200, 250, 300)) {
                DropdownMenuItem(text = { Text(rateText(rate)) }, onClick = { menu = false; VideoRemote.command(p, "speed", rate) })
            }
        }
    }
}

@Composable
private fun SpeedPanel(p: VideoState, wide: Boolean, short: Boolean) {
    val input = remember(p.mode) { SliderInput("rate") }
    val selectedRate = input.shown(p, p.rate)
    val dim = Modifier.alpha(if (p.slow) 1f else .42f)
    @Composable fun Slider() {
        Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
            if (p.slow) {
                Text(rateText(selectedRate), Modifier.width(72.dp), color = Mp3PanelSkin.Signal,
                    fontSize = 17.sp, fontWeight = FontWeight.Bold, maxLines = 1)
            } else NormalSpeed(p)
            Box(dim.weight(1f).height(48.dp), contentAlignment = Alignment.Center) {
                LiveMp3Slider((selectedRate + 300).toFloat(), 600, stringResource(R.string.vr_speed),
                    Modifier.fillMaxWidth(), enabled = p.slow, onMove = { input.move(it - 300) },
                    onCommit = { if (p.slow) input.commit(p, it - 300) },
                    onPreview = { VideoRemote.command(p, "rate", it - 300) })
                Row(Modifier.align(Alignment.BottomCenter).fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
                    for (label in listOf("−3×", "0", "+3×")) Text(label, fontSize = 11.sp, lineHeight = 12.sp, color = Mp3PanelSkin.Muted)
                }
            }
        }
    }
    @Composable fun Presets() {
        Row(dim, horizontalArrangement = Arrangement.spacedBy(5.dp)) {
            for (rate in listOf(0, 20, 60, 100)) Option(rateText(rate), selectedRate == rate, p.slow, 16.sp) { input.commit(p, rate) }
        }
    }
    Column(Modifier.fillMaxWidth().mp3Panel().padding(horizontal = 8.dp, vertical = if (short) 1.dp else 4.dp)) {
        // В альбомной ориентации джог занимает правую половину экрана.
        if (wide) PanelPair(true, { Presets() }, { Slider() })
        else {
            Slider()
            Presets()
        }
    }
}

@Composable
private fun RowScope.MarkerButton(icon: ImageVector, label: Int, enabled: Boolean, selected: Boolean = false, click: () -> Unit) {
    Surface(onClick = click, enabled = enabled, shape = Mp3PanelShape, color = Mp3PanelSkin.Field,
        border = androidx.compose.foundation.BorderStroke(1.dp, Mp3PanelSkin.Frame), modifier = Modifier.weight(1f)) {
        Column(horizontalAlignment = Alignment.CenterHorizontally, modifier = Modifier.padding(vertical = 3.dp)) {
            val tint = if (!enabled) Mp3PanelSkin.Frame else if (selected) MarkerGold else Mp3PanelSkin.Signal
            Icon(icon, null, tint = tint, modifier = Modifier.size(27.dp))
            Text(stringResource(label), color = if (enabled) Mp3PanelSkin.Text else Mp3PanelSkin.Muted, fontSize = 14.sp)
        }
    }
}

@Composable
private fun MarkerButtons(p: VideoState) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        MarkerButton(Icons.Default.KeyboardDoubleArrowLeft, R.string.vr_prev, p.marks.firstOrNull()?.let { it < p.position } == true) {
            VideoRemote.command(p, "prev")
        }
        MarkerButton(Icons.Default.Bookmark, R.string.vr_selected, p.selected >= 0, true) { VideoRemote.command(p, "enter", p.selected) }
        MarkerButton(Icons.Default.KeyboardDoubleArrowRight, R.string.vr_next, p.marks.lastOrNull()?.let { it > p.position } == true) {
            VideoRemote.command(p, "next")
        }
    }
}

// Как на ПК, переход между роликами отмечен двойным треугольником, покадровый шаг — одинарным.
private fun videoSkipIcon(next: Boolean): ImageVector {
    val name = if (next) "NextVideo" else "PreviousVideo"
    fun x(value: Float) = if (next) value else 24f - value
    return ImageVector.Builder(name, 24.dp, 24.dp, 24f, 24f).apply {
        path(fill = SolidColor(Color.Black)) {
            for (left in listOf(2f, 10.5f)) {
                moveTo(x(left), 5f)
                lineTo(x(left + 8.5f), 12f)
                lineTo(x(left), 19f)
                close()
            }
            moveTo(x(20f), 5f)
            lineTo(x(22f), 5f)
            lineTo(x(22f), 19f)
            lineTo(x(20f), 19f)
            close()
        }
    }.build()
}

private val PreviousVideo = videoSkipIcon(false)
private val NextVideo = videoSkipIcon(true)

@Composable
private fun Transport(p: VideoState, playSize: Dp) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceEvenly,
        verticalAlignment = Alignment.CenterVertically) {
        @Composable fun key(icon: ImageVector, label: Int, op: String, v: Int) {
            Mp3PanelKey(icon, stringResource(label), { VideoRemote.command(p, op, v) }, Modifier.size(48.dp), accent = true)
        }
        if (p.history) key(PreviousVideo, R.string.vr_previous_video, "adjacent", -1)
        key(Icons.Default.SkipPrevious, R.string.vr_back1, "step", -1)
        Surface(onClick = { VideoRemote.command(p, "play", if (p.playing) 0 else 1) }, color = Mp3PanelSkin.Signal,
            shape = CircleShape, modifier = Modifier.size(playSize)) {
            Icon(if (p.playing) Icons.Default.Pause else Icons.Default.PlayArrow, stringResource(R.string.mp3_remote_toggle),
                Modifier.padding(12.dp), tint = Mp3PanelSkin.Well)
        }
        key(Icons.Default.SkipNext, R.string.vr_forward1, "step", 1)
        if (p.history) key(NextVideo, R.string.vr_next_video, "adjacent", 1)
    }
}

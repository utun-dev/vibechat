package com.utun.chat.ui.screens

import androidx.compose.foundation.border
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.unit.Dp
import com.utun.chat.data.CompressorMonitor
import com.utun.chat.data.NoiseSuppressionSettings
import com.utun.chat.data.VoiceSettings
import androidx.compose.foundation.selection.toggleable
import androidx.compose.ui.graphics.PathEffect
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.sp
import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.sin
import android.Manifest
import android.content.pm.PackageManager
import android.os.Build
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LifecycleEventEffect
import com.utun.chat.R
import com.utun.chat.data.AcousticCheck
import com.utun.chat.data.AudioPath
import com.utun.chat.data.LogManager
import kotlinx.coroutines.CancellationException
import kotlin.math.roundToInt

internal class VoiceControls(
    val voice: VoiceSettings, val noise: NoiseSuppressionSettings, val savingNoise: Boolean,
    val updateVoice: (VoiceSettings) -> Unit, val updateNoise: (NoiseSuppressionSettings) -> Unit
)

/** Вертикальная версия звукового тракта. Проба использует черновик, приложение — сохранённый снимок. */
@Composable
internal fun AudioPathPanel(initial: AudioPath, busy: Boolean, controls: VoiceControls,
                            extra: @Composable ColumnScope.() -> Unit = {},
                            save: (AudioPath, (Boolean) -> Unit) -> Unit) {
    val scheme = darkColorScheme(primary = Mint, onPrimary = Glass, secondary = Sky, tertiary = Gold,
        surface = Paper, surfaceVariant = Tile, onSurface = Ink, onSurfaceVariant = Muted, outline = Edge,
        primaryContainer = Glass, onPrimaryContainer = Ink)
    MaterialTheme(colorScheme = scheme) {
        Surface(color = Paper, shape = RoundedCornerShape(18.dp), modifier = Modifier.fillMaxWidth()) {
            Editor(initial, busy, controls, extra, save)
        }
    }
}

private val Paper = Color(0xff202836)
private val Tile = Color(0xff2d3747)
private val Glass = Color(0xff111a27)
private val Edge = Color(0xff445267)
private val Ink = Color(0xfff2f6ff)
private val Muted = Color(0xffb6c4d6)
private val Sky = Color(0xff81baff)
private val Mint = Color(0xff58e1bf)
private val Gold = Color(0xffffca78)
private val Violet = Color(0xffc9a7ff)

@Composable
private fun Editor(initial: AudioPath, busy: Boolean, controls: VoiceControls,
                   extra: @Composable ColumnScope.() -> Unit,
                   save: (AudioPath, (Boolean) -> Unit) -> Unit) {
    var saved by remember(initial) { mutableStateOf(initial) }
    var path by remember(initial) { mutableStateOf(initial) }
    var saving by remember { mutableStateOf(false) }
    var testing by remember { mutableStateOf(false) }
    var listening by remember { mutableStateOf(false) }
    var tab by rememberSaveable { mutableIntStateOf(0) }
    var requestMonitor by rememberSaveable { mutableStateOf(false) }
    var previewOutput by remember { mutableStateOf<AudioPath.Playback?>(null) }
    var preview by remember { mutableStateOf<AudioPath.Capture?>(null) }
    val message by rememberUpdatedState(if (tab == 1) CompressorMonitor.Message(controls.voice, controls.noise) else null)
    val draft by rememberUpdatedState(path)
    var result by remember(path) { mutableStateOf<AcousticCheck.Result?>(null) }
    var error by remember(path) { mutableIntStateOf(0) }
    val session by AudioPath.playing.collectAsState()
    val microphone = AudioPath.recording.collectAsState().value
    val context = LocalContext.current
    val enabled = !testing && !saving
    val blocked = busy || session != null || microphone != null || AudioPath.inCall
    val output = session ?: if (testing) previewOutput else result?.output?.takeUnless { microphone != null || listening }
    val input = microphone ?: if (listening || testing) preview else result?.input?.takeUnless { session != null }
    LaunchedEffect(testing, microphone != null) {
        if (testing || microphone != null) tab = 0
    }
    val ms = stringResource(R.string.path_ms)
    val shared = stringResource(R.string.path_shared)
    val permission = rememberLauncherForActivityResult(ActivityResultContracts.RequestPermission()) { allowed ->
        if (!allowed) error = R.string.path_test_perm
        else if (requestMonitor) listening = true else testing = true
    }
    LifecycleEventEffect(Lifecycle.Event.ON_STOP) { testing = false; listening = false }
    var monitorError by remember { mutableStateOf(false) }
    LaunchedEffect(listening, blocked) {
        if (!listening) return@LaunchedEffect
        if (blocked) { listening = false; return@LaunchedEffect }
        monitorError = false
        try { AcousticCheck.listen(context.applicationContext, { preview = it }, { draft }, { message }) }
        catch (e: CancellationException) { throw e }
        catch (e: Exception) {
            monitorError = true
            LogManager.addLog("ERROR", "Compressor", "Microphone test failed: $e")
        } finally { listening = false; preview = null }
    }
    LaunchedEffect(testing, blocked) {
        if (!testing) return@LaunchedEffect
        if (blocked) { testing = false; return@LaunchedEffect }
        result = null
        error = 0
        try {
            AcousticCheck.measure(context.applicationContext, path, buffers = { play, capture ->
                previewOutput = play
                preview = capture
            }) { result = it }
        } catch (e: CancellationException) { throw e }
        catch (e: Exception) {
            error = R.string.path_test_error
            LogManager.addLog("ERROR", "Acoustic", "Test failed: $e")
        } finally {
            testing = false
            previewOutput = null
            preview = null
        }
    }
    val changed = path != saved
    val change: (AudioPath) -> Unit = { if (enabled) path = it }
    fun toggle(monitor: Boolean) {
        requestMonitor = monitor
        monitorError = false
        if (listening) listening = false
        else if (testing) testing = false
        else if (context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED)
            permission.launch(Manifest.permission.RECORD_AUDIO)
        else if (monitor) listening = true else testing = true
    }
    Column(Modifier.fillMaxWidth().padding(10.dp), verticalArrangement = Arrangement.spacedBy(9.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Box(Modifier.size(33.dp).background(Color(0xff2467d6), RoundedCornerShape(10.dp)), contentAlignment = Alignment.Center) {
                Icon(Icons.Default.GraphicEq, null, tint = Ink)
            }
            Spacer(Modifier.width(10.dp))
            Text(stringResource(R.string.path_title), Modifier.weight(1f), fontSize = 19.sp, fontWeight = FontWeight.Bold)
            IconButton(onClick = { path = AudioPath() }, enabled = enabled && !listening) {
                Icon(Icons.Default.RestartAlt, stringResource(R.string.path_defaults))
            }
            IconButton(onClick = { path = saved }, enabled = enabled && changed && !listening) {
                Icon(Icons.Default.Restore, stringResource(R.string.path_undo))
            }
        }
        val recorded = session == null && microphone == null && !listening && !testing && result != null
        RouteInfo(path, input, output)
        val access = if (output?.shared == false) stringResource(R.string.path_exclusive) else shared
        OutputMode(path, enabled && !listening, if (output != null) access else null, recorded, change)
        var expanded by remember { mutableStateOf(false) }
        val supported = Build.VERSION.SDK_INT >= 31
        val last = result?.samples?.lastOrNull()
        val latest = when {
            last == null -> "—"
            last > 0 -> "%.2f $ms".format(last)
            last == -2.0 -> stringResource(R.string.path_glitch)
            else -> "—"
        }
        Column(Modifier.fillMaxWidth().background(Glass, RoundedCornerShape(12.dp)).padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                Button(onClick = { toggle(false) }, enabled = supported && !blocked && !saving && !listening, shape = RoundedCornerShape(9.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = Color(0xff193b42), contentColor = Mint),
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 7.dp), modifier = Modifier.weight(1.45f)) {
                    Icon(if (testing) Icons.Default.Stop else Icons.Default.MonitorHeart, null, modifier = Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(if (testing) R.string.stop else R.string.path_test_short), fontSize = 12.sp, lineHeight = 14.sp)
                }
                Column(Modifier.weight(1f)) { NumberLabel(R.string.path_latest, latest, if ((last ?: 0.0) > 0) Mint else Gold) }
                IconButton(onClick = { expanded = !expanded }, enabled = result != null) {
                    Icon(Icons.Default.ShowChart, stringResource(R.string.path_test_runs), tint = if (expanded) Mint else Muted)
                }
            }
            val valid = result?.valid.orEmpty()
            val n = valid.size
            val median = if (n == 0) "—" else "%.2f".format((valid[n / 2] + valid[(n - 1) / 2]) / 2)
            Row(Modifier.fillMaxWidth()) {
                Column(Modifier.weight(1.15f)) { NumberLabel(R.string.path_median, median, Ink) }
                Column(Modifier.weight(.95f)) { NumberLabel(null, result?.p95?.let { "%.2f".format(it) } ?: "—", Sky) }
                Column(Modifier.weight(1f)) { NumberLabel(R.string.path_valid, "$n / ${result?.samples?.size ?: 0}", Mint) }
                Column(Modifier.weight(.9f)) { NumberLabel(R.string.path_breaks, "${result?.breaks ?: 0}", Gold) }
            }
            if (error != 0) Text(stringResource(error), color = Gold, fontSize = 12.sp)
            if (testing && result == null) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
                Small(stringResource(R.string.path_warm))
            }
            if (expanded || testing) result?.let { LatencyPlot(it, ms) }
            PathHint(when {
                !supported -> R.string.path_test_unsupported
                blocked || listening -> R.string.path_test_busy
                last == -2.0 -> R.string.path_glitch
                last == -1.0 -> R.string.path_miss
                testing || expanded -> R.string.path_test_scope
                else -> R.string.path_test_note
            })
        }
        Diagram(path, if (microphone != null) saved else path, enabled, listening, testing, recorded, input, output, change)
        val active = testing || microphone != null
        val pinned = active || listening
        val voice = controls.voice
        val label = listOf(R.string.path_calls, R.string.path_messages, R.string.path_common)
        val perSecond = stringResource(R.string.path_per_second)
        val status = when {
            tab == 2 -> "${voice.targetLevelDb} dBFS · VAD +${voice.vadMaxGainDb} dB"
            tab == 1 && voice.compressorEnabled -> "+${voice.maxGainDb} dB · ${voice.riseRate}$perSecond"
            tab == 0 && path.stages and 32 != 0 -> "+${path.gain} dB · ${path.rise}$perSecond"
            else -> stringResource(R.string.path_off)
        }
        PathNode(Icons.Default.Equalizer, R.string.path_mic_proc, Sky, stringResource(label[tab]) + " · " + status, true, pinned) {
            Row(Modifier.fillMaxWidth().selectableGroup().background(Glass, RoundedCornerShape(10.dp)).padding(3.dp)) {
                label.forEachIndexed { index, text ->
                    val selected = tab == index
                    Box(Modifier.weight(if (index == 1) 1.28f else 1f).clip(RoundedCornerShape(8.dp))
                        .background(if (selected) Color(0xff24364e) else Glass)
                        .selectable(selected, enabled = !listening && !testing, role = Role.Tab) {
                            tab = index
                            monitorError = false
                        }.heightIn(min = 40.dp), contentAlignment = Alignment.Center) {
                        Text(stringResource(text), fontSize = 12.sp, lineHeight = 15.sp, fontWeight = FontWeight.SemiBold,
                            color = if (selected) Sky else Muted)
                    }
                }
            }
            if (tab == 2) CommonControls(controls)
            else {
                val recording = tab == 1
                val on = if (recording) voice.compressorEnabled else path.stages and 32 != 0
                Row(Modifier.fillMaxWidth().padding(vertical = 5.dp), horizontalArrangement = Arrangement.Center,
                    verticalAlignment = Alignment.CenterVertically) {
                    Small(if (recording && controls.noise.enabled) "Speex" else stringResource(R.string.path_mic))
                    Icon(Icons.Default.ChevronRight, null, tint = Muted, modifier = Modifier.size(18.dp))
                    Small(stringResource(if (on) R.string.path_compressor else R.string.path_bypass), if (on) Sky else Muted)
                    Icon(Icons.Default.ChevronRight, null, tint = Muted, modifier = Modifier.size(18.dp))
                    Small(if (recording) stringResource(R.string.path_record) else "Opus")
                }
                if (recording) NoiseControls(controls)
                key(tab) {
                    CompressorGraph(listening, active && !recording, !blocked && !testing && !saving) { toggle(true) }
                }
                if (monitorError) Text(stringResource(R.string.media_audio_failed), color = Gold)
                if (recording) MessageControls(controls)
                else {
                    fun power(index: Int) = change(path.copy(stages = path.stages xor (1 shl index)))
                    PathSwitch(R.string.mic_stage_output_comp, on, enabled) { power(5) }
                    Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                        Dial(Modifier.weight(1f), R.string.path_gain, path.gain, 1..60, Gold, "dB", enabled && on) {
                            change(path.copy(gain = it))
                        }
                        Dial(Modifier.weight(1f), R.string.path_rise, path.rise, 1..100, Sky, perSecond, enabled && on) {
                            change(path.copy(rise = it))
                        }
                    }
                    PathSwitch(R.string.mic_stage_vad, path.stages and 16 != 0, enabled) { power(4) }
                    PathSwitch(R.string.mic_stage_detector_comp, path.stages and 8 != 0, enabled) { power(3) }
                    PathHint(R.string.path_ms_gain)
                }
            }
        }
        if (changed) {
            PathHint(R.string.path_next)
            Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedButton(onClick = { path = saved }, enabled = enabled && !listening, modifier = Modifier.weight(1f)) {
                    Text(stringResource(R.string.cancel))
                }
                Button(onClick = {
                    saving = true
                    val request = path
                    save(request) {
                        if (it) saved = request
                        saving = false
                    }
                }, enabled = enabled, modifier = Modifier.weight(1f)) { Text(stringResource(R.string.path_apply)) }
            }
        }
        extra()
    }
}

@Composable
private fun Small(value: String, tint: Color = Muted) {
    Text(value, color = tint, fontSize = 12.sp, lineHeight = 15.sp)
}

@Composable
private fun NumberLabel(title: Int?, number: String, color: Color) {
    Small(title?.let { stringResource(it) } ?: "P95")
    Text(number, color = color, fontSize = 14.sp, lineHeight = 18.sp, fontWeight = FontWeight.Bold)
}

@Composable
private fun Lane(icon: ImageVector, text: Int, tint: Color, h: Dp) {
    Row(Modifier.height(h).fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        Icon(icon, null, tint = tint, modifier = Modifier.size(18.dp))
        Text(stringResource(text), color = tint, fontSize = 15.sp, fontWeight = FontWeight.Bold)
    }
}

@Composable
private fun Down(tint: Color, h: Dp) {
    Icon(Icons.Default.ArrowDownward, null, tint = tint, modifier = Modifier.size(h))
}

@Composable
private fun Stage(label: Int, tint: Color, h: Dp, on: Boolean? = null,
                  enabled: Boolean = true, toggle: () -> Unit = {}, modifier: Modifier = Modifier,
                  icon: ImageVector? = null, body: @Composable ColumnScope.() -> Unit) {
    val action = if (on != null) Modifier.toggleable(on, enabled, Role.Switch) { toggle() } else Modifier
    val shape = RoundedCornerShape(10.dp)
    val edge = if (label == R.string.path_in_buffer || label == R.string.path_out_buffer) tint.copy(alpha = .5f) else Edge
    Column(modifier.fillMaxWidth().heightIn(min = h).clip(shape).background(Tile).border(1.dp, edge, shape)
        .then(action).padding(horizontal = 9.dp, vertical = 7.dp), verticalArrangement = Arrangement.SpaceBetween) {
        Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
            Text(stringResource(label), Modifier.weight(1f), color = if (on == false) Muted else Ink,
                fontSize = 13.sp, fontWeight = FontWeight.Bold, lineHeight = 16.sp)
            if (icon != null) Icon(icon, null, modifier = Modifier.size(16.dp), tint = tint)
            if (on != null) Icon(Icons.Default.PowerSettingsNew, null, modifier = Modifier.size(20.dp),
                tint = if (on && enabled) tint else Muted)
        }
        body()
    }
}

@Composable
private fun Scope(mode: Int, tint: Color) {
    // Условные формы фильтров на схеме, отдельно от графика действительно измеренных задержек.
    Canvas(Modifier.fillMaxWidth().height(if (mode < 2) 32.dp else 23.dp).background(Glass, RoundedCornerShape(5.dp)).padding(4.dp)) {
        val n = 30
        for (i in 0 until n) {
            val v = abs(sin(1.77 * i + .8) * sin(.51 * i + mode))
            val height = when (mode) {
                2 -> v * exp(-i / 12.0)
                4 -> (1.0 - i / 30.0) * (1.0 - i / 30.0)
                else -> v
            }
            val x = (i + .5f) * size.width / n
            val y = size.height * (.07f + .93f * height.toFloat())
            val base = if (mode == 1 || mode == 2) (size.height + y) / 2 else size.height
            drawLine(if (mode == 3 && i % 4 == 0) Edge else tint, Offset(x, base), Offset(x, base-y), size.width / n * .57f)
        }
    }
}

@Composable
private fun CompactSlider(value: Int, range: IntRange, tint: Color, enabled: Boolean, title: Int,
                          commit: (() -> Unit)? = null, changed: (Int) -> Unit) {
    val label = stringResource(title)
    Slider(value.toFloat(), { changed(it.roundToInt()) }, enabled = enabled, onValueChangeFinished = commit,
        modifier = Modifier.fillMaxWidth().height(30.dp).semantics { contentDescription = label },
        valueRange = range.first.toFloat()..range.last.toFloat(),
        colors = SliderDefaults.colors(thumbColor = Ink, activeTrackColor = tint, inactiveTrackColor = Glass))
}

@Composable
private fun Dial(modifier: Modifier, title: Int, value: Int, range: IntRange, tint: Color, unit: String,
                 enabled: Boolean, commit: (() -> Unit)? = null, changed: (Int) -> Unit) {
    Column(modifier, horizontalAlignment = Alignment.CenterHorizontally) {
        Small(stringResource(title))
        Box(Modifier.padding(top = 6.dp).size(70.dp), contentAlignment = Alignment.Center) {
            Canvas(Modifier.matchParentSize().padding(4.dp)) {
                val stroke = Stroke(width = 4.dp.toPx())
                drawArc(Glass, 135f, 270f, false, style = stroke)
                drawArc(if (enabled) tint else Muted, 135f, 270f * (value - range.first) / (range.last - range.first), false, style = stroke)
            }
            Text("$value $unit", color = if (enabled) tint else Muted, fontSize = 14.sp, fontWeight = FontWeight.Bold)
        }
        CompactSlider(value, range, tint, enabled, title, commit, changed)
    }
}

@Composable
internal fun PathNode(icon: ImageVector, title: Int, tint: Color, info: String, open: Boolean = false, pinned: Boolean = false,
                     body: (@Composable ColumnScope.() -> Unit)? = null) {
    var expanded by androidx.compose.runtime.saveable.rememberSaveable { mutableStateOf(open) }
    Surface(shape = RoundedCornerShape(12.dp), color = Tile) {
        Column(Modifier.fillMaxWidth()) {
            Row(Modifier.fillMaxWidth().clickable(enabled = body != null && !pinned) { expanded = !expanded }.padding(11.dp),
                verticalAlignment = Alignment.CenterVertically) {
                Box(Modifier.size(34.dp).background(tint.copy(alpha = .13f), RoundedCornerShape(10.dp)), contentAlignment = Alignment.Center) {
                    Icon(icon, null, tint = tint, modifier = Modifier.size(23.dp))
                }
                Spacer(Modifier.width(10.dp))
                Column(Modifier.weight(1f)) {
                    Text(stringResource(title), color = Ink, fontSize = 14.sp, lineHeight = 18.sp, fontWeight = FontWeight.SemiBold)
                    Small(info, tint)
                }
                if (body != null && !pinned) Icon(if (expanded) Icons.Default.ExpandLess else Icons.Default.ExpandMore, stringResource(R.string.path_controls))
            }
            if ((expanded || pinned) && body != null) Column(Modifier.padding(start = 14.dp, end = 14.dp, bottom = 12.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp), content = body)
        }
    }
}

@Composable
private fun PathHint(label: Int) {
    Text(stringResource(label), style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
}

@Composable
private fun PathValue(name: String, value: String) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        Text(name, Modifier.weight(1f), style = MaterialTheme.typography.bodyMedium)
        Text(value, style = MaterialTheme.typography.labelLarge, fontWeight = FontWeight.SemiBold)
    }
}

@Composable
private fun PathChoice(title: Int, choices: List<String>, selected: Int, enabled: Boolean, compact: Color? = null,
                       change: (Int) -> Unit) {
    val label = stringResource(title)
    var show by remember { mutableStateOf(false) }
    Box {
        if (compact != null) {
            Row(Modifier.fillMaxWidth().clip(RoundedCornerShape(6.dp)).background(Glass)
                .clickable(enabled) { show = true }.semantics { contentDescription = label }
                .padding(start = 6.dp, end = 2.dp, top = 5.dp, bottom = 5.dp), verticalAlignment = Alignment.CenterVertically) {
                Text(choices[selected], Modifier.weight(1f), color = compact, fontSize = 12.sp, lineHeight = 14.sp)
                Icon(Icons.Default.ExpandMore, null, tint = compact, modifier = Modifier.size(16.dp))
            }
        } else OutlinedButton(modifier = Modifier.fillMaxWidth(), shape = RoundedCornerShape(12.dp),
            onClick = { show = true }, enabled = enabled, contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp)) {
            Column(Modifier.weight(1f)) {
                Text(stringResource(title), style = MaterialTheme.typography.labelSmall)
                Text(choices[selected], style = MaterialTheme.typography.titleSmall)
            }
            Icon(Icons.Default.ArrowDropDown, null)
        }
        DropdownMenu(expanded = show, onDismissRequest = { show = false }) {
            choices.forEachIndexed { index, name ->
                DropdownMenuItem(text = { Text(name) }, onClick = { show = false; change(index) },
                    trailingIcon = { if (index == selected) Icon(Icons.Default.Check, null) })
            }
        }
    }
}

@Composable
private fun PathSwitch(title: Int, checked: Boolean, enabled: Boolean, change: (Boolean) -> Unit) {
    Row(Modifier.fillMaxWidth().clickable(enabled) { change(!checked) }, verticalAlignment = Alignment.CenterVertically) {
        Text(stringResource(title), Modifier.weight(1f).padding(end = 8.dp), style = MaterialTheme.typography.bodyMedium)
        Switch(checked = checked, onCheckedChange = change, enabled = enabled)
    }
}

@Composable
private fun LatencyPlot(result: AcousticCheck.Result, ms: String) {
    val valid = result.valid
    val scale = (valid.lastOrNull() ?: 10.0).coerceAtLeast(10.0)
    val tint = MaterialTheme.colorScheme.primary
    val warning = MaterialTheme.colorScheme.error
    val last = result.samples.last()
    if (last > 0) Text("%.2f $ms".format(last), style = MaterialTheme.typography.headlineMedium, fontWeight = FontWeight.Bold)
    else Text(stringResource(if (last == -2.0) R.string.path_glitch else R.string.path_miss), color = warning)
    Canvas(Modifier.fillMaxWidth().height(58.dp).clip(RoundedCornerShape(8.dp)).background(tint.copy(alpha = .08f))) {
        val step = size.width / 12
        for (i in 0..11) {
            val value = result.samples.getOrNull(i)
            val h = if (value == null || value <= 0) 0f else (value / scale).toFloat()
            val x = (i + .5f) * step
            val color = when { value == null -> tint.copy(alpha = .12f); value < 0 -> warning; else -> tint }
            drawLine(color, Offset(x, size.height - 4.dp.toPx()), Offset(x, size.height - 9.dp.toPx() - (size.height - 14.dp.toPx()) * h),
                strokeWidth = step * .56f)
        }
    }
    if (valid.isNotEmpty()) {
        PathValue(stringResource(R.string.path_mean), "%.2f $ms".format(valid.average()))
        PathValue(stringResource(R.string.path_spread), "%.2f – %.2f $ms".format(valid.first(), valid.last()))
    }
    result.processedMs?.let { PathValue(stringResource(R.string.path_processed), "%.2f $ms".format(it)) }
    if (result.blocks > 0) PathValue(stringResource(R.string.path_reference), "${result.paired} / ${result.blocks}")
    PathValue(stringResource(R.string.path_speaker), "${result.volume} / ${result.maxVolume}")
}

@Composable
private fun OutputMode(path: AudioPath, enabled: Boolean, actual: String?, recorded: Boolean, change: (AudioPath) -> Unit) {
    val available = path.fast && Build.VERSION.SDK_INT >= 31
    val exclusive = available && path.exclusive
    Column(Modifier.fillMaxWidth().background(Glass, RoundedCornerShape(12.dp)).padding(8.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row {
            Box(Modifier.weight(1f)) { Small(stringResource(R.string.path_mode)) }
            if (actual != null) Small(stringResource(if (recorded) R.string.path_measured else R.string.path_actual, actual), Mint)
        }
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(4.dp)) {
            for (prefer in listOf(false, true)) {
                val selected = exclusive == prefer
                val color = if (selected) Mint else Muted
                val label = stringResource(if (prefer) R.string.path_exclusive else R.string.path_normal)
                Row(Modifier.weight(1f).clip(RoundedCornerShape(8.dp)).background(if (selected) Color(0xff194441) else Tile)
                    .toggleable(selected, available && enabled, Role.RadioButton) { change(path.copy(exclusive = prefer)) }
                    .heightIn(min = 40.dp).padding(horizontal = 4.dp), verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.Center) {
                    if (selected) Icon(Icons.Default.Check, null, tint = color, modifier = Modifier.size(16.dp))
                    Text(label, color = color, fontSize = 12.sp, lineHeight = 15.sp, fontWeight = FontWeight.SemiBold)
                }
            }
        }
        if (!available) Small(stringResource(R.string.path_track_shared))
    }
}

/** Локальная история только уровней, без аудио. Разрывы во времени не соединяем. */
@Composable
private fun CompressorGraph(listening: Boolean, live: Boolean, available: Boolean, toggle: () -> Unit) {
    val active = listening || live
    val history = remember { ArrayDeque<AudioPath.Levels>() }
    var sample by remember { mutableStateOf<AudioPath.Levels?>(null) }
    LaunchedEffect(active) {
        history.clear()
        sample = null
        if (!active) return@LaunchedEffect
        val since = System.nanoTime()
        AudioPath.meter.collect { value ->
            if (value == null) { sample = null; history.clear() }
            else if (value.timeNs >= since) {
                while (history.isNotEmpty() && value.timeNs - history.first().timeNs > 6_000_000_000L) history.removeFirst()
                history.addLast(value)
                sample = value
            }
        }
    }
    val point = sample.takeIf { active }
    Column(Modifier.fillMaxWidth().background(Glass, RoundedCornerShape(10.dp)).padding(10.dp),
        verticalArrangement = Arrangement.spacedBy(7.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
            if (live) Small(stringResource(R.string.path_live), Mint)
            else FilledTonalButton(onClick = toggle, enabled = available || listening, shape = RoundedCornerShape(8.dp),
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                colors = ButtonDefaults.filledTonalButtonColors(containerColor = Color(0xff194441), contentColor = Mint)) {
                Icon(if (listening) Icons.Default.Stop else Icons.Default.Mic, null, modifier = Modifier.size(16.dp))
                Text(stringResource(if (listening) R.string.stop else R.string.path_try_mic), fontSize = 12.sp)
            }
            Spacer(Modifier.weight(1f))
            if (point?.speech == true) Small("VAD", Sky)
            Text(point?.let { "%+.1f dB".format(it.gain) } ?: "— dB", color = Gold, fontWeight = FontWeight.Bold, fontSize = 14.sp)
        }
        @Composable fun meter(title: Int, level: Float?, tint: Color) {
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                Box(Modifier.widthIn(min = 46.dp)) { Small(stringResource(title), tint) }
                Box(Modifier.weight(1f).height(6.dp).clip(RoundedCornerShape(4.dp)).background(Edge)) {
                    Box(Modifier.fillMaxHeight().fillMaxWidth(((level ?: -60f) / 60f + 1f).coerceIn(0f, 1f)).background(tint))
                }
                Small(level?.let { "%.1f".format(it) } ?: "—", tint)
            }
        }
        meter(R.string.path_meter_in, point?.input, Sky)
        meter(R.string.path_meter_out, point?.output, Mint)
        Canvas(Modifier.fillMaxWidth().height(68.dp)) {
            for (n in 0..3) {
                val y = n * size.height / 3
                drawLine(Edge, Offset(0f, y), Offset(size.width, y), 1f)
            }
            val end = point?.timeNs ?: return@Canvas
            fun xy(time: Long, db: Float) = Offset(size.width * (1f - (end - time) / 6e9f), -db.coerceIn(-60f, 0f) * size.height / 60f)
            var previous: AudioPath.Levels? = null
            for (next in history) {
                val prev = previous
                if (prev != null && next.timeNs - prev.timeNs < 120_000_000L) {
                    drawLine(Sky, xy(prev.timeNs, prev.input), xy(next.timeNs, next.input), 1.5.dp.toPx())
                    drawLine(Mint, xy(prev.timeNs, prev.output), xy(next.timeNs, next.output), 1.5.dp.toPx())
                }
                previous = next
            }
        }
        Small(stringResource(R.string.path_history))
    }
}

private fun frames(value: Int): String = "%,d".format(java.util.Locale.US, value).replace(',', ' ')
private fun duration(frames: Long, rate: Int, unit: String): String {
    val ms = if (frames * 1000 % rate == 0L) (frames * 1000 / rate).toString() else "%.1f".format(frames * 1000.0 / rate)
    return "$ms $unit"
}

@Composable
private fun RouteInfo(path: AudioPath, input: AudioPath.Capture?, output: AudioPath.Playback?) {
    var open by rememberSaveable { mutableStateOf(false) }
    val ms = stringResource(R.string.path_ms)
    val auto = stringResource(R.string.path_auto)
    val backend = when {
        output != null -> (if (output.fast) "AAudio" else "AudioTrack") + " · ${frames(output.rate)} Hz"
        path.fast && Build.VERSION.SDK_INT >= 31 -> "AAudio · $auto"
        else -> "AudioTrack · 48 000 Hz"
    }
    Row(Modifier.fillMaxWidth().clickable { open = !open }.heightIn(min = 34.dp),
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        Icon(Icons.Default.PhoneAndroid, null, tint = Muted, modifier = Modifier.size(18.dp))
        Text(stringResource(R.string.path_route_label), Modifier.weight(1f), fontSize = 13.sp, fontWeight = FontWeight.Bold)
        Small(backend, Sky)
        Icon(if (open) Icons.Default.ExpandLess else Icons.Default.ExpandMore, stringResource(R.string.path_controls),
            tint = Muted, modifier = Modifier.size(18.dp))
    }
    if (open) Column(Modifier.fillMaxWidth().background(Glass, RoundedCornerShape(10.dp)).padding(10.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp)) {
        if (input != null) {
            val actual = when (input.preset) {
                9 -> "UNPROCESSED"
                6 -> "VOICE_RECOGNITION"
                7 -> "VOICE_COMMUNICATION"
                1 -> "MIC"
                else -> input.preset.toString()
            }
            PathValue(stringResource(R.string.path_source), actual)
            if (input.fast) PathValue(stringResource(R.string.path_requested), frames(input.requested))
            if (input.readerFrames >= 0) PathValue(stringResource(R.string.path_reader), duration(input.readerFrames, 48000, ms))
            if (input.ageUs >= 0) PathValue(stringResource(R.string.path_source_age), "%.1f $ms".format(input.ageUs / 1000.0))
        }
        for ((key, buffer) in listOf(R.string.path_out_buffer to output?.buffer, R.string.path_in_buffer to input?.buffer)) {
            if (buffer != null) PathValue(stringResource(key), "${frames(buffer.size)} / ${frames(buffer.capacity)}")
        }
        if (output != null || input != null) {
            PathHint(R.string.path_size_hint)
            PathHint(R.string.path_fill_hint)
        }
        if (output != null) {
            if (output.reserveFrames > 0) PathValue(stringResource(R.string.path_reserve), duration(output.reserveFrames.toLong(), 48000, ms))
            if (output.fast) PathValue(stringResource(R.string.path_missing), output.missing.toString())
            if (output.outputMs >= 0) PathValue(stringResource(R.string.path_output), "${output.outputMs} $ms")
        }
        if (path.fast) {
            PathHint(R.string.path_share_hint)
            PathHint(R.string.path_period_hint)
        }
        PathHint(R.string.path_mic_hint)
        PathHint(R.string.path_capacity_hint)
    }
}

@Composable
private fun Diagram(path: AudioPath, current: AudioPath, enabled: Boolean, listening: Boolean, testing: Boolean,
                    recorded: Boolean, input: AudioPath.Capture?, output: AudioPath.Playback?, change: (AudioPath) -> Unit) {
    val ms = stringResource(R.string.path_ms)
    val auto = stringResource(R.string.path_auto)
    val android = path.input == AudioPath.Mic.ANDROID
    val app = input?.clean ?: !android
    val echo = app && current.stages and 1 != 0
    val editable = enabled && !listening
    val fast = Build.VERSION.SDK_INT >= 31
    fun power(index: Int) = change(path.copy(stages = path.stages xor (1 shl index)))
    val profiles = listOf(auto, stringResource(R.string.path_mic_clean), stringResource(R.string.path_recognition), "Android AEC")
    var mixerHeight by remember { mutableIntStateOf(0) }
    var echoHeight by remember { mutableIntStateOf(0) }
    val gap = 20.dp
    val arrow = 19.dp
    val across = Arrangement.spacedBy(gap)
    Column(Modifier.fillMaxWidth()) {
        Row(horizontalArrangement = across) {
            Box(Modifier.weight(1f)) { Lane(Icons.Default.VolumeUp, R.string.path_output, Mint, 30.dp) }
            Box(Modifier.weight(1f)) { Lane(Icons.Default.Mic, R.string.path_input, Sky, 30.dp) }
        }
        Row(Modifier.height(IntrinsicSize.Min), horizontalArrangement = across) {
            Column(Modifier.weight(1f).fillMaxHeight(), horizontalAlignment = Alignment.CenterHorizontally) {
                Stage(R.string.path_decoder, Mint, 120.dp, modifier = Modifier.weight(1.2f), icon = Icons.Default.GraphicEq) {
                    Small("Opus · 20 $ms")
                    if (testing) Small(stringResource(R.string.path_direct), Mint)
                    else if (path.fast && fast) {
                        Small(stringResource(R.string.path_refill))
                        Text("${path.reserveMs} $ms", color = Gold, fontWeight = FontWeight.Bold, fontSize = 19.sp)
                        CompactSlider(path.reserveMs, 2..40, Gold, enabled, R.string.path_refill) { change(path.copy(reserveMs = it)) }
                    } else Small("AudioTrack", Mint)
                }
                Down(Mint, arrow)
                Stage(R.string.path_mixer, Mint, 98.dp, modifier = Modifier.weight(1f).onSizeChanged { mixerHeight = it.height },
                    icon = Icons.Default.Tune) {
                    Scope(0, Mint)
                    val queued = output?.takeIf { it.fast }?.queued
                    Small(stringResource(R.string.path_queue) + " · " + (queued?.let { duration(it, 48000, ms) } ?: "—"), Mint)
                }
            }
            Stage(R.string.path_mic, Sky, 242.dp, modifier = Modifier.weight(1f).fillMaxHeight(), icon = Icons.Default.Mic) {
                PathChoice(R.string.path_source, profiles, path.input.ordinal, editable, Sky) {
                    change(path.copy(input = AudioPath.Mic.entries[it]))
                }
                if (input != null && !recorded) {
                    LinearProgressIndicator(progress = { (input.level + 60).coerceIn(0, 60) / 60f }, color = Sky,
                        trackColor = Glass, modifier = Modifier.fillMaxWidth())
                    Small("${input.level} dBFS", Sky)
                } else Scope(1, Sky)
                val backend = if (input == null) "" else if (input.fast) "AAudio · " else "AudioRecord · "
                Small(backend + stringResource(R.string.path_shared_input))
                DevicePeriod(if (input == null) null else 48000, input?.burst, Sky)
                Small("⇊ " + stringResource(R.string.path_drain), Sky)
            }
        }
        Box(Modifier.fillMaxWidth()) {
            Row(Modifier.height(IntrinsicSize.Min), horizontalArrangement = across) {
                Column(Modifier.weight(1f).fillMaxHeight(), horizontalAlignment = Alignment.CenterHorizontally) {
                    Down(Mint, arrow)
                    BufferPanel(Modifier.weight(1f), false, output?.buffer, output?.rate ?: 48000, recorded) {
                        if (path.fast && fast) {
                            val periods = listOf(auto) + (1..4).map { "$it " + stringResource(R.string.path_period_short) }
                            PathChoice(R.string.path_periods, periods, path.periods, editable, Mint) { change(path.copy(periods = it)) }
                        } else Small("AudioTrack · $auto")
                    }
                    Down(Mint, arrow)
                }
                Column(Modifier.weight(1f).fillMaxHeight(), horizontalAlignment = Alignment.CenterHorizontally) {
                    Down(Sky, arrow)
                    BufferPanel(Modifier.weight(1f), true, input?.buffer, 48000, recorded) {
                        if (!android && fast) {
                            val options = AudioPath.capacities.map { if (it == 0) "$auto · ${frames(AudioPath.DEFAULT_CAPACITY)}" else frames(it) }
                            PathChoice(R.string.path_requested, options, AudioPath.capacities.indexOf(path.inputCapacity).coerceAtLeast(0),
                                editable, Sky) { change(path.copy(inputCapacity = AudioPath.capacities[it])) }
                        } else Small("AudioRecord · $auto")
                    }
                    Down(Sky, arrow)
                }
            }
            if (echo) Canvas(Modifier.matchParentSize()) {
                val x = size.width / 2
                val upper = -mixerHeight * .5f
                val lower = size.height + echoHeight * .5f
                val half = gap.toPx() / 2
                val dash = PathEffect.dashPathEffect(floatArrayOf(4.dp.toPx(), 3.dp.toPx()))
                drawLine(Violet, Offset(x-half, upper), Offset(x, upper), 1.5.dp.toPx())
                drawLine(Violet, Offset(x, upper), Offset(x, lower), 1.5.dp.toPx(), pathEffect = dash)
                drawLine(Violet, Offset(x, lower), Offset(x+half, lower), 1.5.dp.toPx())
                for (sign in listOf(-1, 1)) drawLine(Violet, Offset(x+half-4.dp.toPx(), lower+sign*3.dp.toPx()),
                    Offset(x+half, lower), 1.5.dp.toPx())
            }
        }
        Row(Modifier.height(IntrinsicSize.Min), horizontalArrangement = across) {
            Stage(R.string.path_speaker, Mint, 310.dp, modifier = Modifier.weight(1f).fillMaxHeight(), icon = Icons.Default.Speaker) {
                PathChoice(R.string.path_output, listOf("AAudio", "AudioTrack"), if (fast) path.output.ordinal else 1, editable && fast, Mint) {
                    change(path.copy(output = AudioPath.Speaker.entries[it]))
                }
                PathSwitch(R.string.path_rate, path.fixedRate, editable && fast && path.fast) { change(path.copy(fixedRate = it)) }
                Scope(0, Mint)
                Small(when (output?.shared) {
                    null -> "—"
                    true -> stringResource(R.string.path_normal)
                    false -> stringResource(R.string.path_exclusive)
                })
                DevicePeriod(output?.rate, output?.burst, Mint)
            }
            Column(Modifier.weight(1f).fillMaxHeight(), horizontalAlignment = Alignment.CenterHorizontally) {
                val owner = when {
                    input?.systemEcho == true || (input == null && android) -> "Android"
                    !app && input?.systemEcho == null -> "—"
                    echo -> stringResource(R.string.path_from_mix)
                    else -> stringResource(R.string.path_off)
                }
                Stage(R.string.path_echo, Sky, 88.dp, path.stages and 1 != 0, enabled && app, { power(0) },
                    Modifier.weight(1f).onSizeChanged { echoHeight = it.height }) {
                    Scope(2, if (echo) Sky else Muted)
                    Small(owner, if (echo) Violet else Muted)
                }
                Down(Sky, arrow)
                val ns = current.stages and 2 != 0 && app
                Stage(R.string.path_post, Sky, 102.dp, path.stages and 2 != 0, enabled && app, { power(1) }, Modifier.weight(1.16f)) {
                    Scope(3, if (ns) Sky else Muted)
                    Small(if (ns) "Speex · +10 $ms" else stringResource(R.string.path_off), if (ns) Gold else Muted)
                }
                Down(Sky, arrow)
                val hf = current.stages and 4 != 0 && app
                Stage(R.string.path_hf, Sky, 88.dp, path.stages and 4 != 0, enabled && app, { power(2) }, Modifier.weight(1f)) {
                    Scope(4, if (hf) Sky else Muted)
                    Small(stringResource(if (hf) R.string.path_attenuation else R.string.path_off))
                }
            }
        }
        Row(horizontalArrangement = across) {
            Spacer(Modifier.weight(1f))
            Box(Modifier.weight(1f), contentAlignment = Alignment.Center) { Down(Sky, arrow) }
        }
    }
}

@Composable
private fun DevicePeriod(rate: Int?, burst: Int?, tint: Color) {
    val ms = stringResource(R.string.path_ms)
    Row(verticalAlignment = Alignment.CenterVertically) {
        Box(Modifier.weight(1f)) { Small(stringResource(R.string.path_frequency)) }
        Small(if (rate == null) "—" else stringResource(R.string.path_khz, java.text.DecimalFormat("0.###").format(rate / 1000.0)), Ink)
    }
    Column {
        Small(stringResource(R.string.path_burst))
        Small(if (rate == null || burst == null || burst <= 0) "—" else
            stringResource(R.string.path_frames, burst) + " · " + duration(burst.toLong(), rate, ms), tint)
    }
}

@Composable
private fun BufferPanel(modifier: Modifier, input: Boolean, buffer: AudioPath.Buffer?, rate: Int, recorded: Boolean,
                        choice: @Composable () -> Unit) {
    val ms = stringResource(R.string.path_ms)
    val tint = if (input) Sky else Mint
    val amount = buffer?.let { if (input) it.capacity else it.size }?.takeIf { it > 0 }
    val queued = buffer?.available
    val errors = buffer?.xruns?.takeIf { it >= 0 }
    Stage(if (input) R.string.path_in_buffer else R.string.path_out_buffer, tint, 252.dp,
        modifier = modifier, icon = Icons.Default.Layers) {
        Column(verticalArrangement = Arrangement.spacedBy(3.dp)) {
            Small(stringResource(if (input) R.string.path_requested else R.string.path_periods))
            choice()
        }
        Column {
            Text(when {
                amount == null -> "—"
                input -> frames(amount)
                else -> duration(amount.toLong(), rate, ms)
            }, color = tint, fontSize = 20.sp, lineHeight = 24.sp, fontWeight = FontWeight.Bold)
            Small(when {
                input -> stringResource(R.string.path_capacity_frames)
                amount != null -> stringResource(R.string.path_size_frames, amount)
                else -> stringResource(R.string.path_size)
            })
        }
        Column(Modifier.fillMaxWidth().background(Glass, RoundedCornerShape(8.dp)).padding(7.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(stringResource(if (input) R.string.path_unread else R.string.path_queued), Modifier.weight(1f),
                    fontSize = 11.sp, lineHeight = 14.sp, color = Muted)
                if (buffer != null) Text(stringResource(if (recorded) R.string.path_sample else R.string.path_now),
                    fontSize = 10.sp, lineHeight = 13.sp, color = if (recorded) Muted else tint)
            }
            val full = buffer?.capacity
            Box(Modifier.fillMaxWidth().height(5.dp).clip(RoundedCornerShape(4.dp)).background(Edge)) {
                if (queued != null && full != null && full > 0) {
                    Box(Modifier.fillMaxHeight().fillMaxWidth((queued.toFloat() / full).coerceIn(0f, 1f)).background(tint))
                }
            }
            Small(queued?.let { "${frames(it.toInt())} · ${duration(it, rate, ms)}" } ?: "—", tint)
        }
        Row(verticalAlignment = Alignment.CenterVertically) {
            Box(Modifier.weight(1f)) { Small(stringResource(if (input) R.string.path_overflow else R.string.path_underflow)) }
            Small(errors?.toString() ?: "—", if (errors == null) Muted else if (errors > 0) Gold else tint)
        }
    }
}

/** Пока движется ползунок, меняется только его подпись. Передаём в DataStore одну настройку при отпускании. */
@Composable
private fun VoiceSlider(title: Int, initial: Int, range: IntRange, unit: String, enabled: Boolean = true,
                        step: Int = 1, commit: (Int) -> Unit) {
    var value by remember(initial) { mutableIntStateOf(initial) }
    PathValue(stringResource(title), "$value $unit")
    Slider(value.toFloat(), { value = it.roundToInt() }, valueRange = range.first.toFloat()..range.last.toFloat(),
        steps = (range.last - range.first) / step - 1, enabled = enabled, onValueChangeFinished = { commit(value) },
        modifier = Modifier.fillMaxWidth().height(32.dp))
}

@Composable
private fun CommonControls(controls: VoiceControls) {
    val voice = controls.voice
    PathHint(R.string.shared_compressor_settings_hint)
    VoiceSlider(R.string.target_level, voice.targetLevelDb, -40..0, "dBFS") { controls.updateVoice(voice.copy(targetLevelDb = it)) }
    VoiceSlider(R.string.vad_max_gain, voice.vadMaxGainDb, 1..60, "dB") { controls.updateVoice(voice.copy(vadMaxGainDb = it)) }
    PathHint(R.string.shared_vad_compressor_hint)
}

@Composable
private fun NoiseControls(controls: VoiceControls) {
    val noise = controls.noise
    PathSwitch(R.string.path_speex, noise.enabled, !controls.savingNoise) { controls.updateNoise(noise.copy(enabled = it)) }
    VoiceSlider(R.string.noise_suppression_strength, noise.suppressDb, NoiseSuppressionSettings.MIN_DB..NoiseSuppressionSettings.MAX_DB,
        "dB", !controls.savingNoise && noise.enabled) { controls.updateNoise(noise.copy(suppressDb = it)) }
    PathHint(R.string.noise_suppression_hint)
}

@Composable
private fun MessageControls(controls: VoiceControls) {
    val voice = controls.voice
    val enabled = voice.compressorEnabled
    var gain by remember(voice.maxGainDb) { mutableIntStateOf(voice.maxGainDb) }
    var rise by remember(voice.riseRate) { mutableIntStateOf(voice.riseRate) }
    val ms = stringResource(R.string.path_ms)
    PathSwitch(R.string.path_record_gain, enabled, true) { controls.updateVoice(voice.copy(compressorEnabled = it)) }
    Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
        Dial(Modifier.weight(1f), R.string.path_gain, gain, 0..30, Gold, "dB", enabled,
            { controls.updateVoice(voice.copy(maxGainDb = gain)) }) { gain = it }
        Dial(Modifier.weight(1f), R.string.path_rise, rise, 2..10, Sky, stringResource(R.string.path_per_second), enabled,
            { controls.updateVoice(voice.copy(riseRate = rise)) }) { rise = it }
    }
    VoiceSlider(R.string.lookback_time, voice.lookbackMs, 50..500, ms, enabled, 10) { controls.updateVoice(voice.copy(lookbackMs = it)) }
    VoiceSlider(R.string.lookahead_time, voice.lookaheadMs, 20..500, ms, enabled, 10) { controls.updateVoice(voice.copy(lookaheadMs = it)) }
    PathSwitch(R.string.mic_stage_vad, voice.gainOnlyOnSpeech, enabled) { controls.updateVoice(voice.copy(gainOnlyOnSpeech = it)) }
    PathHint(R.string.compressor_gain_only_on_speech_hint)
}

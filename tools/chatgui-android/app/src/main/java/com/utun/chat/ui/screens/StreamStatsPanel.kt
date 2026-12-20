package com.utun.chat.ui.screens

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Checkbox
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.utun.chat.R
import com.utun.chat.data.*
import kotlinx.coroutines.delay
import java.util.Locale

@Composable
internal fun StreamStatsOption(checked: Boolean, change: (Boolean) -> Unit) {
    DropdownMenuItem(text = { Text(stringResource(R.string.stream_stats_show)) },
        trailingIcon = { Checkbox(checked, onCheckedChange = null) }, onClick = { change(!checked) })
}

/** Компактный счётчик локального превью. Новая камера начинает собственный интервал после первого подключения. */
@Composable
internal fun StreamPreviewFps(preview: StreamPreview, modifier: Modifier) {
    val state by preview.state.collectAsState()
    if (!state.active || state.failed) return
    var rate by remember(preview, state.format) { mutableStateOf("—") }
    LaunchedEffect(preview, state.format) {
        val frames = preview.stats.previewed
        var start = System.nanoTime()
        var previous = frames.get()
        while (true) {
            delay(1000)
            val now = System.nanoTime()
            val current = frames.get()
            rate = "%.1f".format((current - previous) * 1e9 / (now - start).coerceAtLeast(1L))
            LogManager.videoTrace("local preview output fps=$rate frames=${current - previous}")
            start = now; previous = current
        }
    }
    Text("$rate FPS", modifier.padding(6.dp).graphicsLayer().background(Color(0xDB0B131C), RoundedCornerShape(8.dp))
        .padding(horizontal = 8.dp, vertical = 4.dp), color = Color(0xFF85F2D2), fontSize = 12.sp, lineHeight = 16.sp,
        fontFamily = FontFamily.Monospace, maxLines = 1)
}

/** Частота активного режима экрана и число разных кадров за реальное время между обновлениями панели. */
@Composable
internal fun StreamStatsPanel(stats: StreamStats, modifier: Modifier, publishing: Boolean = false) {
    val view = LocalView.current
    var hz by remember(view) { mutableFloatStateOf(view.display?.mode?.refreshRate ?: 0f) }
    var fps by remember(stats) { mutableStateOf("—") }
    var sent by remember(stats) { mutableStateOf("—") }
    var frame by remember(stats) { mutableStateOf(stats.sample) }
    var stage by remember(stats) { mutableStateOf(stats.output) }
    LaunchedEffect(stats, view) {
        stats.enabled = true
        LogManager.addLog("INFO", "video", "statistics overlay active publishing=$publishing")
        try {
            var start = System.nanoTime()
            var shown = stats.shown.get()
            var published = stats.sent.get()
            while (true) {
                delay(1000)
                val now = System.nanoTime()
                val count = stats.shown.get()
                val total = stats.sent.get()
                fun rate(delta: Long) = "%.1f".format(delta * 1e9 / (now - start))
                hz = view.display?.mode?.refreshRate ?: 0f
                fps = rate(count - shown)
                if (publishing) sent = rate(total - published)
                stage = stats.output
                frame = stats.sample
                shown = count; published = total; start = now
            }
        } finally {
            stats.enabled = false
            LogManager.addLog("INFO", "video", "statistics overlay closed")
        }
    }
    val label = when (stage) {
        StreamStats.Output.COMMIT -> R.string.stream_stats_commit
        StreamStats.Output.TEXTURE -> R.string.stream_stats_texture
        StreamStats.Output.SUBMIT -> R.string.stream_stats_submit
        else -> R.string.stream_stats_video
    }
    val context = LocalContext.current
    val details = remember(frame, context) { frame?.let { timingText(it) { id -> context.getString(id) } } }
    Column(modifier.padding(6.dp).graphicsLayer().background(Color(0xDB0B131C), RoundedCornerShape(9.dp))
        .verticalScroll(rememberScrollState()).padding(horizontal = 10.dp, vertical = 7.dp)) {
        val output = if (publishing) "   ${stringResource(R.string.stream_stats_sent)} $sent" else ""
        Text("${stringResource(R.string.stream_stats_screen, hz)}   ${stringResource(label)} $fps FPS$output",
            color = Color(0xFF85F2D2), fontSize = 12.sp, lineHeight = 16.sp)
        val current = frame
        if (current != null) {
            val camera = current as? StreamFrameTrace.Frame
            val pts = camera?.ptsUs ?: (current as StreamViewerTrace.Frame).pts
            val origin = when {
                camera == null -> stringResource(R.string.stream_stats_first)
                camera.sensor > 0 -> stringResource(R.string.stream_stats_sensor)
                else -> "PTS"
            }
            Text(stringResource(R.string.stream_stats_frame, pts, origin), color = Color(0xFFBAD3E6), fontSize = 11.sp, lineHeight = 15.sp)
        }
        Text(details ?: stringResource(R.string.stream_stats_wait), color = Color.White,
            fontFamily = FontFamily.Monospace, fontSize = 11.sp, lineHeight = 14.sp)
    }
}

/** Форматируем только новую выборку. Прочерк означает, что для этого пути метка не получена. */
internal fun timingText(frame: DisplayTiming, text: (Int) -> String): String = buildString {
    val camera = frame as? StreamFrameTrace.Frame
    val viewer = frame as? StreamViewerTrace.Frame
    val start = viewer?.start ?: checkNotNull(camera).let { it.sensor.takeIf { ns -> ns > 0 } ?: it.ptsUs * 1000 }
    fun ms(t: Long, from: Long = start) = if (t <= 0 || from <= 0) "—" else "%.1f".format(Locale.getDefault(), (t - from) / 1e6)
    fun row(label: Int, values: List<String>) {
        append(text(label).padEnd(12))
        for (value in values) append(value.padStart(7))
        appendLine()
    }
    fun pair(a: Int, x: String, b: Int, y: String) {
        appendLine("${text(a)} $x   ${text(b)} $y")
    }
    val count = viewer?.lanes?.size ?: checkNotNull(camera).lanes.size
    if (count > 0) row(R.string.stream_stats_stripe, List(count) { "#${it + 1}" })
    if (viewer != null) {
        val lanes = viewer.lanes
        row(R.string.stream_stats_offer, lanes.map { ms(it.offer) })
        row(R.string.stream_stats_input, lanes.map { ms(it.input) })
        row(R.string.stream_stats_decoded, lanes.map { ms(it.decoded) })
        row(R.string.stream_stats_release, lanes.map { ms(it.release) })
        row(R.string.stream_stats_texture, lanes.map { ms(it.texture) })
        row(R.string.stream_stats_draw, lanes.map { ms(it.draw) })
        val last = if (lanes.all { it.offer > 0 }) lanes.maxOf { it.offer } else 0L
        val decoded = if (lanes.all { it.decoded > 0 }) lanes.maxOf { it.decoded } else 0L
        pair(R.string.stream_stats_last, ms(last), R.string.stream_stats_all, ms(decoded))
        pair(R.string.stream_stats_pts, if (viewer.waiting == 0L) "0" else ms(viewer.due, viewer.waiting),
            R.string.stream_stats_submit, ms(viewer.submit))
        appendLine("${text(R.string.stream_stats_after_last)} ${ms(frame.present, last)}")
        if (viewer.submit == 0L) appendLine(text(R.string.stream_stats_miss))
    } else if (camera != null) {
        val lanes = camera.lanes
        if (count > 0) {
            row(R.string.stream_stats_ready, lanes.map { ms(it.ready) })
            row(R.string.stream_stats_draw, lanes.map { ms(it.draw) })
            row(R.string.stream_stats_input, lanes.map { ms(it.input) })
            if (lanes.any { it.encoded > 0 }) {
                row(R.string.stream_stats_encoded, lanes.map { ms(it.encoded) })
                row(R.string.stream_stats_feed, lanes.map { ms(it.feed) })
                pair(R.string.stream_stats_encoded, if (lanes.all { it.encoded > 0 }) ms(lanes.maxOf { it.encoded }) else "—",
                    R.string.stream_stats_feed, if (lanes.all { it.feed > 0 }) ms(lanes.maxOf { it.feed }) else "—")
            }
        }
        pair(R.string.stream_stats_acquired, ms(camera.acquired), R.string.stream_stats_start, ms(camera.previewStart))
        pair(R.string.stream_stats_gpu, ms(camera.gpuReady), R.string.stream_stats_submit, ms(camera.submit))
        if (camera.texture > 0) appendLine("${text(R.string.stream_stats_texture)} ${ms(camera.texture)}")
    }
    pair(R.string.stream_stats_latch, ms(frame.latch), R.string.stream_stats_present, ms(frame.present))
    pair(R.string.stream_stats_to_latch, ms(frame.latch, viewer?.submit ?: camera?.submit ?: 0L),
        R.string.stream_stats_to_present, ms(frame.present, frame.latch))
}.trimEnd()

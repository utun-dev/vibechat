package com.utun.chat.ui.screens

import android.os.SystemClock
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.gestures.*
import androidx.compose.foundation.layout.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.*
import androidx.compose.ui.window.Popup
import androidx.compose.ui.window.PopupPositionProvider
import com.utun.chat.R
import com.utun.chat.data.FrameStrip
import com.utun.chat.data.JogDrag
import com.utun.chat.data.JogTicks
import com.utun.chat.data.LogManager
import com.utun.chat.data.VideoRemote
import com.utun.chat.data.VideoState
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.first
import java.util.Locale
import kotlin.math.abs
import kotlin.math.roundToInt

private fun clock(ms: Int) = String.format(Locale.ROOT, "%02d:%02d.%03d", ms / 60000, ms / 1000 % 60, ms % 1000)

private class Rail(val duration: Int, val center: Double, val frames: FrameStrip?, private val width: Float, private val pitch: Float,
                   private val scale: Int) {
    private val anchor = frames?.index(center) ?: 0.0
    fun x(ms: Double) = if (frames == null) width * ms.toFloat() / duration.coerceAtLeast(1)
        else width / 2 + ((frames.index(center + (ms - center) / scale) - anchor) * pitch).toFloat()
    fun x(ms: Int) = x(ms.toDouble())
    fun known(ms: Int) = frames == null || ms in frames.times.first()..frames.times.last()
    fun time(x: Float): Int = (frames?.time(anchor + (x - width / 2) / pitch)?.let { center + (it - center) * scale }
        ?: (x.toDouble() / width.coerceAtLeast(1f) * duration)).coerceIn(0.0, duration.toDouble()).roundToInt()
}

private data class MarkDrag(val from: Int, val to: Int, val jog: Boolean, val finger: Offset)

// Ответ edit содержит ревизию, а сами метки приходят позже, иногда несколькими страницами.
internal class PendingMarkMove(p: VideoState, from: Int, val to: Int, val seq: Long) {
    val marks = p.marks.map { if (it == from) to else it }
    fun waiting(p: VideoState) = p.seq < seq || p.marks.size < p.count
}

private class MarkTimePosition(val finger: Offset, val clearance: Int) : PopupPositionProvider {
    override fun calculatePosition(anchorBounds: IntRect, windowSize: IntSize, layoutDirection: LayoutDirection,
                                   popupContentSize: IntSize): IntOffset {
        val x = anchorBounds.left + finger.x.roundToInt() - popupContentSize.width / 2
        val y = anchorBounds.top + finger.y.roundToInt()
        val above = y - clearance - popupContentSize.height
        val top = if (above >= 0) above else y + clearance
        return IntOffset(x.coerceIn(0, (windowSize.width - popupContentSize.width).coerceAtLeast(0)),
            top.coerceIn(0, (windowSize.height - popupContentSize.height).coerceAtLeast(0)))
    }
}

@Composable
private fun MarkTime(drag: MarkDrag) {
    // Оставляем место для подушечки пальца даже при касании у края дорожки.
    val clearance = with(LocalDensity.current) { 36.dp.roundToPx() }
    Popup(popupPositionProvider = MarkTimePosition(drag.finger, clearance)) {
        Surface(shape = MaterialTheme.shapes.small, color = Color(0xFF18212A), shadowElevation = 4.dp) {
            Text(clock(drag.to), Modifier.padding(horizontal = 10.dp, vertical = 4.dp),
                color = MarkerGold, fontSize = 18.sp, fontWeight = FontWeight.Bold, maxLines = 1)
        }
    }
}

private data class Capture(val id: Long, val start: Double, val jog: Boolean, val value: Int?) {
    fun anchor(p: VideoState) = if (id == p.grab) p.anchor else start
    fun position(p: VideoState) = if (jog) (anchor(p) + (value ?: 0)).coerceIn(0.0, p.duration.toDouble()) else value!!.toDouble()
}

@Composable
internal fun VideoTimelines(p: VideoState, compact: Boolean, wide: Boolean, short: Boolean) {
    val trackHeight = if (short) 40.dp else 48.dp
    var scale by rememberSaveable { mutableIntStateOf(JogDrag.DefaultScale) }
    val ticks = remember(p.strip, scale) { JogTicks(p.strip, scale) }
    var jogWidth by remember { mutableIntStateOf(0) }
    var block by remember { mutableStateOf(0f..0f) }
    var trackTop by remember { mutableFloatStateOf(0f) }
    val pitchPx = with(LocalDensity.current) { 9.dp.toPx() }
    var now by remember { mutableLongStateOf(p.seen) }
    var held by remember { mutableStateOf<Capture?>(null) }
    var pending by remember { mutableStateOf<Pair<Long, Int>?>(null) }
    var dragging by remember(p.session, p.rev) { mutableStateOf<MarkDrag?>(null) }
    var sentMove by remember(p.session) { mutableStateOf<PendingMarkMove?>(null) }
    val move = sentMove?.takeIf { it.waiting(p) }
    LaunchedEffect(sentMove, move) {
        if (move == null && sentMove != null) {
            LogManager.videoDebug("Remote bookmark settled seq=${sentMove?.seq} rev=${p.rev} selected=${p.selected} count=${p.count}")
            sentMove = null
        }
    }
    var remove by remember(p.rev) { mutableStateOf<Int?>(null) }
    val current by rememberUpdatedState(p)
    // При торможении playing уже false, но лента движется до целевого кадра.
    LaunchedEffect(p.playing, p.speed == 0.0, p.ramp, p.coast != null) {
        while (p.coast != null || p.speed != 0.0 && (p.playing || p.ramp != null && now - p.seen < 400)) {
            withFrameMillis { now = SystemClock.elapsedRealtime() }
        }
    }
    LaunchedEffect(held?.id) {
        val capture = held ?: return@LaunchedEffect
        var sent: Int? = null
        var at = SystemClock.elapsedRealtime()
        while (true) {
            val next = held?.takeIf { it.id == capture.id } ?: break
            val tick = SystemClock.elapsedRealtime()
            val moved = sent != next.value
            if (moved || tick - at >= 300) {
                val op = if (moved) "move" else "hold"
                val seq = VideoRemote.command(current, op, next.position(current).roundToInt(), grab = capture.id,
                    delta = next.value.takeIf { next.jog && moved })
                if (seq != 0L) sent = next.value
                at = tick
            }
            delay(34)
        }
    }
    val position = held?.position(p) ?: pending?.takeIf { it.first > p.seq }?.second?.toDouble() ?: p.projected(now)
    val cursor by rememberUpdatedState(position)
    val radius = (jogWidth * scale / (2 * pitchPx)).roundToInt()
    val visibleRadius by rememberUpdatedState(radius)
    LaunchedEffect(p.slow) {
        if (!p.slow) return@LaunchedEffect
        var previous = cursor
        var last = SystemClock.elapsedRealtime()
        var missing = -1L
        while (true) {
            val tick = SystemClock.elapsedRealtime()
            val state = current
            val strip = state.strip
            val center = cursor
            val speed = when {
                held != null -> (center - previous) / (tick - last).coerceAtLeast(1)
                state.playing || state.coast != null -> state.speed
                else -> 0.0
            }
            previous = center
            last = tick
            val covered = strip?.covers(center) == true
            if (!covered && missing < 0) {
                missing = tick
                LogManager.videoDebug("Remote strip missing ms=$center speed=$speed scale=$scale " +
                    "range=${strip?.times?.first()}..${strip?.times?.last()}")
            } else if (covered && missing >= 0) {
                LogManager.videoDebug("Remote strip restored after=${tick - missing}ms center=$center frames=${strip?.times?.size}")
                missing = -1
            }
            val target = if (strip == null) center.roundToInt() else strip.request(center, visibleRadius, speed, state.duration)
            if (target != null) {
                VideoRemote.requestFrames(state, target)
                delay(if (speed != 0.0) 50 else 120)
            } else {
                val r = visibleRadius
                snapshotFlow { cursor != center || current.strip !== strip || visibleRadius != r }.first { it }
                delay(16)
            }
        }
    }
    val description = stringResource(R.string.mp3_remote_position)
    val framesLabel = stringResource(R.string.vr_frames)
    val marksLabel = stringResource(R.string.vr_bookmarks)
    @Composable fun Timeline(jog: Boolean) {
        val strip = if (jog) p.strip else null
        val ready = p.duration > 0 && (!jog || p.slow && strip != null)
        val label = if (jog) framesLabel else description
        fun rail(width: Int) = Rail(current.duration, cursor, if (jog) current.strip else null, width.toFloat(), pitchPx, scale)
        val panel = if (!jog) Modifier else Modifier.onGloballyPositioned {
            val top = it.positionInRoot().y
            block = top..top + it.size.height
        }.alpha(if (p.slow) 1f else .42f)
        Column(panel.fillMaxWidth().mp3Panel().padding(horizontal = 10.dp, vertical = if (short) 1.dp else 3.dp)) {
            Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween) {
                if (jog) {
                    Text(framesLabel, Modifier.weight(1f), maxLines = 1, overflow = TextOverflow.Ellipsis,
                        fontWeight = FontWeight.Medium, fontSize = 15.sp)
                    Text(stringResource(R.string.vr_frame, (if (p.exact) "" else "≈") + p.frame),
                        color = Mp3PanelSkin.Muted, fontSize = 13.sp, maxLines = 1)
                    Text("×$scale", Modifier.padding(start = 8.dp), color = Mp3PanelSkin.Signal, fontSize = 15.sp, fontWeight = FontWeight.Bold)
                } else {
                    Text(clock(position.roundToInt()), color = Mp3PanelSkin.Signal, fontSize = if (wide) 19.sp else 24.sp, fontWeight = FontWeight.Bold)
                    Text(clock(p.duration), color = Mp3PanelSkin.Muted, fontSize = if (wide) 14.sp else 16.sp)
                }
            }
            val track = if (!jog) Modifier else Modifier.onGloballyPositioned {
                jogWidth = it.size.width
                trackTop = it.positionInRoot().y
            }
            Canvas(track.fillMaxWidth().height(trackHeight)
                .semantics { contentDescription = label; if (!ready) disabled() }
                .pointerInput(jog, ready, p.mode, p.rejected, pitchPx) {
                    if (!ready) return@pointerInput
                    awaitEachGesture {
                        val down = awaitFirstDown()
                        if (held != null || dragging != null) return@awaitEachGesture
                        down.consume()
                        val view = rail(size.width)
                        val kind = if (jog) "jog" else "seek"
                        val id = VideoRemote.command(current, "begin", view.center.roundToInt(), kind = kind)
                        if (id == 0L) return@awaitEachGesture
                        val motion = view.frames?.let { JogDrag(it, scale, view.duration) }
                        val initial = Capture(id, view.center, jog, if (jog) null else view.time(down.position.x))
                        held = initial
                        LogManager.videoDebug("Remote $kind grab=$id phone=${view.center} speed=${current.speed} scale=$scale")
                        try {
                            while (true) {
                                val change = awaitPointerEvent().changes.firstOrNull { it.id == down.id } ?: break
                                val dx = down.position.x - change.position.x
                                val value = if (motion == null) view.time(change.position.x) else {
                                    val slop = viewConfiguration.touchSlop
                                    val delta = motion.move(dx, pitchPx, slop, initial.anchor(current))
                                    val y = trackTop + change.position.y
                                    val outside = y.coerceIn(block) - y
                                    val zoom = motion.zoom(dx, outside, slop, 48.dp.toPx())
                                    if (zoom != scale) {
                                        LogManager.videoDebug("Remote jog grab=$id scale=$scale->$zoom outside=${outside}px delta=$delta")
                                        scale = zoom
                                    }
                                    delta
                                }
                                held = initial.copy(value = value)
                                LogManager.videoTrace { "Remote $kind grab=$id dx=$dx value=$value scale=$scale target=${held?.position(current)}" }
                                change.consume()
                                if (!change.pressed) break
                            }
                        } finally {
                            held?.let {
                                val ms = it.position(current).roundToInt()
                                val end = VideoRemote.command(current, "end", ms, grab = id, delta = it.value.takeIf { jog })
                                pending = if (it.value == null || end == 0L) null else end to ms
                                LogManager.videoDebug("Remote $kind release grab=$id end=$end value=${it.value} ms=$ms")
                            }
                            held = null
                        }
                    }
                }) {
                val view = rail(size.width.toInt())
                val y = size.height * .6f
                if (!jog) {
                    val stroke = 5.dp.toPx()
                    fun line(a: Float, b: Float, color: Color, h: Float = stroke) =
                        drawLine(color, Offset(a, y), Offset(b, y), h, StrokeCap.Round)
                    line(0f, size.width, Mp3PanelSkin.Frame)
                    if (p.stop > p.start) line(view.x(p.start), view.x(p.stop), Color(0xFF799BB5), stroke + 3.dp.toPx())
                    val x = view.x(position.roundToInt())
                    line(0f, x, Mp3PanelSkin.Signal)
                    p.keys?.forEachIndexed { i, byte ->
                        if (byte.toInt() != 0) for (bit in 0..7) if ((byte.toInt() and (1 shl bit)) != 0) {
                            val k = size.width * (i * 8 + bit) / 2048f
                            drawLine(Mp3PanelSkin.Muted, Offset(k, y - 15.dp.toPx()), Offset(k, y - 7.dp.toPx()), 1.dp.toPx())
                        }
                    }
                    drawCircle(Color.White, 7.dp.toPx(), Offset(x, y))
                } else {
                    val count = if (strip == null) radius else maxOf(radius,
                        abs(strip.index(view.time(0f).toDouble()) - strip.index(position)).toInt(),
                        abs(strip.index(view.time(size.width).toDouble()) - strip.index(position)).toInt()).coerceAtMost(1024)
                    for (i in strip?.ticks(position, count + 1) ?: (-count..count)) {
                        val tick = ticks[i] ?: continue
                        val x = if (strip == null) center.x + i * pitchPx / scale else view.x(strip.time(i.toDouble()))
                        if (x in 0f..size.width) {
                            val key = tick == JogTicks.Kind.Key
                            val h = (if (key) 27 else if (tick == JogTicks.Kind.Major) 20 else 13).dp.toPx()
                            drawLine(if (key) Mp3PanelSkin.Signal else Mp3PanelSkin.Muted,
                                Offset(x, y - h * .5f), Offset(x, y + h * .5f), (if (key) 3 else 1).dp.toPx())
                        }
                    }
                    drawLine(Color.White, Offset(center.x, 6.dp.toPx()), Offset(center.x, size.height), 2.dp.toPx())
                    drawPath(Path().apply {
                        moveTo(center.x - 6.dp.toPx(), 0f)
                        lineTo(center.x + 6.dp.toPx(), 0f)
                        lineTo(center.x, 9.dp.toPx())
                        close()
                    }, Color.White)
                }
            }
            if (jog && !compact) Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
                val view = rail(jogWidth)
                val half = (jogWidth / 2f - with(LocalDensity.current) { 30.dp.toPx() }).coerceAtLeast(0f)
                for (offset in listOf(-half, 0f, half)) {
                    val text = if (strip == null) "—" else clock(view.time(jogWidth / 2f + offset))
                    Text(text, fontSize = 12.sp, color = if (offset == 0f) Color.White else Mp3PanelSkin.Muted)
                }
            }
            val editable = ready && move == null && p.marks.size == p.count && (!jog || strip?.covers(position) == true)
            fun hit(view: Rail, x: Float, radius: Float): Int? =
                current.marks.minByOrNull { abs(view.x(it) - x) }?.takeIf { view.known(it) && abs(view.x(it) - x) <= radius }
            Box {
                Canvas(Modifier.fillMaxWidth().height(trackHeight).semantics { contentDescription = "$marksLabel · $label" }
                    .pointerInput(editable, p.session, p.rev, jog, scale, pitchPx) {
                        if (!editable) return@pointerInput
                        var view = rail(size.width)
                        val radius = 20.dp.toPx()
                        detectTapGestures(
                            onPress = { view = rail(size.width) },
                            onTap = { point -> hit(view, point.x, radius)?.let { VideoRemote.command(current, "select", it) } },
                            onDoubleTap = { point ->
                                val ms = view.time(point.x)
                                if (hit(view, point.x, radius) == null && view.known(ms)) VideoRemote.command(current, "edit", ms)
                            },
                            onLongPress = { point -> remove = hit(view, point.x, radius) }
                        )
                    }.pointerInput(editable, p.session, p.rev, jog, scale, pitchPx) {
                        if (!editable) return@pointerInput
                        awaitEachGesture {
                            val down = awaitFirstDown(requireUnconsumed = false)
                            if (dragging != null || held != null) return@awaitEachGesture
                            val view = rail(size.width)
                            val from = hit(view, down.position.x, 20.dp.toPx()) ?: return@awaitEachGesture
                            val delta = down.position.x - view.x(from)
                            val start = awaitTouchSlopOrCancellation(down.id) { change, _ -> change.consume() } ?: return@awaitEachGesture
                            fun preview(point: Offset) = MarkDrag(from, view.time(point.x - delta), jog, point)
                            try {
                                dragging = preview(start.position)
                                LogManager.videoDebug("Remote bookmark drag from=$from jog=$jog selected=${current.selected}")
                                val done = drag(start.id) { change ->
                                    dragging = preview(change.position)
                                    change.consume()
                                }
                                val to = dragging?.to
                                if (done && to != null && to != from && view.known(to)) {
                                    val state = current
                                    val seq = VideoRemote.command(state, "edit", to, from)
                                    if (seq != 0L && to !in state.marks) sentMove = PendingMarkMove(state, from, to, seq)
                                    LogManager.videoDebug("Remote bookmark release from=$from to=$to seq=$seq rev=${state.rev}")
                                }
                            } finally { dragging = null }
                        }
                    }) {
                    val view = rail(size.width.toInt())
                    drawLine(Mp3PanelSkin.Frame, Offset(0f, center.y), Offset(size.width, center.y), 3.dp.toPx(), StrokeCap.Round)
                    if (!ready) return@Canvas
                    fun marker(ms: Int, chosen: Boolean) {
                        if (!view.known(ms)) return
                        val x = view.x(ms)
                        if (x !in 0f..size.width) return
                        val w = 10.dp.toPx()
                        val y = center.y
                        val shape = Path().apply {
                            moveTo(x, y - w * 1.25f)
                            lineTo(x + w, y - w * .4f)
                            lineTo(x + w, y + w)
                            lineTo(x - w, y + w)
                            lineTo(x - w, y - w * .4f)
                            close()
                        }
                        drawPath(shape, if (chosen) MarkerGold else Mp3PanelSkin.Selection)
                        drawPath(shape, if (chosen) Color(0xFFFFDE93) else Mp3PanelSkin.Muted,
                            style = androidx.compose.ui.graphics.drawscope.Stroke(1.dp.toPx()))
                    }
                    val active = dragging
                    val selected = active?.to ?: move?.to ?: p.selected
                    for (ms in move?.marks ?: p.marks) if (ms != active?.from && ms != selected) marker(ms, false)
                    if (selected >= 0) marker(selected, true)
                }
                dragging?.takeIf { it.jog == jog }?.let { MarkTime(it) }
            }
        }
    }
    PanelPair(wide, { Timeline(false) }, { Timeline(true) })
    remove?.let { ms ->
        AlertDialog(onDismissRequest = { remove = null }, title = { Text(stringResource(R.string.vr_remove, clock(ms))) },
            confirmButton = { TextButton(onClick = { VideoRemote.command(p, "edit", -1, ms); remove = null }) {
                Text(stringResource(R.string.delete))
            } }, dismissButton = { TextButton(onClick = { remove = null }) { Text(stringResource(R.string.cancel)) } })
    }
}

package com.utun.chat.ui.screens

import android.os.SystemClock
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.VolumeUp
import androidx.compose.material3.Icon
import androidx.compose.material3.Surface
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.ProgressBarRangeInfo
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.progressBarRangeInfo
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.setProgress
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay
import kotlin.math.roundToInt

internal val Mp3PanelShape = RoundedCornerShape(6.dp)
internal object Mp3PanelSkin {
    val Case = Color(0xFF16212E)
    val Well = Color(0xFF101923)
    val Field = Color(0xFF202C3B)
    val Frame = Color(0xFF3A526A)
    val Text = Color(0xFFE2ECF5)
    val Muted = Color(0xFFA8BACC)
    val Signal = Color(0xFF79D7EA)
    val Active = Color(0xFF183541)
    val Selection = Color(0xFF25485C)
}

internal fun Modifier.mp3Panel(color: Color = Mp3PanelSkin.Well) =
    clip(Mp3PanelShape).background(color).border(1.dp, Mp3PanelSkin.Frame, Mp3PanelShape)

@Composable
internal fun Mp3PanelKey(icon: ImageVector, label: String, onClick: () -> Unit, modifier: Modifier = Modifier,
    enabled: Boolean = true, accent: Boolean = false, primary: Boolean = false) {
    val tint = when { !enabled -> Mp3PanelSkin.Muted.copy(alpha = 0.45f); accent || primary -> Mp3PanelSkin.Signal; else -> Mp3PanelSkin.Text }
    val edge = if (enabled && primary) Mp3PanelSkin.Signal.copy(alpha = 0.65f) else Mp3PanelSkin.Frame
    val background = when { !enabled -> Mp3PanelSkin.Well; primary -> Mp3PanelSkin.Active; else -> Mp3PanelSkin.Field }
    Surface(onClick = onClick, enabled = enabled, modifier = modifier.semantics { role = Role.Button }, shape = Mp3PanelShape,
        color = background, contentColor = tint, border = BorderStroke(1.dp, edge)) {
        Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
            Icon(icon, label, Modifier.size(if (primary) 46.dp else 27.dp))
        }
    }
}

/** Одна шкала громкости для пульта и слушателя. Сетевой preview нужен только пульту. */
@Composable
internal fun Mp3VolumeControl(value: Int, description: String, modifier: Modifier = Modifier,
    onMove: (Int) -> Unit, onPreview: ((Int) -> Unit)? = null, onCommit: (Int) -> Unit) {
    Row(modifier.mp3Panel().padding(horizontal = 6.dp), verticalAlignment = Alignment.CenterVertically) {
        Icon(Icons.AutoMirrored.Filled.VolumeUp, null, Modifier.size(16.dp), tint = Mp3PanelSkin.Muted)
        LiveMp3Slider(value = value.toFloat(), maximum = 100, description = description, modifier = Modifier.weight(1f), compact = true,
            onMove = onMove, onPreview = onPreview, onCommit = onCommit)
    }
}

/** Абсолютная шкала с немедленным нажатием, coalescing быстрых движений и отдельным отпусканием. */
@Composable
internal fun LiveMp3Slider(value: Float, maximum: Int, description: String, modifier: Modifier = Modifier,
    enabled: Boolean = true, keepAlive: Boolean = false, compact: Boolean = false,
    onMove: (Int) -> Unit, onPreview: ((Int) -> Unit)? = null, onCommit: (Int) -> Unit) {
    val move by rememberUpdatedState(onMove)
    val preview by rememberUpdatedState(onPreview)
    val commit by rememberUpdatedState(onCommit)
    var held by remember { mutableStateOf<Int?>(null) }
    var sent by remember { mutableIntStateOf(-1) }
    var sentAt by remember { mutableLongStateOf(0L) }
    val thumb = with(LocalDensity.current) { (if (compact) 4.dp else 6.dp).toPx() }
    fun sendPreview(next: Int) {
        val send = preview ?: return
        sent = next; sentAt = SystemClock.elapsedRealtime(); send(next)
    }

    LaunchedEffect(held != null, onPreview != null) {
        if (held == null || preview == null) return@LaunchedEffect
        while (true) {
            delay(33)
            val next = held ?: break
            if (next != sent || (keepAlive && SystemClock.elapsedRealtime() - sentAt >= 300)) sendPreview(next)
        }
    }
    Canvas(modifier.height(if (compact) 48.dp else 44.dp).semantics {
        contentDescription = description
        progressBarRangeInfo = ProgressBarRangeInfo(value, 0f..maximum.toFloat())
        if (!enabled) disabled()
        else setProgress { requested ->
            val next = requested.roundToInt().coerceIn(0, maximum)
            move(next); commit(next); true
        }
    }.pointerInput(enabled, maximum, thumb) {
        if (!enabled) return@pointerInput
        fun position(x: Float): Int = (((x - thumb) / (size.width - 2 * thumb).coerceAtLeast(1f)).coerceIn(0f, 1f) * maximum).roundToInt()
        awaitEachGesture {
            val down = awaitFirstDown()
            down.consume()
            var next = position(down.position.x)
            held = next; move(next); sendPreview(next)
            try {
                while (true) {
                    val pointer = awaitPointerEvent().changes.firstOrNull { it.id == down.id } ?: break
                    val updated = position(pointer.position.x)
                    if (updated != next) { next = updated; held = updated; move(updated) }
                    pointer.consume()
                    if (!pointer.pressed) break
                }
            } finally {
                held = null; commit(next)
            }
        }
    }) {
        val y = size.height / 2f
        val x = thumb + (size.width - 2 * thumb).coerceAtLeast(0f) * ((held ?: value).toFloat() / maximum).coerceIn(0f, 1f)
        val accent = if (enabled) Mp3PanelSkin.Signal else Mp3PanelSkin.Signal.copy(alpha = 0.35f)
        val stroke = (if (compact) 2.dp else 3.dp).toPx()
        drawLine(Mp3PanelSkin.Frame, Offset(thumb, y), Offset(size.width - thumb, y), stroke, StrokeCap.Round)
        drawLine(accent, Offset(thumb, y), Offset(x, y), stroke, StrokeCap.Round)
        drawCircle(accent, thumb, Offset(x, y))
    }
}

package com.utun.chat.ui.screens

import android.os.SystemClock
import androidx.compose.foundation.MutatePriority
import androidx.compose.foundation.gestures.FlingBehavior
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.PointerId
import androidx.compose.ui.input.pointer.PointerInputScope
import androidx.compose.ui.input.pointer.changedToDownIgnoreConsumed
import androidx.compose.ui.input.pointer.util.VelocityTracker
import androidx.compose.ui.input.pointer.util.addPointerInputChange
import com.utun.chat.data.LogManager
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.launch
import kotlin.math.abs

private class SecondaryTouch(val id: PointerId, val start: Offset, val startedAt: Long, val track: String?) {
    val velocity = VelocityTracker()
    var leftTapArea = false
    var scrolling = false
}

/** Первый палец держит группу, второй либо меняет выделение тапом, либо прокручивает список. */
internal suspend fun PointerInputScope.playlistGestures(
    list: LazyListState, edge: Float, fling: FlingBehavior, trackAt: (Offset) -> String?, selection: () -> Set<String>,
    onSelection: (Set<String>) -> Unit, onDrag: (Float?) -> Unit, onDrop: (Set<String>, Float) -> Unit,
) = coroutineScope {
    awaitEachGesture {
        val pass = PointerEventPass.Initial
        val first = awaitFirstDown(requireUnconsumed = false, pass = pass)
        val primaryTrack = trackAt(first.position) ?: return@awaitEachGesture
        val slop = viewConfiguration.touchSlop
        val hold = viewConfiguration.longPressTimeoutMillis
        val longPressAt = first.uptimeMillis + hold
        var selected = selection()
        var owned = false
        var released = false
        var dragging = false
        var targeted = false
        var secondaryMode = false
        var primaryPosition = first.position
        var dragStart = primaryPosition
        var secondary: SecondaryTouch? = null
        var scrollJob: Job? = null
        var input: Channel<Float>? = null
        var flingVelocity = 0f

        fun stopScroll() {
            scrollJob?.cancel(); scrollJob = null
            input?.cancel(); input = null
        }

        fun startEdgeScroll() {
            if (!targeted || secondaryMode || secondary != null || scrollJob != null) return
            scrollJob = launch {
                list.scroll(MutatePriority.UserInput) {
                    while (true) withFrameNanos {
                        val viewport = list.layoutInfo
                        val up = ((viewport.viewportStartOffset + edge - primaryPosition.y) / edge).coerceIn(0f, 1f)
                        val down = ((primaryPosition.y - viewport.viewportEndOffset + edge) / edge).coerceIn(0f, 1f)
                        if (up > 0f || down > 0f) scrollBy((down - up) * edge / 2f)
                    }
                }
            }
        }

        fun toggle(touch: SecondaryTouch) {
            val track = touch.track ?: return
            selected = when {
                track == primaryTrack -> selected + primaryTrack
                track in selected -> (selected - track) + primaryTrack
                else -> selected + primaryTrack + track
            }
            onSelection(selected)
            LogManager.addLog("DEBUG", "MP3 remote", "Playlist touch primary=$primaryTrack track=$track selected=${track in selected} count=${selected.size}")
        }

        fun liftSecondary(touch: SecondaryTouch, now: Long) {
            if (touch.scrolling) {
                flingVelocity = -touch.velocity.calculateVelocity().y
                input?.close(); input = null
                LogManager.addLog("DEBUG", "MP3 remote", "Playlist scroll released velocity=$flingVelocity")
            } else if (!touch.leftTapArea && now - touch.startedAt < hold) toggle(touch)
            secondary = null
            startEdgeScroll()
        }

        try {
            var event = currentEvent
            while (true) {
                val primary = event.changes.firstOrNull { it.id == first.id } ?: break
                // ACTION_CANCEL поступает как уже поглощённое отпускание. После захвата реальные события ещё не поглощены на Initial.
                if (!primary.pressed && primary.isConsumed) break
                primaryPosition = primary.position
                val next = event.changes.firstOrNull { it.id != first.id && it.changedToDownIgnoreConsumed() }
                if (secondary == null && next != null && primary.pressed) {
                    secondary = SecondaryTouch(next.id, next.position, next.uptimeMillis, trackAt(next.position))
                    owned = true
                    stopScroll()
                }
                if (owned) event.changes.forEach { it.consume() }

                if (dragging) {
                    if (!targeted && (primaryPosition - dragStart).getDistance() > slop) targeted = true
                    onDrag(primaryPosition.y)
                    startEdgeScroll()
                } else if ((primaryPosition - first.position).getDistance() > slop) break

                secondary?.let { touch ->
                    val pointer = event.changes.firstOrNull { it.id == touch.id } ?: return@let
                    val delta = pointer.position - touch.start
                    if (delta.getDistance() > slop) touch.leftTapArea = true
                    touch.velocity.addPointerInputChange(pointer)
                    if (pointer.pressed && dragging && !touch.scrolling && abs(delta.y) > slop && abs(delta.y) >= abs(delta.x)) {
                        touch.scrolling = true; secondaryMode = true; targeted = true; flingVelocity = 0f
                        val steps = Channel<Float>(Channel.UNLIMITED)
                        input = steps
                        scrollJob = launch {
                            val firstRow = list.firstVisibleItemIndex
                            var applied = 0f
                            try {
                                list.scroll(MutatePriority.UserInput) {
                                    for (step in steps) applied += scrollBy(step)
                                    with(fling) { this@scroll.performFling(flingVelocity) }
                                }
                            } finally {
                                LogManager.addLog("DEBUG", "MP3 remote", "Playlist scroll ended applied=$applied rows=$firstRow..${list.firstVisibleItemIndex}")
                            }
                        }
                        LogManager.addLog("DEBUG", "MP3 remote", "Playlist secondary scroll started")
                        steps.trySend(-delta.y)
                    } else if (touch.scrolling && pointer.position.y != pointer.previousPosition.y) {
                        input?.trySend(pointer.previousPosition.y - pointer.position.y)
                    }
                    if (!pointer.pressed || (!primary.pressed && !dragging)) liftSecondary(touch, pointer.uptimeMillis)
                }

                if (!primary.pressed) {
                    stopScroll(); released = true
                    if (dragging && targeted) onDrop(selected, primaryPosition.y)
                    break
                }
                val arrived = if (dragging) awaitPointerEvent(pass)
                    else withTimeoutOrNull((longPressAt - SystemClock.uptimeMillis()).coerceAtLeast(1L)) { awaitPointerEvent(pass) }
                if (arrived != null) { event = arrived; continue }
                if (primaryTrack !in selected) { selected = setOf(primaryTrack); onSelection(selected) }
                owned = true; dragging = true; dragStart = primaryPosition
                onDrag(primaryPosition.y)
                LogManager.addLog("DEBUG", "MP3 remote", "Playlist drag started track=$primaryTrack selected=${selected.size}")
                event = awaitPointerEvent(pass)
            }
        } finally {
            stopScroll()
            if (dragging) onDrag(null)
            if (owned && !released) LogManager.addLog("DEBUG", "MP3 remote", "Playlist gesture cancelled selected=${selected.size}")
        }

        // Оставшийся вспомогательный палец не становится новым основным и не порождает клик.
        if (owned) while (currentEvent.changes.any { it.pressed }) awaitPointerEvent(pass).changes.forEach { it.consume() }
    }
}

package com.utun.chat.ui.screens

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size

/** UI-состояние файла/live: scale=minimum..4, offset — px относительно центра viewport.
 * transform получает конечные centroid/pan в px и положительный factor; video/viewport — конечные неотрицательные размеры.
 * Масштаб сохраняет точку под пальцами; constrain повторно ограничивает края при изменении размеров/поворота.
 */
internal class VideoZoomState {
    private var minimum = 1f
    private var atMinimum = false
    var scale by mutableStateOf(1f)
        private set
    var offset by mutableStateOf(Offset.Zero)
        private set

    fun transform(centroid: Offset, pan: Offset, factor: Float, video: Size, viewport: Size) {
        val next = (scale * factor).coerceIn(minimum, 4f)
        if (factor != 1f) atMinimum = next == minimum && factor < 1f
        val ratio = next / scale
        val relative = centroid - Offset(viewport.width / 2f, viewport.height / 2f)
        offset = offset * ratio + relative * (1f - ratio) + pan
        scale = next
        constrain(video, viewport)
    }

    fun constrain(video: Size, viewport: Size, minScale: Float = minimum) {
        minimum = minScale
        scale = if (atMinimum) minimum else scale.coerceAtLeast(minimum)
        val x = ((video.width * scale - viewport.width) / 2f).coerceAtLeast(0f)
        val y = ((video.height * scale - viewport.height) / 2f).coerceAtLeast(0f)
        offset = Offset(offset.x.coerceIn(-x, x), offset.y.coerceIn(-y, y))
    }
}

/** Зона видео после вычета панелей. Размеры в пикселях внутри уже учтённых системных отступов. */
internal fun fileMinimumScale(video: Size, viewport: Size, side: Float, top: Float, bottom: Float): Float {
    if (video.width <= 0f || video.height <= 0f || viewport.width <= side || viewport.height <= top + bottom) return 1f
    return minOf(1f, (viewport.width - side) / video.width, (viewport.height - top - bottom) / video.height)
}

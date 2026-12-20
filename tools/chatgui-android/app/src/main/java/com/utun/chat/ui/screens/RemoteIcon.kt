package com.utun.chat.ui.screens

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.rotate
import androidx.compose.ui.graphics.drawscope.scale
import androidx.compose.ui.graphics.drawscope.translate
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp

/** Пульт с клавишей питания, кольцом навигации и клавиатурой. Буква остаётся вертикальной. */
@Composable
internal fun RemoteIcon(letter: String, description: String, tint: Color) {
    Canvas(Modifier.size(36.dp).semantics { contentDescription = description }) {
        scale(size.width / 36f, pivot = Offset.Zero) {
            val ink = Mp3PanelSkin.Well
            val key = Mp3PanelSkin.Text
            rotate(28f, pivot = Offset(14f, 18f)) {
                drawRoundRect(tint, Offset(6.5f, 1f), Size(15f, 34f), CornerRadius(5f))
                drawRoundRect(ink, Offset(7.9f, 2.4f), Size(12.2f, 31.2f), CornerRadius(3.7f))
                drawCircle(Color(0xFFFF6464), 1.8f, Offset(11.4f, 6.2f))
                drawLine(key, Offset(15.7f, 6.2f), Offset(17.5f, 6.2f), 1.7f, StrokeCap.Round)
                drawCircle(key, 4f, Offset(14f, 14f), style = Stroke(1.7f))
                drawCircle(tint, 1.9f, Offset(14f, 14f))
                for (y in listOf(22f, 25.7f)) {
                    for (x in listOf(10.5f, 14f, 17.5f)) drawCircle(key, 1.1f, Offset(x, y))
                }
                for (x in listOf(10.5f, 15.5f)) drawLine(tint, Offset(x, 29.8f), Offset(x + 2f, 29.8f), 2f, StrokeCap.Round)
            }

            translate(25.5f, 25.5f) {
                drawCircle(ink, 9.1f, Offset.Zero)
                drawCircle(tint, 7.8f, Offset.Zero)
                val apex = if (letter == "A") -4f else 4f
                for (x in listOf(-3.6f, 3.6f)) drawLine(ink, Offset(x, -apex), Offset(0f, apex), 2.2f, StrokeCap.Round)
                if (letter == "A") drawLine(ink, Offset(-2.5f, 1.6f), Offset(2.5f, 1.6f), 1.9f)
            }
        }
    }
}

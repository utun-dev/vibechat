package com.utun.chat.ui.screens

import android.app.Activity
import android.content.ContextWrapper
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.platform.LocalContext
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.utun.chat.data.LogManager

/** Immersive-режим viewer без смены ориентации; возвращает прежнюю видимость обеих панелей и поведение swipe.
 * Вызывающий экран должен быть единственным владельцем fullscreen окна. identity — диагностическое имя без секретов. */
@Composable
internal fun ViewerFullscreenWindow(identity: String) {
    val context = LocalContext.current
    val activity = remember(context) {
        generateSequence(context) { (it as? ContextWrapper)?.baseContext }.filterIsInstance<Activity>().firstOrNull()
    }
    DisposableEffect(activity, identity) {
        val window = activity?.window
        val controller = window?.let { WindowCompat.getInsetsController(it, it.decorView) }
        val insets = window?.let { ViewCompat.getRootWindowInsets(it.decorView) }
        val statusVisible = insets?.isVisible(WindowInsetsCompat.Type.statusBars()) ?: true
        val navigationVisible = insets?.isVisible(WindowInsetsCompat.Type.navigationBars()) ?: true
        val behavior = controller?.systemBarsBehavior
        if (controller != null) try {
            controller.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            controller.hide(WindowInsetsCompat.Type.systemBars())
            LogManager.addLog("INFO", "Viewer", "Fullscreen entered viewer=$identity")
        } catch (e: Exception) {
            LogManager.addLog("ERROR", "Viewer", "Cannot enter fullscreen viewer=$identity: $e")
        }
        onDispose {
            if (controller != null && behavior != null) {
                val restore: List<Pair<String, () -> Unit>> = listOf(
                    "behavior" to { controller.systemBarsBehavior = behavior },
                    "status" to {
                        if (statusVisible) controller.show(WindowInsetsCompat.Type.statusBars())
                        else controller.hide(WindowInsetsCompat.Type.statusBars())
                    },
                    "navigation" to {
                        if (navigationVisible) controller.show(WindowInsetsCompat.Type.navigationBars())
                        else controller.hide(WindowInsetsCompat.Type.navigationBars())
                    }
                )
                var failures = 0
                for ((part, action) in restore) try { action() } catch (e: Exception) {
                    failures++
                    LogManager.addLog("ERROR", "Viewer", "Window restore failed viewer=$identity part=$part: $e")
                }
                if (failures == 0) LogManager.addLog("INFO", "Viewer", "Window restored viewer=$identity")
            }
        }
    }
}

/** Временный запрос окна. Выбираем максимальную частоту, не меняя разрешение дисплея. */
@Composable
internal fun VideoRefreshRate() {
    val context = LocalContext.current
    DisposableEffect(context) {
        val activity = generateSequence(context) { (it as? ContextWrapper)?.baseContext }.filterIsInstance<Activity>().firstOrNull()
        val window = activity?.window ?: return@DisposableEffect onDispose {}
        val display = activity.windowManager.defaultDisplay
        val current = display.mode
        val mode = display.supportedModes.filter {
            it.physicalWidth == current.physicalWidth && it.physicalHeight == current.physicalHeight
        }.maxByOrNull { it.refreshRate } ?: return@DisposableEffect onDispose {}
        val attrs = window.attributes
        val previousId = attrs.preferredDisplayModeId
        val previousRate = attrs.preferredRefreshRate
        attrs.preferredDisplayModeId = mode.modeId
        attrs.preferredRefreshRate = mode.refreshRate
        window.attributes = attrs
        LogManager.addLog("INFO", "video", "display requestedHz=${mode.refreshRate} beforeHz=${current.refreshRate} mode=${mode.modeId}")
        val report = Runnable { LogManager.addLog("INFO", "video", "display activeHz=${display.mode.refreshRate} renderHz=${display.refreshRate}") }
        window.decorView.postDelayed(report, 1500)
        onDispose {
            window.decorView.removeCallbacks(report)
            val restore = window.attributes
            if (restore.preferredDisplayModeId == mode.modeId && restore.preferredRefreshRate == mode.refreshRate) {
                restore.preferredDisplayModeId = previousId
                restore.preferredRefreshRate = previousRate
                window.attributes = restore
                LogManager.addLog("DEBUG", "video", "display restored mode=$previousId requestedHz=$previousRate")
            }
        }
    }
}

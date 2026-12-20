package com.utun.chat.data

import android.os.Build
import android.os.SystemClock
import android.view.FrameMetrics
import android.view.Window
import com.utun.chat.BuildConfig

/** -PchatProfile=true. Время в мкс на шкале CLOCK_BOOTTIME, общей с get_time_us() ядра. */
internal fun chatTimeUs() = if (BuildConfig.CHAT_PROFILE) SystemClock.elapsedRealtimeNanos() / 1000 else 0L

internal inline fun chatTiming(event: () -> String) {
    if (BuildConfig.CHAT_PROFILE) LogManager.addLog("INFO", "Timing", "CHATPROF t=${chatTimeUs()} ${event()}")
}

/** Сводка за интервал активной отрисовки. Пропущенные измерения считаем отдельно от опоздавших кадров. */
internal class ChatFrameTiming : Window.OnFrameMetricsAvailableListener {
    private var start = chatTimeUs()
    private var frames = 0
    private var late = 0
    private var dropped = 0
    private var longest = 0L

    override fun onFrameMetricsAvailable(window: Window, metrics: FrameMetrics, dropCount: Int) {
        val duration = metrics.getMetric(FrameMetrics.TOTAL_DURATION)
        val deadline = if (Build.VERSION.SDK_INT >= 31) metrics.getMetric(FrameMetrics.DEADLINE) else 0L
        frames++
        dropped += dropCount
        if (deadline > 0 && duration > deadline) late++
        longest = maxOf(longest, duration)
        if (chatTimeUs() - start >= 1_000_000) flush()
    }

    fun flush() {
        if (frames == 0) return
        chatTiming { "frames n=$frames late=$late dropped=$dropped max_us=${longest / 1000}" }
        start = chatTimeUs()
        frames = 0
        late = 0
        dropped = 0
        longest = 0
    }
}

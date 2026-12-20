package com.utun.chat.data

import android.os.Build
import android.os.Handler
import android.os.Trace

/** Все абсолютные метки приведены к CLOCK_MONOTONIC, нс. Для RAW настоящий sensor приходит позже первой полосы.
 * Один producer выбирает кадр раз в 3 с. Остальные потоки дописывают только свою стадию при точном совпадении PTS. */
internal class StreamFrameTrace(private val handler: Handler, private val source: String, private val count: Int) {
    @Volatile var stats: StreamStats? = null
    class Lane {
        @Volatile var ready = 0L
        @Volatile var draw = 0L
        @Volatile var input = 0L
        @Volatile var encoded = 0L
        @Volatile var bytes = 0
        @Volatile var feed = 0L
        @Volatile var accepted: Boolean? = null
    }

    class Frame(val ptsUs: Long, val source: String, count: Int, sensorNs: Long) : DisplayTiming() {
        val lanes = Array(count) { Lane() }
        @Volatile var cameraNs = 0L
        @Volatile var sensor = sensorNs
        @Volatile var acquired = 0L
        @Volatile var previewStart = 0L
        @Volatile var gpuReady = 0L
        @Volatile var submit = 0L
        @Volatile var texture = 0L

        fun summary(): String {
            val origin = sensor.takeIf { it > 0 } ?: ptsUs * 1000
            fun us(value: Long) = if (value == 0L) "-" else ((value - origin) / 1000).toString()
            fun elapsed(a: Long, b: Long) = if (a > 0 && b > 0) ((b - a) / 1000).toString() else "-"
            fun complete(time: (Lane) -> Long) = if (lanes.isEmpty() || lanes.any { time(it) == 0L }) "-" else us(lanes.maxOf(time))
            val parts = lanes.mapIndexed { i, lane ->
                "$i[${us(lane.ready)},${us(lane.draw)},${us(lane.input)},${us(lane.encoded)},${us(lane.feed)},${lane.bytes},${lane.accepted ?: "-"}]"
            }.joinToString(" ")
            return "frame timing source=$source ptsUs=$ptsUs sensorMonoNs=${sensor.takeIf { it > 0 } ?: "-"} " +
                "from=${if (sensor > 0) "sensor" else "pts"} us acquired=${us(acquired)} " +
                "preview[start=${us(previewStart)} gpuReady=${us(gpuReady)} submit=${us(submit)} texture=${us(texture)} " +
                "latch=${us(latch)} present=${us(present)} submitToLatch=${elapsed(submit, latch)} latchToPresent=${elapsed(latch, present)}] " +
                "allEncoded=${complete { it.encoded }} allFed=${complete { it.feed }} " +
                "lanes[ready,draw,input,encoded,feed,bytes,accepted] $parts"
        }
    }

    @Volatile private var selected: Frame? = null
    private var nextNs = 0L

    fun begin(ptsUs: Long, sensorNs: Long = 0L): Frame? {
        val now = System.nanoTime()
        if (now < nextNs) return null
        nextNs = now + 3_000_000_000L
        val sample = Frame(ptsUs, source, count, sensorNs)
        selected = sample
        // Дожидаемся асинхронных ответов вне горячего пути. Нет ответа за 500 мс — в сводке прочерк.
        if (!handler.postDelayed({
            stats?.sample = sample
            LogManager.addLog("INFO", "video", sample.summary())
        }, 500))
            LogManager.addLog("WARN", "video", "frame timing report rejected ptsUs=$ptsUs")
        return sample
    }

    fun camera(ns: Long) = selected?.takeIf { it.cameraNs == ns }
    fun find(ptsUs: Long) = selected?.takeIf { it.ptsUs == ptsUs }

    companion object {
        /** При системной трассировке пишем все кадры в Perfetto, без покадрового logcat. */
        inline fun mark(message: () -> String) {
            if (Build.VERSION.SDK_INT >= 29 && Trace.isEnabled()) {
                Trace.beginSection(message())
                Trace.endSection()
            }
        }
    }
}

/** Монотонные метки приёма транзакции и сигнала present fence. */
internal open class DisplayTiming {
    @Volatile var latch = 0L
    @Volatile var present = 0L
}

/** Счётчики одной сессии. UI читает их раз в секунду, без публикации Compose-состояния на каждом кадре. */
internal class StreamStats {
    enum class Output { PRESENT, COMMIT, TEXTURE, SUBMIT }
    @Volatile var enabled = false
    @Volatile var sample: DisplayTiming? = null
    @Volatile var output: Output? = null
        private set
    val shown = java.util.concurrent.atomic.AtomicLong()
    val previewed = java.util.concurrent.atomic.AtomicLong()
    val sent = java.util.concurrent.atomic.AtomicLong()
    private var lastPresentNs = 0L

    /** Превью считает один готовый кадр. На API 36+ только подробная панель запрашивает ещё и present fence. */
    fun previewFrame(stage: Output) {
        previewed.incrementAndGet()
        if (stage != Output.COMMIT || Build.VERSION.SDK_INT < 36) frame(stage)
    }

    fun frame(stage: Output, presentNs: Long = 0L) {
        if (!enabled) return
        // Несколько транзакций могут попасть в один цикл дисплея. Fence читается на main.
        if (stage == Output.PRESENT) {
            if (presentNs <= lastPresentNs) return
            lastPresentNs = presentNs
        }
        output = stage
        shown.incrementAndGet()
    }
}

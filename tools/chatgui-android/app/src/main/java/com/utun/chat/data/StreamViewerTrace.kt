package com.utun.chat.data

import android.os.Handler
import android.os.Looper

/** Один PTS раз в 3 с. Время от входа первой полосы в плеер, без предположений о часах отправителя. */
internal class StreamViewerTrace(private val id: Long) {
    var stats: StreamStats? = null
    class Lane {
        @Volatile var offer = 0L
        @Volatile var input = 0L
        @Volatile var decoded = 0L
        @Volatile var release = 0L
        @Volatile var texture = 0L
        @Volatile var draw = 0L
    }

    class Frame(val pts: Long, val start: Long, count: Int, val immediate: Boolean) : DisplayTiming() {
        val lanes = Array(count) { Lane() }
        @Volatile var waiting = 0L
        @Volatile var due = 0L
        @Volatile var submit = 0L
        @Volatile var result = "pending"

        fun summary(id: Long): String {
            fun diff(a: Long, b: Long) = if (a > 0 && b > 0) ((b - a) / 1000).toString() else "-"
            fun us(t: Long) = diff(start, t)
            val parts = lanes.mapIndexed { i, l ->
                "$i[${us(l.offer)},${us(l.input)},${us(l.decoded)},${us(l.release)},${us(l.texture)},${us(l.draw)}]"
            }.joinToString(" ")
            val lastOffer = if (lanes.all { it.offer > 0 }) lanes.maxOf { it.offer } else 0L
            val decoded = if (lanes.all { it.decoded > 0 }) lanes.maxOf { it.decoded } else 0L
            val wait = if (waiting == 0L) "0" else diff(waiting, due)
            return "viewer timing id=$id ptsUs=$pts startMonoNs=$start immediate=$immediate result=$result from=firstOffer us " +
                "lastOffer=${us(lastOffer)} lastOfferToPresent=${diff(lastOffer, present)} " +
                "allDecoded=${us(decoded)} ptsWait=$wait submit=${us(submit)} latch=${us(latch)} present=${us(present)} " +
                "submitToLatch=${diff(submit, latch)} latchToPresent=${diff(latch, present)} " +
                "lanes[offer,input,decoded,release,texture,draw] $parts"
        }
    }

    private val reports = Handler(Looper.getMainLooper())
    @Volatile private var selected: Frame? = null
    private var next = 0L

    fun reset() { selected = null; next = 0 }
    fun find(pts: Long) = selected?.takeIf { it.pts == pts }

    fun offer(frame: StreamVideoPlayback.Frame, immediate: Boolean) {
        val now = System.nanoTime()
        val index = frame.stripe?.index ?: 0
        val count = frame.stripe?.count ?: 1
        if (index == 0 && now >= next && count in 1..4) {
            val sample = Frame(frame.pts, now, count, immediate)
            selected = sample
            next = now + 3_000_000_000L
            if (!reports.postDelayed({
                if (selected === sample) stats?.sample = sample
                LogManager.addLog("INFO", "video", sample.summary(id))
            }, 1000))
                LogManager.addLog("WARN", "video", "viewer timing report rejected id=$id ptsUs=${frame.pts}")
        }
        find(frame.pts)?.lanes?.getOrNull(index)?.offer = now
        StreamFrameTrace.mark { "VC viewOffer ${frame.pts} $index $now" }
    }

    fun input(pts: Long, index: Int) {
        find(pts)?.lanes?.get(index)?.input = System.nanoTime()
        StreamFrameTrace.mark { "VC viewInput $pts $index ${System.nanoTime()}" }
    }

    fun decoded(pts: Long, index: Int) {
        find(pts)?.lanes?.get(index)?.decoded = System.nanoTime()
        StreamFrameTrace.mark { "VC viewDecoded $pts $index ${System.nanoTime()}" }
    }

    fun submitted(pts: Long, path: String) {
        find(pts)?.let { it.submit = System.nanoTime(); it.result = path }
        StreamFrameTrace.mark { "VC viewSubmit $pts ${System.nanoTime()}" }
    }
}

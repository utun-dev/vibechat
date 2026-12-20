package com.utun.chat.data

import kotlinx.coroutines.flow.MutableStateFlow

/** Запросы для встроенного динамика. Ноль периодов — автоматическая проба от двух до одного. */
internal data class AudioPath(
    val input: Mic = Mic.AUTO, val output: Speaker = Speaker.AUTO,
    val periods: Int = 0, val reserveMs: Int = 6, val fixedRate: Boolean = false,
    val gain: Int = 20, val rise: Int = 2, val stages: Int = 63, val exclusive: Boolean = true,
    val inputCapacity: Int = 0
) {
    // В сети оба состояния означают BUSY. Звуковому тракту нужно различать звонок и разговор.
    enum class PhoneUse { FREE, RINGING, TALKING }
    enum class Mic { AUTO, CLEAN, RECOGNITION, ANDROID }
    enum class Speaker { AUTO, TRACK }
    val startPeriods get() = if (periods == 0) 2 else periods
    val fast get() = output == Speaker.AUTO
    // Запас на паузы планировщика. Reader всегда забирает всё доступное, без порога заполнения.
    val requestedFrames get() = inputCapacity.takeIf { it > 0 && it in capacities } ?: DEFAULT_CAPACITY
    companion object {
        const val DEFAULT_CAPACITY = 16384
        val capacities = listOf(0, 4096, 8192, DEFAULT_CAPACITY)
        fun capacitySetting(frames: Int) = frames.takeIf { it in capacities } ?: 0

        /** AudioRecord сообщает только ёмкость. У AAudio meta описывает остаток после неблокирующего чтения. */
        fun capture(meta: LongArray?, source: Int, clean: Boolean, system: Boolean?, ageUs: Long, level: Int,
                    recordFrames: Int, requested: Int): Capture {
            if (meta == null) return Capture(false, source, clean, 0, ageUs, level, system, Buffer(recordFrames, recordFrames))
            return Capture(true, source, clean, meta[3].toInt(), ageUs, level, false,
                Buffer(meta[6].toInt(), meta[7].toInt(), meta[8], meta[5].toInt()), meta[4], requested)
        }

        @Volatile var current = AudioPath()
        @Volatile var inCall = false
        @Volatile var phone = PhoneUse.FREE
        val meter = MutableStateFlow<Levels?>(null)
        fun publish(values: FloatArray) {
            meter.value = Levels(values[0], values[1], values[2], values[3] > 0, System.nanoTime())
        }
        val playing = MutableStateFlow<Playback?>(null)
        val recording = MutableStateFlow<Capture?>(null)
    }
    data class Levels(val input: Float, val output: Float, val gain: Float, val speech: Boolean, val timeNs: Long)
    /** Все величины в кадрах устройства. Отрицательные счётчики и рассогласованные позиции означают отсутствие данных. */
    data class Buffer(val size: Int, val capacity: Int, val pending: Long = -1, val xruns: Int = -1) {
        val available get() = pending.takeIf { capacity > 0 && it in 0L..capacity.toLong() }
    }
    data class Playback(val fast: Boolean, val rate: Int, val burst: Int, val buffer: Buffer, val queued: Long,
                        val missing: Long, val shared: Boolean, val outputMs: Int, val reserveFrames: Int)
    data class Capture(val fast: Boolean, val preset: Int, val clean: Boolean, val burst: Int,
                       val ageUs: Long, val level: Int, val systemEcho: Boolean?, val buffer: Buffer, val readerFrames: Long = -1,
                       val requested: Int = 0)
}

/** Сборка Opus после Adaptive. Половинки разных поколений и с разрывом PCM никогда не объединяются.
 * Маска соответствует реальным моментам захвата, даже если результат задержан постфильтром. */
internal class CallPacket {
    val pcm = ShortArray(960)
    val mask = ByteArray(960)
    var ptsUs = 0L
        private set
    private var used = 0
    private var generation = -1L
    private var next = 0L
    private var previousPath = false
    var discarded = 0
        private set

    fun reset() { used = 0 }
    fun append(frame: MicrophoneCapture.Frame, muted: Boolean, unmuteUs: Long): Boolean {
        require(frame.pcm.size == 480)
        val start = frame.timeNs / 1000
        if (used > 0 && (generation != frame.generation || next != frame.sequence || frame.prepared != previousPath ||
                kotlin.math.abs(start - ptsUs - 10_000) > 2_000)) {
            used = 0
            discarded++
        }
        if (used == 0) ptsUs = start
        generation = frame.generation
        previousPath = frame.prepared
        next = frame.sequence + 480
        frame.pcm.copyInto(pcm, used)
        val silence = if (muted) 480 else ((unmuteUs - start).coerceIn(0, 10_000) * 48 + 999).toInt() / 1000
        mask.fill(1, used, used + silence)
        mask.fill(0, used + silence, used + 480)
        used += 480
        if (used < 960) return false
        used = 0
        return true
    }
}

/** Минимум запаса на стороне декодера, в кадрах 48 кГц. Отдельно от буфера устройства.
 * Пропуск добавляет один период, даже если callback исправно выводил тишину и XRUN не было. */
internal class CallPcmReserve(minimumMs: Int) {
    var frames = minimumMs * 48
        private set
    private var previous = 0L
    private var retryAt = 0L

    fun sample(rate: Int, burst: Int, missing: Long, nowMs: Long): Boolean {
        val period = (burst * 48000 + rate - 1) / rate
        frames = maxOf(frames, period)
        val lost = missing > previous
        previous = missing
        if (!lost || nowMs < retryAt || frames >= 40 * 48) return false
        frames = minOf(frames + period, 40 * 48)
        retryAt = nowMs + 2_000
        return true
    }
}

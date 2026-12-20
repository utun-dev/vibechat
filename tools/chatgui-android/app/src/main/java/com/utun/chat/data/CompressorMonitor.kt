package com.utun.chat.data

/** Наблюдение за теми же блоками 20 мс, что получают компрессоры звонка и голосового сообщения.
 * Один владелец, только в локальных тестах. Рабочий звонок отдаёт уровни прямо из своего AGC. */
internal class CompressorMonitor : AutoCloseable {
    private val frame = ShortArray(960)
    private val levels = FloatArray(4)
    private var used = 0
    private var handle = 0L
    private var reported = 0L

    data class Message(val voice: VoiceSettings, val noise: NoiseSuppressionSettings)
    private var config: Message? = null

    /** Прогреть ленивую модель VAD до открытия устройств. Пики прогрева в интерфейс не передаются. */
    fun prepare(path: AudioPath, message: Message? = null) {
        if (handle != 0L && message == config) return
        close()
        config = message
        val voice = message?.voice
        val start = System.nanoTime()
        handle = nativeCreate(voice?.maxGainDb ?: path.gain, voice?.riseRate ?: path.rise,
            voice?.lookbackMs ?: 0, voice?.lookaheadMs ?: 0, voice?.compressorEnabled ?: true,
            message?.noise?.nativeLevel ?: 0, path.stages)
        check(handle != 0L) { "Compressor creation failed" }
        LogManager.addLog("INFO", "Compressor", "Preview prepared in ${(System.nanoTime() - start) / 1000000}ms " +
            "profile=${message ?: path}")
    }

    fun accept(pcm: ShortArray, count: Int, path: AudioPath, message: Message? = null) {
        if (AudioPath.meter.subscriptionCount.value == 0) {
            if (handle != 0L) close()
            return
        }
        var offset = 0
        while (offset < count) {
            val n = minOf(frame.size - used, count - offset)
            pcm.copyInto(frame, used, offset, offset + n)
            used += n
            offset += n
            if (used < frame.size) continue
            used = 0
            prepare(path, message)
            val status = nativeProcess(handle, frame, path.gain, path.rise, path.stages, levels)
            check(status >= 0) { "Compressor failed" }
            if (status == 0) continue // Ещё нет выхода из окна упреждения.
            AudioPath.publish(levels)
            val now = System.nanoTime()
            if (now >= reported) {
                reported = now + 5_000_000_000L
                LogManager.addLog("DEBUG", "Compressor", "Preview in=${levels[0]} out=${levels[1]} gain=${levels[2]} speech=${levels[3]}")
            }
        }
    }

    override fun close() {
        if (handle != 0L) nativeClose(handle)
        handle = 0L
        used = 0
    }
    private external fun nativeCreate(gain: Int, rise: Int, back: Int, ahead: Int, enabled: Boolean, noise: Int, mask: Int): Long
    private external fun nativeProcess(handle: Long, frame: ShortArray, gain: Int, rise: Int, stages: Int, levels: FloatArray): Int
    private external fun nativeClose(handle: Long)
    companion object { init { System.loadLibrary("utun") } }
}

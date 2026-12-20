package com.utun.chat.data

import java.util.ArrayDeque
import kotlin.math.abs
import kotlin.math.floor
import kotlin.math.roundToInt
import kotlin.math.roundToLong

/**
 * Непрерывная сетка PCM16 48 кГц stereo для InputBridge общего media-входа.
 * originNs и timestamps используют System.nanoTime; один pull выдаёт 960 stereo-фреймов или 480 при низкой задержке.
 * Владелец сериализует все обращения своим lock и после offer пересчитывает deadlineNs для ожидающего pull.
 * reset переключает поколение аппаратного входа, сохраняя общую выходную позицию/время.
 * До привязки, перед началом входа и при пропусках выдаётся тишина; поздний PCM не заменяет уже выданную тишину.
 * Внутри поколения sequence определяет непрерывность, шумные timestamps не переставляют блоки.
 * Медленный дрейф компенсируется интерполяцией до ±2000 ppm; скачок времени либо компенсируется bias,
 * либо заново привязывает свежий звук после остановки reader. Здесь нет I/O, ожиданий или фонового worker.
 */
internal class MediaCaptureTimeline(val originNs: Long, private val log: (String, String) -> Unit = { _, _ -> }) {
    companion object {
        const val FRAMES = 960
        const val PERIOD_NS = 20_000_000L
        const val RESERVE_NS = 200_000_000L
        private const val NS_PER_FRAME = 1_000_000_000.0 / 48000
    }
    private var frames = FRAMES
    private val periodNs: Long get() = frames * 1_000_000_000L / 48000
    private val pending = ArrayDeque<MicrophoneCapture.Frame>()
    private var position = 0L
    private var lastInputNs = -1L
    private var lastSequence = -1L
    private var lastCreatedNs = 0L
    private var anchorNs = 0L
    private var anchorSequence = 0L
    private var startPosition = 0L
    private var anchored = false
    private var cursor = Double.NaN
    private var clockOffset = 0.0
    private var timestampBiasNs = 0L
    var generation = 0L
        private set
    /** Число отвергнутых блоков: поздние или очередь уже содержит 480 мс; накопление за жизнь объекта. */
    var lateFrames = 0L
        private set
    /** Число выданных stereo-фреймов тишины, включая ожидание привязки; reset не обнуляет. */
    var silentFrames = 0L
        private set
    /** Часть silentFrames после начала привязанного входа, когда PCM отсутствует по нужному sequence. */
    var missingFrames = 0L
        private set
    var timestampJitterMaxNs = 0L
        private set
    var timestampJumps = 0L
        private set
    var ratePpm = 0
        private set
    val nextTimeNs: Long get() = originNs + position * 1_000_000_000 / 48000
    private val leadingFrames: Int get() = if (anchored) (startPosition - position).coerceIn(0, frames.toLong()).toInt() else frames
    private val firstSample: Double get() = if (cursor.isNaN()) anchorSequence + maxOf(0, position - startPosition).toDouble() else cursor

    // Одинаковый шаг для проверки готовности и чтения, включая интерполяцию на границе пакетов.
    private fun sampleStep(first: Double, leading: Int): Double {
        val error = anchorSequence + (position + leading - startPosition).toDouble() - clockOffset - first
        // 1 мс мёртвой зоны: обычный джиттер не меняет PCM. Коррекция дрейфа ограничена ±0.2%.
        val correction = if (abs(error) <= 48) 0.0 else (error - if (error > 0) 48 else -48) / 96000
        return 1.0 + correction.coerceIn(-0.002, 0.002)
    }

    /** Готовый блок отдаём с конца его периода. Только неполный вход ждём до 200 мс.
     * Sequence растёт строго: пробелы до последнего принятого блока уже нельзя заполнить. */
    val deadlineNs: Long get() {
        val end = nextTimeNs + periodNs
        val last = pending.peekLast() ?: return end + RESERVE_NS
        val leading = leadingFrames
        if (leading == frames) return end
        val first = firstSample
        val finalSample = first + (frames - leading - 1) * sampleStep(first, leading)
        return if (finalSample <= last.sequence + frames - 1) end else end + RESERVE_NS
    }

    /** Очистить очередь, привязку и оценку дрейфа/jitter для epoch; выходная position и накопленные счётчики PCM сохраняются. */
    fun reset(epoch: Long, lowLatency: Boolean = frames < FRAMES) {
        frames = if (lowLatency) FRAMES / 2 else FRAMES
        log("DEBUG", "microphone timeline generation=$epoch frames=$frames position=$position")
        generation = epoch; pending.clear(); lastInputNs = -1; lastSequence = -1; lastCreatedNs = 0
        anchored = false; cursor = Double.NaN; clockOffset = 0.0; ratePpm = 0; timestampJitterMaxNs = 0; timestampBiasNs = 0; timestampJumps = 0
    }

    /** Принять один блок stereo с sequence в stereo-фреймах и временем первого фрейма; PCM заимствуется до pull/reset.
     * false — чужое поколение, неповышающийся sequence, поздний PCM или полная очередь.
     * Неверная длина PCM либо отрицательные sequence/timeNs бросают исключение.
     * Вызывающий не должен менять массив принятого Frame. Необычные пропуски/скачки логируются через log владельца. */
    fun offer(frame: MicrophoneCapture.Frame): Boolean {
        if (frame.generation != generation) return false
        require(frame.pcm.size == frames * 2 && frame.sequence >= 0 && frame.timeNs >= 0) {
            log("ERROR", "invalid hardware PCM generation=$generation expected=${frames * 2} samples=${frame.pcm.size} " +
                "timeNs=${frame.timeNs} sequence=${frame.sequence}")
            "Invalid microphone block"
        }
        if (lastSequence >= 0) {
            if (frame.sequence <= lastSequence) {
                log("WARN", "microphone stale PCM generation=$generation sequence=${frame.sequence}/$lastSequence time=${frame.timeNs}/$lastInputNs")
                return false
            }
            val elapsed = (frame.sequence - lastSequence) * 1_000_000_000 / 48000
            val jitter = frame.timeNs - lastInputNs - elapsed
            timestampJitterMaxNs = maxOf(timestampJitterMaxNs, abs(jitter))
            // Отличаем перестановку timestamp от остановки аппаратного reader при запуске Bluetooth.
            // Свежий звук после реальной остановки привязываем заново, не воспроизводя старую очередь.
            if (abs(jitter) > periodNs * 2) {
                val deliveryGap = frame.createdNs - lastCreatedNs - elapsed
                val latePcm = !cursor.isNaN() && frame.sequence + frames <= cursor
                val reanchor = frame.timeNs + periodNs > nextTimeNs && (deliveryGap > periodNs * 2 || latePcm)
                if (reanchor) { pending.clear(); anchored = false; cursor = Double.NaN; clockOffset = 0.0; timestampBiasNs = 0 }
                else timestampBiasNs += jitter
                timestampJumps++
                if (timestampJumps == 1L || timestampJumps % 50L == 0L)
                    log("WARN", "microphone timestamp jump generation=$generation deltaNs=$jitter deliveryGapNs=$deliveryGap " +
                        "late=$latePcm reanchor=$reanchor count=$timestampJumps")
            }
            if (frame.sequence != lastSequence + frames)
                log("WARN", "microphone sequence gap generation=$generation expected=${lastSequence + frames} actual=${frame.sequence}")
        }
        lastInputNs = frame.timeNs; lastSequence = frame.sequence; lastCreatedNs = frame.createdNs
        val late = if (anchored && !cursor.isNaN()) frame.sequence + frames <= cursor else frame.timeNs + periodNs <= nextTimeNs
        if (late || pending.size * frames >= 24 * FRAMES) {
            lateFrames++
            if (lateFrames == 1L || lateFrames % 50L == 0L)
                log("WARN", "microphone PCM rejected generation=$generation late=$late queue=${pending.size} " +
                    "sequence=${frame.sequence} cursor=$cursor ageUs=${(frame.createdNs - frame.timeNs) / 1000} count=$lateFrames")
            return false
        }
        if (!anchored) {
            anchorNs = frame.timeNs; anchorSequence = frame.sequence
            startPosition = ((anchorNs - originNs) / NS_PER_FRAME).roundToLong()
            // До первого pull можно совместить границу выхода с ADC. Не ждём следующий блок ради части сэмплов.
            if (frames < FRAMES && position == 0L && startPosition > 0) position = startPosition
            anchored = true
            log("INFO", "microphone clock anchored generation=$generation sequence=$anchorSequence position=$startPosition")
        }
        // Фильтр около 1с подавляет джиттер измерений; фазовая ошибка не двигает уже прочитанный PCM.
        val measured = (frame.timeNs - anchorNs - timestampBiasNs) / NS_PER_FRAME - (frame.sequence - anchorSequence)
        clockOffset += (measured - clockOffset) * (0.02 * frames / FRAMES)
        pending.addLast(frame)
        return true
    }

    /** Требует nowNs >= deadlineNs. Вернуть новый Frame общей выходной сетки с текущим generation и продвинуть её на период.
     * timeNs/sequence относятся к сетке, createdNs=nowNs; массив принадлежит получателю. */
    fun pull(nowNs: Long): MicrophoneCapture.Frame {
        check(nowNs >= deadlineNs)
        val start = nextTimeNs
        val pcm = ShortArray(frames * 2)
        var hasCapture = false
        var allPrepared = true
        val leading = leadingFrames
        if (leading < frames) cursor = firstSample
        val step = if (leading == frames) 1.0 else sampleStep(cursor, leading)
        ratePpm = ((step - 1) * 1_000_000).roundToInt()
        for (i in 0 until frames) {
            if (i < leading) { silentFrames++; continue }
            val sample = floor(cursor).toLong()
            while (pending.isNotEmpty() && pending.first.sequence + frames <= sample) pending.removeFirst()
            val frame = pending.peekFirst()
            val offset = if (frame == null) -1 else sample - frame.sequence
            if (frame == null || offset < 0 || offset >= frames) {
                silentFrames++; missingFrames++
            } else {
                hasCapture = true; allPrepared = allPrepared && frame.prepared
                val index = offset.toInt()
                val fraction = cursor - sample
                val next = if (index + 1 < frames) frame else pending.elementAtOrNull(1)?.takeIf { it.sequence == frame.sequence + frames }
                val nextIndex = if (index + 1 < frames) index + 1 else 0
                for (channel in 0..1) {
                    val a = frame.pcm[index * 2 + channel].toInt()
                    val b = next?.pcm?.get(nextIndex * 2 + channel)?.toInt() ?: a
                    pcm[i * 2 + channel] = (a + (b - a) * fraction).roundToInt().toShort()
                }
            }
            cursor += step
        }
        return MicrophoneCapture.Frame(pcm, start, position, nowNs, generation, hasCapture, hasCapture && allPrepared).also { position += frames }
    }
}

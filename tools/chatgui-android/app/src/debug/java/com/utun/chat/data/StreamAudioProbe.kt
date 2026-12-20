package com.utun.chat.data

import android.util.Log
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Проверка старта звука трансляции без микрофона, сети и перезапуска приложения.
 * CLASSPATH=debug.apk app_process -Djava.library.path=LIBDIR / com.utun.chat.data.StreamAudioProbe silero_speech.pcm
 * APK только для чтения, обе .so из его lib/<abi>, запись из tests/data. Результат в logcat с тегом StreamAudioProbe. */
object StreamAudioProbe {
    private const val TAG = "StreamAudioProbe"
    private const val MONO_SAMPLES = 320 // 20 мс при 16 кГц

    // Включаем и снимаем шумоподавление, проверяя, что данные и PTS принадлежат одному блоку.
    private fun microphone(channels: Int, fast: Boolean) {
        val frames = if (fast) 480 else 960
        val origin = System.nanoTime()
        val durations = ArrayList<Long>()
        var firstUs = -1L
        var last = -1L
        AndroidMicDsp.Input(channels, fast).use { dsp ->
            repeat(90) { i ->
                val noise = i !in 30..59
                if (i % 30 == 0) AndroidMicDsp.settings(if (noise) AndroidMicDsp.DEFAULT else AndroidMicDsp.DEFAULT and 2.inv())
                val sequence = i * frames.toLong()
                val pcm = ShortArray(channels * frames) { ((it / channels + i) % 600 - 300).toShort() }
                val time = origin + sequence * 1_000_000_000L / 48000
                val input = MicrophoneCapture.Frame(pcm, time, sequence, prepared = true)
                val start = System.nanoTime()
                val output = dsp.process(input, 0)
                val elapsed = (System.nanoTime() - start) / 1000
                if (i == 0) firstUs = elapsed else durations.add(elapsed)
                val expected = sequence - if (!fast || noise) frames else 0
                if (expected <= last) check(output == null) { "DSP repeated sequence=${output?.sequence} last=$last" }
                else {
                    check(output != null && output.sequence == expected && output.prepared && output.pcm.size == pcm.size &&
                        output.timeNs == origin + expected * 1_000_000_000L / 48000) {
                        "Unexpected DSP output fast=$fast noise=$noise channels=$channels i=$i sequence=${output?.sequence} expected=$expected"
                    }
                    last = expected
                }
            }
        }
        durations.sort()
        Log.i(TAG, "PASS DSP channels=$channels fast=$fast firstUs=$firstUs p50Us=${durations[44]} p95Us=${durations[84]}")
    }

    @JvmStatic fun main(args: Array<String>) {
        try {
            val speech = File(args.single()).readBytes()
            require(speech.size == 32768) { "Expected tests/data/silero_speech.pcm, got ${speech.size} bytes" }
            val input = ShortArray(200 * MONO_SAMPLES)
            val start = 60 * MONO_SAMPLES
            ByteBuffer.wrap(speech).order(ByteOrder.LITTLE_ENDIAN).asShortBuffer().get(input, start, speech.size / 2)

            val lib = NativeLib
            for (fast in listOf(false, true)) for (channels in 1..2) microphone(channels, fast)
            AndroidMicDsp.settings(AndroidMicDsp.DEFAULT)
            val settings = RadioCompressorSettings()
            repeat(4) { pass ->
                val lc3plus = pass % 2 == 1
                val samples = if (lc3plus) MONO_SAMPLES / 2 else MONO_SAMPLES
                val encoder = lib.streamAudioEncoderCreate(lc3plus)
                check(encoder != 0L) { "Encoder creation failed lc3plus=$lc3plus pass=$pass" }
                try {
                    val vad = BooleanArray(1)
                    var detected = 0
                    Log.i(TAG, "Starting pass=$pass compressor=$settings")
                    val durations = ArrayList<Long>()
                    val origin = System.nanoTime()
                    for (offset in input.indices step samples) {
                        val deadline = origin + offset * 1_000_000_000L / 16000
                        while (true) {
                            val wait = deadline - System.nanoTime()
                            if (wait <= 0) break
                            java.util.concurrent.locks.LockSupport.parkNanos(wait)
                        }
                        // 16 кГц mono → 48 кГц stereo. Сброс во время загрузки модели и после прогрева.
                        // Запас под усиление компрессора, как в test_audio_compressor.c (test_shared_speech).
                        val pcm = ShortArray(samples * 6) { (input[offset + it / 6] / 4).toShort() }
                        val begin = System.nanoTime()
                        if (offset == samples || offset == start) check(lib.streamAudioEncoderReset(encoder))
                        val packet = lib.streamAudioEncode(encoder, pcm, settings, vad)
                        durations.add((System.nanoTime() - begin) / 1000)
                        check(packet != null && packet.isNotEmpty() && (!lc3plus || packet.size == 320)) {
                            "Audio encode failed lc3plus=$lc3plus pass=$pass offset=$offset"
                        }
                        if (offset == 0) Log.i(TAG, "First packet pass=$pass lc3plus=$lc3plus us=${durations.first()}")
                        if (offset < start) check(!vad[0]) { "Speech detected in initial silence at $offset" }
                        if (offset in start until start + speech.size / 2 && vad[0]) detected++
                    }
                    check(detected > 0 && !vad[0]) { "VAD failed pass=$pass speechFrames=$detected finalSpeech=${vad[0]}" }
                    durations.sort()
                    Log.i(TAG, "PASS pass=$pass lc3plus=$lc3plus blocks=${durations.size} speechBlocks=$detected " +
                        "p50Us=${durations[durations.size / 2]} p95Us=${durations[durations.size * 95 / 100]} maxUs=${durations.last()}")
                } finally {
                    lib.streamAudioEncoderClose(encoder)
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "Stream audio probe failed", e)
            throw e
        }
    }
}

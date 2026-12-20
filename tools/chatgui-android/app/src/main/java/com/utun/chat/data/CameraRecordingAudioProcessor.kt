package com.utun.chat.data

import android.annotation.SuppressLint
import android.media.MediaCodec
import android.media.MediaFormat
import androidx.camera.video.AudioProcessor
import androidx.camera.video.internal.muxer.Media3MuxerImpl
import androidx.camera.video.internal.muxer.MediaMuxerImpl
import androidx.camera.video.internal.muxer.Muxer
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Одна попытка записи CameraX. Пакеты сохраняют размер, фиксированная задержка шумодава компенсируется в MP4. */
@SuppressLint("RestrictedApi")
internal class CameraRecordingAudioProcessor(
    private val noiseEnabled: Boolean,
    private val settings: () -> RadioCompressorSettings
) : AudioProcessor {
    private var format: AudioProcessor.AudioFormat? = null
    private var applied: RadioCompressorSettings? = null
    private var handle = 0L
    private var noise = 0L
    @Volatile private var noiseDelayUs = 0L
    private var buffer = AudioProcessor.EMPTY_BUFFER
    private var output = AudioProcessor.EMPTY_BUFFER

    override fun configure(inputAudioFormat: AudioProcessor.AudioFormat): AudioProcessor.AudioFormat {
        check(format == null) { "Camera audio processor already configured" }
        require(inputAudioFormat.encoding == android.media.AudioFormat.ENCODING_PCM_16BIT && inputAudioFormat.channelCount in 1..2) {
            "Unsupported camera PCM format $inputAudioFormat"
        }
        format = inputAudioFormat
        val rate = inputAudioFormat.sampleRate
        noiseDelayUs = if (noiseEnabled) 2L * (rate / 100) * 1_000_000 / rate else 0L
        LogManager.addLog("INFO", "Capture", "Camera microphone format=$inputAudioFormat noise=$noiseEnabled offsetUs=$noiseDelayUs")
        // AudioSource может не открыть устройство уже после configure и не вызвать reset.
        // Создаём native handle только с первым реально полученным PCM.
        return inputAudioFormat
    }

    override fun queueInput(inputBuffer: ByteBuffer) {
        val pcm = checkNotNull(format) { "Camera audio processor not configured" }
        val bytes = inputBuffer.remaining()
        if (bytes == 0) return
        check(bytes % pcm.bytesPerFrame == 0 && !output.hasRemaining()) { "Invalid camera PCM buffer bytes=$bytes format=$pcm" }
        val wanted = settings()
        if (applied != wanted) {
            closeCompressor()
            handle = NativeLib.recordingAudioCompressorCreate(pcm.sampleRate, pcm.channelCount, wanted.enabled, wanted.maxGainDb, wanted.riseRate)
            check(handle != 0L) { "Could not configure camera audio compressor for $pcm" }
            applied = wanted
        }
        if (noiseDelayUs != 0L && noise == 0L) {
            noise = NativeLib.recordingAudioNoiseCreate(pcm.sampleRate, pcm.channelCount)
            check(noise != 0L) { "Could not configure camera noise suppression for $pcm" }
        }
        if (buffer.capacity() < bytes) buffer = ByteBuffer.allocateDirect(bytes).order(ByteOrder.nativeOrder())
        buffer.clear()
        buffer.put(inputBuffer)
        buffer.flip()
        check(NativeLib.recordingAudioCompressorProcess(handle, noise, buffer, bytes)) { "Camera audio processing failed for $bytes bytes of $pcm" }
        output = buffer
    }

    override fun getOutput(): ByteBuffer = output.also { output = AudioProcessor.EMPTY_BUFFER }

    private fun closeCompressor() {
        if (handle != 0L) NativeLib.recordingAudioCompressorClose(handle)
        handle = 0; applied = null
    }

    override fun flush() {
        closeCompressor()
        if (noise != 0L) NativeLib.recordingAudioNoiseClose(noise)
        noise = 0; output = AudioProcessor.EMPTY_BUFFER
    }

    override fun reset() {
        flush()
        format = null; buffer = AudioProcessor.EMPTY_BUFFER
    }

    /** Повторяем стандартный выбор CameraX. Коррекция только аудио, без перекодирования либо сдвига видео. */
    fun createMuxer(format: Int): Muxer {
        val delegate = when (format) {
            Muxer.MUXER_FORMAT_MPEG_4, Muxer.MUXER_FORMAT_3GPP -> Media3MuxerImpl()
            else -> MediaMuxerImpl()
        }
        return object : Muxer by delegate {
            private var audioTrack = -1
            override fun addTrack(format: MediaFormat): Int = delegate.addTrack(format).also {
                if (format.getString(MediaFormat.KEY_MIME)?.startsWith("audio/") == true) audioTrack = it
            }

            override fun writeSampleData(trackIndex: Int, byteBuffer: ByteBuffer, bufferInfo: MediaCodec.BufferInfo) {
                val delay = noiseDelayUs
                if (trackIndex != audioTrack || delay == 0L) {
                    delegate.writeSampleData(trackIndex, byteBuffer, bufferInfo)
                    return
                }
                val corrected = bufferInfo.presentationTimeUs - delay
                if (corrected < 0) {
                    LogManager.addLog("DEBUG", "Capture", "Skipped audio before video start ptsUs=${bufferInfo.presentationTimeUs} offsetUs=$delay")
                    return
                }
                val info = MediaCodec.BufferInfo().apply { set(bufferInfo.offset, bufferInfo.size, corrected, bufferInfo.flags) }
                delegate.writeSampleData(trackIndex, byteBuffer, info)
            }
        }
    }
}

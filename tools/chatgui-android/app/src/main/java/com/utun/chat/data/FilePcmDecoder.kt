package com.utun.chat.data

import android.media.*
import java.util.concurrent.locks.LockSupport

/** Один владелец MediaExtractor и MediaCodec. Ни seek, ни ожидание AAC не выполняются в потоке AudioTrack. */
internal class FilePcmDecoder(private val source: MediaExtractor, private val format: MediaFormat,
                              val cache: FilePcmCache) : AutoCloseable {
    private val thread = Thread(::run, "FilePCM")
    @Volatile private var closed = false
    @Volatile var failed = false
        private set
    private val info = MediaCodec.BufferInfo()

    fun start() = thread.start()
    override fun close() { closed = true; LockSupport.unpark(thread) }
    fun stopped() = !thread.isAlive

    fun select(frame: Long, speed: Float): FilePcmCache.Window {
        val old = cache.wanted
        val window = cache.select(frame, speed)
        if (old !== cache.wanted) LockSupport.unpark(thread)
        return window
    }

    private fun run() {
        try {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DEFAULT)
            val codec = MediaCodec.createDecoderByType(checkNotNull(format.getString(MediaFormat.KEY_MIME)))
            VideoCodecResources(codec, "file PCM").use {
                codec.configure(format, null, null, 0)
                codec.start()
                LogManager.addLog("INFO", "video", "File PCM decoder=${codec.name} whole=${cache.whole} frames=${cache.capacity}")
                var previous: FilePcmCache.Window? = null
                while (!closed) {
                    val w = cache.wanted
                    if (previous === w) { LockSupport.park(); continue }
                    val start = System.nanoTime()
                    if (previous != null || w.start != 0L) {
                        if (previous != null) codec.flush()
                        source.seekTo(w.start * 1_000_000 / cache.rate, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                    }
                    previous = w
                    fill(codec, w)
                    if (w.complete) {
                        LogManager.addLog("DEBUG", "video", "File PCM ready base=${w.base} frames=${w.end} ms=${(System.nanoTime() - start) / 1000000}")
                        if (cache.whole) break
                    }
                }
            }
        } catch (e: Exception) {
            if (!closed) {
                failed = true
                LogManager.addLog("ERROR", "video", "File PCM decode failed: ${e.stackTraceToString()}")
            }
        } finally {
            try { source.release() } catch (e: Exception) { LogManager.addLog("ERROR", "video", "File PCM extractor release: $e") }
        }
    }

    private fun fill(codec: MediaCodec, w: FilePcmCache.Window) {
        val pcm = w.pcm.duplicate().apply { clear() }
        var eos = false
        var done = false
        var progress = System.nanoTime()
        while (!closed && cache.wanted === w && !done && pcm.hasRemaining()) {
            check(System.nanoTime() - progress < 3_000_000_000L) { "Audio decoder stalled sample=${source.sampleTime}" }
            val input = if (eos) -1 else codec.dequeueInputBuffer(0)
            if (input >= 0) {
                val n = source.readSampleData(checkNotNull(codec.getInputBuffer(input)), 0)
                eos = n < 0
                codec.queueInputBuffer(input, 0, n.coerceAtLeast(0), if (eos) 0 else source.sampleTime, if (eos) MediaCodec.BUFFER_FLAG_END_OF_STREAM else 0)
                if (!eos) source.advance()
            }
            val slot = codec.dequeueOutputBuffer(info, if (input < 0) 3000L else 0L)
            if (slot == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                val fmt = codec.outputFormat
                require(fmt.getInteger(MediaFormat.KEY_SAMPLE_RATE) == cache.rate && fmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT) == cache.channels)
                require(!fmt.containsKey(MediaFormat.KEY_PCM_ENCODING) || fmt.getInteger(MediaFormat.KEY_PCM_ENCODING) == AudioFormat.ENCODING_PCM_16BIT)
            }
            if (slot < 0) continue
            try {
                done = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                if (info.size <= 0) continue
                require(info.size % cache.stride == 0)
                if (pcm.position() == 0) w.base = Math.round(info.presentationTimeUs * (cache.rate / 1e6))
                val bytes = checkNotNull(codec.getOutputBuffer(slot))
                bytes.limit(info.offset + minOf(info.size, pcm.remaining()))
                bytes.position(info.offset)
                pcm.put(bytes)
                w.end = pcm.position() / cache.stride
                progress = System.nanoTime()
            } finally { codec.releaseOutputBuffer(slot, false) }
        }
        if (done || !pcm.hasRemaining()) w.complete = true
    }
}

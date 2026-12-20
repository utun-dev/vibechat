package com.utun.chat.data

import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.view.Surface
import java.util.concurrent.Semaphore
import java.util.concurrent.TimeUnit

/** Отдельный поток чтения и декодирования. OES принимает ровно один выход до подтверждения latch.
 * Последняя цель заменяет предыдущую. Внутри GOP продолжаем проход, при развороте переходим к ключу. */
internal class FileVideoDecoder(private val path: String, private val surface: Surface,
                                private val opened: (FileFrameIndex, Long) -> Unit, private val failed: (Throwable) -> Unit) {
    private val request = Semaphore(0)
    private val latched = Semaphore(0)
    private val thread = Thread(::decode, "FileDecoder")
    @Volatile private var closed = false
    @Volatile private var wantedRange = -1..-1 // Начало GOP-пакета и цель меняются вместе.
    @Volatile var pending = -1
        private set
    private var extractor: MediaExtractor? = null
    private var owner: VideoCodecResources? = null

    fun start() = thread.start()

    fun target(frame: Int, keep: Int = 0) {
        val previous = wantedRange
        if (previous.last == frame && previous.first == frame - keep) return
        wantedRange = frame - keep..frame
        if (previous.last < 0 && frame >= 0) request.release()
    }

    fun acknowledge() {
        pending = -1
        latched.release()
    }

    fun stop() {
        closed = true
        request.release()
        latched.release()
    }

    fun stopped() = !thread.isAlive

    private fun index(reader: MediaExtractor): FileFrameIndex {
        try {
            val result = FileMp4Index.read(path)
            require(result.pts[0] == reader.sampleTime) { "First PTS mismatch index=${result.pts[0]} source=${reader.sampleTime}" }
            LogManager.addLog("DEBUG", "video", "File index from MP4 tables count=${result.pts.size}")
            return result
        } catch (e: Exception) {
            LogManager.addLog("WARN", "video", "File index using extractor: ${e.stackTraceToString()}")
        }
        var times = LongArray(1024)
        var count = 0
        while (!closed) {
            val pts = reader.sampleTime
            if (pts < 0) break
            require(count < FileMp4Index.MAX_FRAMES)
            if (count == times.size) times = times.copyOf(times.size * 2)
            times[count++] = pts
            reader.advance()
        }
        return FileFrameIndex(times.copyOf(count))
    }

    private fun decode() {
        try {
            val reader = MediaExtractor()
            extractor = reader
            reader.setDataSource(path)
            val track = (0 until reader.trackCount).first { reader.getTrackFormat(it).getString(MediaFormat.KEY_MIME)?.startsWith("video/") == true }
            reader.selectTrack(track)
            val format = reader.getTrackFormat(track)
            val started = System.nanoTime()
            val index = index(reader)
            if (closed) return
            val duration = format.getLong(MediaFormat.KEY_DURATION).coerceAtLeast(index.pts.last() + 1)
            val mime = checkNotNull(format.getString(MediaFormat.KEY_MIME))
            val codec = MediaCodec.createDecoderByType(mime)
            owner = VideoCodecResources(codec, "file")
            codec.configure(format, surface, null, 0)
            codec.start()
            LogManager.addLog("INFO", "video", "File index frames=${index.pts.size} decoder=${codec.name} openMs=${(System.nanoTime()-started)/1000000}")
            opened(index, duration)
            pump(reader, codec, index)
        } catch (e: Exception) {
            LogManager.addLog("ERROR", "video", "File decoder closed=$closed: $e")
            if (!closed) failed(e)
        } finally {
            try { owner?.close() } catch (e: Exception) { LogManager.addLog("WARN", "video", "File codec cleanup pending: $e") }
            try { extractor?.release() } catch (e: Exception) { LogManager.addLog("ERROR", "video", "File extractor release: $e") }
        }
    }

    private fun pump(reader: MediaExtractor, codec: MediaCodec, index: FileFrameIndex) {
        var next = -1
        var eos = false
        var active = false
        var previousGoal = -1
        var previousSent = false
        var retries = 0
        var progress = System.nanoTime()
        val info = MediaCodec.BufferInfo()
        while (!closed) {
            val wanted = wantedRange.last
            if (wanted < 0) {
                request.acquire()
                request.drainPermits()
                progress = System.nanoTime()
                continue
            }
            if (next < 0 || wanted < next || (wanted - previousGoal > 60 && wanted - next > 60)) {
                if (active) codec.flush()
                val before = next
                reader.seekTo(index.pts[wanted], MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                next = index.frame(reader.sampleTime)
                if (wanted == previousGoal && before == wanted + 1) {
                    retries++
                    if (retries == 1 || retries % 60 == 0) LogManager.addLog("WARN", "video",
                        "File repeated decode count=$retries wanted=$wanted key=$next previousSent=$previousSent")
                }
                LogManager.videoTrace { "File seek wanted=$wanted key=$next previousNext=$before" }
                eos = false
                progress = System.nanoTime()
            }
            previousGoal = wanted
            check(System.nanoTime() - progress < 3_000_000_000L) { "Decoder stalled frame=$wanted next=$next" }
            val input = if (eos) -1 else codec.dequeueInputBuffer(0)
            if (input >= 0) {
                val n = reader.readSampleData(checkNotNull(codec.getInputBuffer(input)), 0)
                if (n < 0) {
                    codec.queueInputBuffer(input, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                    eos = true
                } else {
                    codec.queueInputBuffer(input, 0, n, reader.sampleTime, 0)
                    reader.advance()
                }
                active = true
            }
            val output = codec.dequeueOutputBuffer(info, if (input < 0) 2000L else 0L)
            if (output < 0) continue
            progress = System.nanoTime()
            check(info.size > 0 || info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM == 0) { "Unexpected EOF target=$wanted" }
            val id = index.pts.binarySearch(info.presentationTimeUs)
            check(id >= 0) { "Unknown output PTS ${info.presentationTimeUs}" }
            next = id + 1
            // При сужении окна после замедления сохраняем уже декодированную цель.
            // Иначе через несколько кадров придётся заново пройти весь GOP.
            val latest = wantedRange
            val send = id in latest || id == wanted && latest.last < 0
            previousSent = send
            if (send) pending = id
            codec.releaseOutputBuffer(output, send)
            if (send) {
                check(latched.tryAcquire(2, TimeUnit.SECONDS)) { "OES timeout frame=$id" }
                progress = System.nanoTime()
            }
        }
    }
}

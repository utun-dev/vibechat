package com.utun.chat.data

import android.graphics.ImageFormat
import android.hardware.HardwareBuffer
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.TotalCaptureResult
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.util.Size
import android.view.Surface
import org.utunlab.cameragpu.Probe
import org.utunlab.cameragpu.Raw60
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean

internal fun StreamFrameTrace.rawTiming() = object : Probe.Timing {
    override fun returned(ptsUs: Long, sensorNs: Long, acquiredNs: Long): Boolean {
        StreamFrameTrace.mark { "VC raw $ptsUs $sensorNs $acquiredNs" }
        val trace = find(ptsUs) ?: return android.os.Trace.isEnabled()
        trace.sensor = sensorNs
        trace.acquired = acquiredNs
        return true
    }

    override fun lane(ptsUs: Long, index: Int, readyNs: Long, drawNs: Long, queuedNs: Long) {
        StreamFrameTrace.mark { "VC lane $ptsUs $index $readyNs $drawNs $queuedNs" }
        find(ptsUs)?.lanes?.get(index)?.let { it.ready = readyNs; it.draw = drawNs; it.input = queuedNs }
    }
}

/** RAW16 читает CPU и импортирует GPU, а CodecYuv передаёт кодерам буферы вывода GPU.
 * Camera2 может перечислять RAW_SENSOR даже при запрете такого сочетания формата и usage. */
internal fun CameraCharacteristics.streamRawSizes(camera: String): List<Size> {
    if (Build.VERSION.SDK_INT < 33) return emptyList()
    return try {
        val sizes = get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)?.getOutputSizes(ImageFormat.RAW_SENSOR).orEmpty()
        val rawUsage = HardwareBuffer.USAGE_CPU_READ_OFTEN or HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE
        val yuvUsage = HardwareBuffer.USAGE_GPU_COLOR_OUTPUT or HardwareBuffer.USAGE_VIDEO_ENCODE
        val supported = sizes.filter { size ->
            if (size.width < 1280 || size.height < 720) return@filter false
            // RAW_SENSOR совпадает с форматом AIMAGE_FORMAT_RAW16, который запрашивает нативный reader.
            @Suppress("WrongConstant")
            val ok = HardwareBuffer.isSupported(size.width, size.height, ImageFormat.RAW_SENSOR, 1, rawUsage)
            if (!ok) LogManager.addLog("WARN", "video", "camera=$camera RAW16 $size cannot be read by CPU and GPU")
            ok
        }
        if (supported.isEmpty()) return emptyList()
        for (height in (0 until 4).map { stripeHeight(720, it) }.distinct()) {
            if (!HardwareBuffer.isSupported(1280, height, HardwareBuffer.YCBCR_420_888, 1, yuvUsage)) {
                LogManager.addLog("WARN", "video", "camera=$camera RAW output unavailable: YUV 1280x$height GPU to encoder unsupported")
                return emptyList()
            }
        }
        supported
    } catch (e: RuntimeException) {
        LogManager.addLog("WARN", "video", "camera=$camera RAW buffer query failed, using GPU: $e")
        emptyList()
    }
}

/** Четыре кодера для RAW или разбиения кадра на GPU. Очередь владеет только отложенными данными, слот возвращается в callback. */
internal class StreamRawCapture(
    private val handler: Handler, private val config: StreamCaptureConfig,
    private val valid: () -> Boolean, private val error: (String) -> Unit,
    send: (Long, Int, Boolean, Boolean, ByteBuffer) -> Boolean, recover: (String) -> Unit
) : AutoCloseable {
    private val count = config.stripeCount
    private val type = config.mode.videoCodec
    val timing = StreamFrameTrace(handler, if (config.gpuInput) "video" else "raw", count)
    private val queue = StreamStripeQueue(count, { pts, index, key, full, data ->
        val accepted = send(pts, index, key, full, data)
        timing.find(pts)?.lanes?.get(index)?.let { it.feed = System.nanoTime(); it.accepted = accepted }
        StreamFrameTrace.mark { "VC feed $pts $index $accepted" }
        accepted
    }, recover)
    private val resources = mutableListOf<VideoCodecResources>()
    private val surfaces = mutableListOf<Surface>()
    private val heights = IntArray(count) { stripeHeight(config.mode.height, it) }
    private val sync = AtomicBoolean()
    private val keys = StreamStripeKeys(count)
    private var running = true
    var drops: StreamEncoderDrops? = null
    val outputs: List<Surface> get() = surfaces
    private val probe = if (config.stripeInput != StreamStripeInput.RAW) null else
        Probe(count, ::begin, { issue -> handler.post { guard { error(issue) } } }).also { it.timing = timing.rawTiming() }

    fun begin(pts: Long) {
        if (!config.gpuInput) timing.begin(pts)
        // Запрашиваем KEY до первой подачи кадра, проверяем реальные флаги в очереди того же PTS.
        val started = keys.started
        val requested = keys.begin(pts, sync.getAndSet(false))
        if (started && requested != 0) resources.forEachIndexed { index, owner ->
            if (requested and (1 shl index) != 0)
                owner.codec.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
        }
        check(handler.post { guard {
            val now = System.nanoTime()
            drops?.input(pts, now)
            queue.begin(pts, now, requested)
        } })
    }

    private fun guard(block: () -> Unit) {
        if (!running || !valid()) return
        try { block() } catch (e: Exception) { error("stripes ${type.label}: $e") }
    }

    private val watchdog = object : Runnable {
        override fun run() = guard {
            queue.checkTimeout(System.nanoTime())
            handler.postDelayed(this, 100)
        }
    }

    /** Возвращает выход камеры для RAW. При входе через GPU кодеры доступны через outputs. */
    fun open(c: CameraCharacteristics, bitrate: Int): Surface? {
        check(config.latency == StreamCaptureLatency.FOUR_STRIPES) { "Unexpected encoder profile ${config.latency}" }
        for (i in heights.indices) {
            val codec = MediaCodec.createByCodecName(config.mode.codec)
            resources.add(VideoCodecResources(codec, config.mode.codec))
            val format = MediaFormat.createVideoFormat(type.mime, config.mode.width, heights[i]).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, laneRate(bitrate, i))
                setInteger(MediaFormat.KEY_FRAME_RATE, config.mode.outputFps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, config.mode.stripeInterval)
                setInteger(MediaFormat.KEY_PROFILE, checkNotNull(config.mode.encoderProfile))
                config.mode.encoderLevel?.let { setInteger(MediaFormat.KEY_LEVEL, it) }
                setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
                setInteger(MediaFormat.KEY_LATENCY, 0)
                setInteger(MediaFormat.KEY_PRIORITY, 0)
                setInteger(MediaFormat.KEY_OPERATING_RATE, config.mode.operatingRate)
                setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709)
                setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
                setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO)
            }
            codec.setCallback(Lane(i), handler)
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            surfaces.add(codec.createInputSurface())
            codec.start()
        }
        LogManager.addLog("INFO", "video", "stripes mode=${config.mode.label} input=${config.stripeInput} codec=${config.mode.codec} " +
            "cpu=${config.mode.software} profile=${config.mode.encoderProfile} heights=${heights.toList()} B=0 bitrate=$bitrate")
        handler.postDelayed(watchdog, 100)
        if (probe == null) return null
        val raw = c.streamRawSizes(config.mode.camera)
            .filter { !config.raw60 || Raw60.supported(config.mode.camera, it) }
            .minByOrNull { it.width.toLong() * it.height } ?: kotlin.error("No compatible RAW16 size")
        val activeRows = if (config.raw60) Raw60.ACTIVE_ROWS else raw.height
        LogManager.addLog("INFO", "video", "RAW16 input=$raw activeRows=$activeRows fps=${config.mode.fps}")
        return probe.open(c, raw.width, raw.height, activeRows, surfaces.toTypedArray(), heights)
    }

    private inner class Lane(val index: Int) : MediaCodec.Callback() {
        private var csd = byteArrayOf()
        private val partial = ByteArrayOutputStream()
        private var flags = 0
        private var pts = -1L
        private var last = -1L
        private var frames = 0
        private var ageUs = 0L

        override fun onInputBufferAvailable(codec: MediaCodec, slot: Int) {}
        override fun onError(codec: MediaCodec, e: MediaCodec.CodecException) = guard { error("stripe lane=$index ${e.diagnosticInfo}") }
        override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) = guard {
            LogManager.addLog("INFO", "video", "stripe output lane=$index format=$format")
            check(!format.containsKey(MediaFormat.KEY_MAX_B_FRAMES) || format.getInteger(MediaFormat.KEY_MAX_B_FRAMES) == 0) { "B frames enabled" }
            for (name in listOf("csd-0", "csd-1")) format.getByteBuffer(name)?.duplicate()?.let { b ->
                if (b.hasRemaining()) csd = type.mergeConfig(csd, ByteArray(b.remaining()).also { b.get(it) })
            }
        }

        override fun onOutputBufferAvailable(codec: MediaCodec, slot: Int, info: MediaCodec.BufferInfo) = guard {
            try {
                val outputNs = System.nanoTime()
                check(info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM == 0) { "Unexpected EOS lane=$index" }
                if (info.size == 0) return@guard
                check(info.size in 1..(H264AnnexB.MAX_FRAME - partial.size()))
                val b = checkNotNull(codec.getOutputBuffer(slot))
                b.position(info.offset)
                b.limit(info.offset + info.size)
                if (partial.size() == 0) { pts = info.presentationTimeUs; flags = 0 }
                check(pts == info.presentationTimeUs)
                flags = flags or info.flags
                val key = flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                val direct = !key && partial.size() == 0 && b.isDirect &&
                    flags and (MediaCodec.BUFFER_FLAG_CODEC_CONFIG or MediaCodec.BUFFER_FLAG_PARTIAL_FRAME) == 0
                val packet = if (direct) null else {
                    var bytes = ByteArray(info.size).also { b.get(it) }
                    if (info.flags and MediaCodec.BUFFER_FLAG_PARTIAL_FRAME != 0) {
                        partial.write(bytes)
                        return@guard
                    }
                    if (partial.size() > 0) {
                        partial.write(bytes)
                        bytes = partial.toByteArray()
                        partial.reset()
                    }
                    if (flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0) {
                        csd = type.mergeConfig(csd, bytes)
                        return@guard
                    }
                    if (key) type.keyFrame(bytes, csd, checkStream = true) else type.normalizeOwned(bytes)
                }
                check(pts > last) { "Reordered output lane=$index pts=$pts last=$last" }
                last = pts
                timing.find(pts)?.lanes?.get(index)?.let { it.encoded = outputNs; it.bytes = packet?.size ?: info.size }
                StreamFrameTrace.mark { "VC encoded $pts $index $outputNs" }
                if (index == 0 || index == count - 1) {
                    ageUs += System.nanoTime() / 1000 - pts
                    if (++frames == config.mode.outputFps) {
                        LogManager.addLog("DEBUG", "video", "stripe encoder lane=$index frames=$frames meanFromInputPtsUs=${ageUs / frames}")
                        frames = 0
                        ageUs = 0
                    }
                }
                drops?.output(pts, index)
                if (packet == null) queue.delta(pts, index, b, type)
                else queue.output(pts, index, key, packet)
            } finally { codec.releaseOutputBuffer(slot, false) }
        }
    }

    private fun laneRate(total: Int, i: Int) = (total.toLong() * heights[i] / config.mode.height).toInt().coerceAtLeast(config.mode.minimumBitrate)
    fun setPreview(next: Probe.Preview?) = probe?.setPreview(next)
    fun sensorUs(pts: Long) = probe?.sensorUs(pts) ?: 0L
    fun color(result: TotalCaptureResult) = probe?.color(result)
    fun requestKey() = sync.set(true)
    fun bitrate(target: Int) = resources.forEachIndexed { i, owner ->
        owner.codec.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, laneRate(target, i)) })
    }

    override fun close() {
        running = false
        handler.removeCallbacks(watchdog)
        probe?.close()
        resources.forEach { it.close() }
        resources.clear()
        surfaces.forEach { it.release() }
        surfaces.clear()
    }
}

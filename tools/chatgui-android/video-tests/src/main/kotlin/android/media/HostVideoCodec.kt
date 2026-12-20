package android.media

import android.view.Surface
import java.nio.ByteBuffer
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.ConcurrentLinkedQueue

/** Минимальный формат для настоящего StreamVideoCodec; данные сохраняются для проверки configure. */
class MediaFormat {
    companion object {
        const val MIMETYPE_AUDIO_AAC = "audio/mp4a-latm"
        const val KEY_MAX_FPS_TO_ENCODER = "max-fps-to-encoder"
        const val KEY_REPEAT_PREVIOUS_FRAME_AFTER = "repeat-previous-frame-after"
        const val KEY_MIME = "mime"; const val KEY_WIDTH = "width"; const val KEY_HEIGHT = "height"
        const val KEY_ROTATION = "rotation"; const val KEY_MAX_INPUT_SIZE = "max-input-size"
        const val KEY_LOW_LATENCY = "low-latency"
        const val KEY_OPERATING_RATE = "operating-rate"
        const val KEY_PRIORITY = "priority"
        const val KEY_LATENCY = "latency"
        const val KEY_COLOR_FORMAT = "color"; const val KEY_PROFILE = "profile"; const val KEY_BIT_RATE = "bitrate"
        const val KEY_LEVEL = "level"
        const val KEY_BITRATE_MODE = "bitrate-mode"
        const val KEY_FRAME_RATE = "fps"; const val KEY_I_FRAME_INTERVAL = "interval"; const val KEY_MAX_B_FRAMES = "bframes"
        const val KEY_COLOR_STANDARD = "color-standard"; const val COLOR_STANDARD_BT709 = 1
        const val KEY_COLOR_RANGE = "color-range"; const val COLOR_RANGE_LIMITED = 2
        const val KEY_COLOR_TRANSFER = "color-transfer"; const val COLOR_TRANSFER_SDR_VIDEO = 3
        fun createVideoFormat(mime: String, width: Int, height: Int) = MediaFormat().apply {
            values[KEY_MIME] = mime
            setInteger(KEY_WIDTH, width)
            setInteger(KEY_HEIGHT, height)
        }
    }
    val values = mutableMapOf<String, Any>()
    fun setFloat(key: String, value: Float) { values[key] = value }
    fun setLong(key: String, value: Long) { values[key] = value }
    fun setInteger(key: String, value: Int) { values[key] = value }
    fun setByteBuffer(key: String, value: ByteBuffer) { values[key] = value }
    fun getByteBuffer(key: String) = values[key] as? ByteBuffer
    fun containsKey(key: String) = values.containsKey(key)
    fun getString(key: String) = values[key] as? String
    fun getInteger(key: String) = values[key] as Int
}
class MediaCodecInfo(val name: String = "host.decoder") {
    val isEncoder = false
    val isHardwareAccelerated = true
    val supportedTypes = arrayOf("video/avc", "video/hevc")
    fun getCapabilitiesForType(type: String) = CodecCapabilities()
    object EncoderCapabilities { const val BITRATE_MODE_CBR = 2 }
    class CodecCapabilities {
        companion object { const val FEATURE_LowLatency = "low-latency"; const val COLOR_FormatSurface = 0x7f000789 }
        fun isFormatSupported(format: MediaFormat) = true
        fun isFeatureSupported(name: String) = false
    }
    object CodecProfileLevel {
    const val AVCProfileBaseline = 1; const val AVCProfileConstrainedBaseline = 65_536
    const val HEVCProfileMain = 1; const val VP9Profile0 = 1; const val AV1ProfileMain8 = 1
} }
class MediaCodecList(kind: Int) {
    companion object { const val REGULAR_CODECS = 0; var names = listOf("host.decoder") }
    val codecInfos get() = names.map { MediaCodecInfo(it) }.toTypedArray()
    fun findDecoderForFormat(format: MediaFormat) = names.firstOrNull()
}

/** Настоящий RX получает input/output и EOS; тест задаёт отказы платформенных API, без декодирования bitstream. */
class MediaCodec private constructor(val name: String) {
    companion object {
        const val BUFFER_FLAG_END_OF_STREAM = 4; const val INFO_OUTPUT_FORMAT_CHANGED = -2
        const val BUFFER_FLAG_CODEC_CONFIG = 2; const val BUFFER_FLAG_PARTIAL_FRAME = 8; const val BUFFER_FLAG_KEY_FRAME = 1
        const val CONFIGURE_FLAG_ENCODE = 1; const val PARAMETER_KEY_VIDEO_BITRATE = "bitrate"; const val PARAMETER_KEY_REQUEST_SYNC_FRAME = "sync"
        val created = CopyOnWriteArrayList<MediaCodec>()
        @Volatile var nextFailures = emptySet<String>()
        @Volatile var onInput: () -> Unit = {}
        @Volatile var outputDelayMs = 0L
        fun createByCodecName(name: String): MediaCodec {
            check("create" !in nextFailures) { "decoder create failed" }
            return MediaCodec(name).also { created.add(it) }
        }
    }
    class BufferInfo { var size = 0; var flags = 0; var presentationTimeUs = 0L; var offset = 0 }
    class CodecException(val diagnosticInfo: String) : Exception(diagnosticInfo)
    abstract class Callback {
        abstract fun onInputBufferAvailable(codec: MediaCodec, index: Int)
        abstract fun onError(codec: MediaCodec, error: CodecException)
        abstract fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat)
        abstract fun onOutputBufferAvailable(codec: MediaCodec, index: Int, info: BufferInfo)
    }
    var callback: Callback? = null
        private set
    private var callbackHandler: android.os.Handler? = null
    private val encoded = mutableMapOf<Int, ByteBuffer>()
    private data class Frame(val pts: Long, val size: Int, val flags: Int)
    private val queued = ConcurrentLinkedQueue<Frame>()
    private val pending = java.util.concurrent.ConcurrentHashMap<Int, Frame>()
    private val input = ByteBuffer.allocate(4096)
    private var index = 0
    private var encoding = false
    @Volatile var failures = nextFailures
    @Volatile var released = false
        private set
    @Volatile var started = false
        private set
    var releaseCalls = 0
        private set
    var stopCalls = 0
        private set
    var configuredSurface: Surface? = null
        private set
    var configuredFormat: MediaFormat? = null
        private set
    var bitrateMode: Int? = null
    var frameRate = 0
        private set
    @Volatile var bitrate = 0
        private set
    var inputSurface: Surface? = null
        private set
    var renderedPts = ConcurrentLinkedQueue<Long>()
    val outputFormat = MediaFormat()
    private fun access(operation: String) {
        check(!released) { "decoder already released: $operation" }
        check(operation !in failures) { "decoder failed: $operation" }
    }
    fun configure(format: MediaFormat, surface: Surface?, crypto: Any?, flags: Int) {
        access("configure"); configuredSurface = surface; configuredFormat = format; access("configure after")
        encoding = flags and CONFIGURE_FLAG_ENCODE != 0
        if (format.containsKey(MediaFormat.KEY_BITRATE_MODE)) bitrateMode = format.getInteger(MediaFormat.KEY_BITRATE_MODE)
        if (format.containsKey(MediaFormat.KEY_FRAME_RATE)) frameRate = format.getInteger(MediaFormat.KEY_FRAME_RATE)
        if (format.containsKey(MediaFormat.KEY_BIT_RATE)) bitrate = format.getInteger(MediaFormat.KEY_BIT_RATE)
    }
    fun start() {
        access("start"); started = true; access("start after")
        if (!encoding) callbackHandler?.post { callback!!.onInputBufferAvailable(this, 0) }
    }
    fun setCallback(value: Callback, handler: android.os.Handler) {
        access("callback"); callback = value; callbackHandler = handler; access("callback after")
    }
    fun createInputSurface(): Surface { access("input surface"); return Surface().also { inputSurface = it } }
    var syncRequests = 0
        private set
    fun setParameters(bundle: android.os.Bundle) {
        if (PARAMETER_KEY_REQUEST_SYNC_FRAME in bundle.values) syncRequests++
        access("parameters"); (bundle.values[PARAMETER_KEY_VIDEO_BITRATE] as? Int)?.let { bitrate = it }
    }
    fun emitFormat(format: MediaFormat) { callbackHandler!!.post { callback!!.onOutputFormatChanged(this, format) } }
    fun emitFrame(data: ByteArray, pts: Long = System.nanoTime() / 1000, flags: Int = BUFFER_FLAG_KEY_FRAME, direct: Boolean = false) {
        callbackHandler!!.post {
            val index = ++index
            val offset = if (direct) 7 else 0
            encoded[index] = if (!direct) ByteBuffer.wrap(data) else ByteBuffer.allocateDirect(data.size + 16).apply {
                position(offset)
                put(data)
                clear()
            }.asReadOnlyBuffer()
            callback!!.onOutputBufferAvailable(this, index, BufferInfo().also {
                it.presentationTimeUs = pts; it.size = data.size; it.flags = flags; it.offset = offset
            })
        }
    }
    fun getOutputBuffer(index: Int): ByteBuffer = checkNotNull(encoded[index])
    fun stop() { stopCalls++; access("stop"); started = false }
    fun release() {
        releaseCalls++; check("release" !in failures) { "decoder release failed" }
        released = true; started = false
        check("release after" !in failures) { "decoder release failed after effect" }
    }
    fun dequeueInputBuffer(timeout: Long): Int { onInput(); access("input"); return 0 }
    fun setOnFrameRenderedListener(listener: ((MediaCodec, Long, Long) -> Unit)?, handler: android.os.Handler?) {}
    fun getInputBuffer(index: Int): ByteBuffer { access("input buffer"); input.clear(); return input }
    fun queueInputBuffer(index: Int, offset: Int, size: Int, pts: Long, flags: Int) {
        access("queue")
        val frame = Frame(pts, size, flags)
        if (callback == null) queued.add(frame)
        else {
            val slot = ++this.index
            pending[slot] = frame
            callbackHandler!!.post {
                if (outputDelayMs > 0) Thread.sleep(outputDelayMs)
                val info = BufferInfo().also { it.presentationTimeUs = pts; it.size = size; it.flags = flags }
                callback!!.onOutputBufferAvailable(this, slot, info)
                if (flags and BUFFER_FLAG_END_OF_STREAM == 0) callback!!.onInputBufferAvailable(this, index)
            }
        }
    }
    fun dequeueOutputBuffer(info: BufferInfo, timeout: Long): Int {
        access("output")
        val frame = queued.poll() ?: return -1
        info.size = frame.size; info.presentationTimeUs = frame.pts; info.flags = frame.flags
        pending[++index] = frame
        return index
    }
    fun releaseOutputBuffer(index: Int, render: Boolean) {
        access("render")
        if (encoded.remove(index) != null) return
        val frame = checkNotNull(pending.remove(index))
        if (render) { renderedPts.add(frame.pts); configuredSurface?.rendered?.invoke(frame.pts) }
    }
    fun releaseOutputBuffer(index: Int, renderTimestampNs: Long) = releaseOutputBuffer(index, true)
}

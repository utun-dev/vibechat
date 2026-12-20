package com.utun.chat.data

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CameraAccessException
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.CaptureResult
import android.hardware.camera2.TotalCaptureResult
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.os.SystemClock
import android.util.Range
import android.view.OrientationEventListener
import android.view.Surface
import java.nio.ByteBuffer
import java.io.ByteArrayOutputStream
import java.util.concurrent.ConcurrentHashMap

internal fun CameraCharacteristics.streamCameraPose() = StreamPreviewCamera(get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0,
    get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_FRONT)

/** До старта и в эфире сохраняем пропорции сенсора. Только constrained session требует полного размера видео. */
internal fun CameraCharacteristics.streamPreviewFormat(mode: StreamCaptureMode, constrained: Boolean, gpu: Boolean = false): StreamPreviewFormat {
    val map = get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: error("Missing preview stream map")
    val size = if (constrained) android.util.Size(mode.width, mode.height) else
        map.getOutputSizes(SurfaceTexture::class.java).orEmpty().filter {
            it.width <= minOf(mode.width, 1280) && it.height <= minOf(mode.height, 720) &&
                it.width.toLong() * mode.height == it.height.toLong() * mode.width
        }.maxByOrNull { it.width * it.height } ?: error("No compatible camera preview size for ${mode.label}")
    return StreamPreviewFormat(size.width, size.height, streamCameraPose(),
        get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE) == CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME,
        gpu = gpu)
}

internal fun CaptureRequest.Builder.streamExposure(iso: Int, fps: Int) {
    set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_OFF)
    set(CaptureRequest.SENSOR_FRAME_DURATION, 1_000_000_000L / fps)
    set(CaptureRequest.SENSOR_EXPOSURE_TIME, 4_000_000L)
    set(CaptureRequest.SENSOR_SENSITIVITY, iso)
}

/** Пассивный владелец: сервис сохраняет его до start на main. Camera/codec принадлежат HandlerThread;
 * микрофон и origin сохраняются при смене видео. Поколения отсеивают старые callbacks.
 * stop=true подтверждает все SDK/native DSP ресурсы; false сохраняет engine для повторного stop.
 */
class StreamCaptureEngine(
    private val context: Context, private val id: Long, private val group: String,
    private val initialConfig: StreamCaptureConfig, private val microphone: Boolean, private val preview: StreamPreview,
    initialAudioCompressor: RadioCompressorSettings,
    private val ready: (StreamCaptureConfig, Boolean) -> Unit, private val failure: (String) -> Unit
) {
    companion object { private val retained = ConcurrentHashMap.newKeySet<StreamCaptureEngine>() }
    private val thread = HandlerThread("stream-camera")
    private lateinit var handler: Handler
    private var started = false
    private val manager = context.getSystemService(CameraManager::class.java)
    private var camera: CameraDevice? = null
    private var session: CameraCaptureSession? = null
    private var encoderDrops: StreamEncoderDrops? = null
    private var rawCapture: StreamRawCapture? = null
    private var encoderResources: VideoCodecResources? = null
    private val encoder: MediaCodec? get() = encoderResources?.codec
    @Volatile internal var projection: ScreenProjection? = null
    private var input: Surface? = null
    private var activeConfig: StreamCaptureConfig? = null
    private var previewTarget: StreamPreviewTarget? = null
    private var sessionGeneration = 0L
    private val cameraSessions = mutableMapOf<Long, Pair<CameraDevice, (String) -> Unit>>()
    private var audioCapture: MicrophoneCapture.Subscription? = null
    private var audioThread: Thread? = null
    @Volatile private var audioRunning = false
    @Volatile private var audioMuted = false
    @Volatile private var audioUnmutedAtNs = 0L // Не отправляем PCM, уже накопленный до снятия mute.
    private val audioAdmission = Any() // Мьют не должен оставить активным VAD кадра, который уже кодируется.
    @Volatile var audioCompressorSettings = initialAudioCompressor
    @Volatile private var stopped = false
    @Volatile private var stopping = false
    private var terminalFailure = false
    private val closingCameras = linkedSetOf<CameraDevice>()
    private val closedCameras = linkedSetOf<CameraDevice>()
    private val ownedSessions = linkedMapOf<CameraCaptureSession, CameraDevice>()
    private val closingSessions = linkedSetOf<CameraCaptureSession>()
    private var cleanupQueued = false
    private var cleanupDue = 0L
    private var cleanupDelay = 250L
    private val cleanupTask = Runnable { synchronized(this) { cleanupQueued = false }; cleanupResources() }
    private var opening = false
    private var openingGeneration = 0L
    private var releaseDone: (() -> Unit)? = null
    private var videoReleasing = false
    private var videoReleaseSince = 0L
    private var slowReleaseReported = false
    private var stopVideoRequested = false
    private var generation = 0L
    private var videoRevision = 0L
    private var videoRotation = 0
    private var turnKeyRequested = false
    private var lastSingleKey = -1L
    private var singleDeltaSeen = false
    private var bestEncodeAge = Long.MAX_VALUE
    private var backlogSince = 0L
    private val orientation = CallVideoOrientation()
    private var orientationEnabled = false
    private val orientationListener = object : OrientationEventListener(context) {
        override fun onOrientationChanged(angle: Int) {
            if (!handler.post {
                if (orientationEnabled && orientation.observe(angle, SystemClock.elapsedRealtime())) logOrientation()
            }) LogManager.addLog("WARN", "video", "stream orientation after capture worker stopped id=$id")
        }
    }
    private var lastGood: StreamCaptureConfig? = null
    private var reverting = false
    private var waitingFirst = true
    private var confirming = false
    private var confirmStartNs = 0L
    private var confirmPts = 0L
    private var confirmFrames = 0L
    private var switchStartedNs = 0L
    private var originNs = 0L
    private var csd = byteArrayOf()
    private val partial = ByteArrayOutputStream()
    private val partialConfig = ByteArrayOutputStream()
    private var partialPts = 0L
    private var partialKey = false
    private var requireKey = true
    private var lastKeyRequest = 0L
    private var frames = 0L
    private var dropped = 0L
    private var encodedFrames = 0L
    private var bytesSent = 0L
    private var sensorToFeedUs = 0L
    private var timedFrames = 0
    private var reportNs = 0L
    private var reportFrames = 0L
    private var reportBytes = 0L
    private var lastPts = -1L
    private var appliedBitrate = 0
    private var previewGpu: StreamCameraPreviewGpu? = null
    private var directTiming: StreamFrameTrace? = null

    /** Счётчики одной попытки захвата, включая время ожидания первого кадра. Обновляет только capture handler. */
    private class CaptureProgress(val mode: StreamCaptureMode, val encodedBase: Long, val sentBase: Long) {
        var starts = 0L
        var results = 0L
        var failures = 0L
        var lostEncoder = 0L
        var lostPreview = 0L
        var batch = 0
        var preview = false
        var gaps = 0L
        var maxIntervalUs = 0L
    }
    private var progress = CaptureProgress(initialConfig.mode, 0, 0)

    private fun captureProgress(): String = with(progress) {
        "batch=$batch preview=$preview starts=$starts results=$results failures=$failures lostEncoder=$lostEncoder " +
            "lostPreview=$lostPreview encoded=${encodedFrames - encodedBase} sent=${frames - sentBase} " +
            "ptsGaps=$gaps maxPtsIntervalUs=$maxIntervalUs"
    }

    private fun logOrientation() {
        LogManager.addLog("INFO", "video", "stream device orientation id=$id degrees=${orientation.degrees} mode=${activeConfig?.orientation}")
    }

    private fun observeOrientation(enabled: Boolean) {
        if (orientationEnabled == enabled) return
        orientation.resetPending()
        if (!enabled) { orientationListener.disable(); orientationEnabled = false }
        else if (orientationListener.canDetectOrientation()) { orientationEnabled = true; orientationListener.enable() }
        else LogManager.addLog("WARN", "video", "stream orientation sensor unavailable id=$id; using ${orientation.degrees}")
        LogManager.videoTrace("stream orientation monitoring id=$id enabled=$enabled")
    }

    fun start() {
        check(Looper.myLooper() == Looper.getMainLooper() && !stopping && !stopped) { "Capture start requires main and a live owner" }
        if (started) { LogManager.addLog("WARN", "stream", "duplicate capture start id=$id"); return }
        started = true; thread.start(); handler = Handler(thread.looper)
        preview.bind { target ->
            if (!handler.post {
                if (target?.released == true) { LogManager.addLog("WARN", "video", "cancelled preview command id=$id"); return@post }
                if (stopping || stopped || terminalFailure) { target?.release(); return@post }
                if (target == null && previewTarget == null) return@post
                if (previewTarget?.released != true && target?.sameSource(previewTarget) == true) { target.release(); return@post }
                val previous = previewTarget; previewTarget = target; previous?.release()
                val config = activeConfig; val device = camera
                LogManager.videoTrace("preview output change id=$id target=${target?.let(System::identityHashCode)} " +
                    "generation=$generation camera=${device != null} opening=$opening")
                if (config != null && (config.stripeCount > 0 || config.gpuInput)) {
                    if (!videoReleasing) previewGpu?.attach(target?.retain())
                    preview.update(preview.state.value.format, active = target != null && progress.preview, failed = preview.state.value.failed)
                } else if (device != null && config != null && current(generation)) createSession(device, config, generation)
            }) {
                LogManager.addLog("WARN", "video", "preview command rejected id=$id capture handler stopped")
                target?.release()
            }
        }
        check(handler.post {
            if (stopping || stopped) return@post
            try {
                val mode = initialConfig.mode
                val pose = if (mode.screen) StreamPreviewCamera(0, false) else manager.getCameraCharacteristics(mode.camera).streamCameraPose()
                val rotation = if (mode.screen) 0 else initialConfig.orientation.sensorRotation(pose.sensor, pose.front, orientation.degrees)
                check(!initialConfig.fastVideo || (!microphone && mode.fastCapable)) { "Fast video requires hardware AVC 720p60 without audio" }
                check(NativeLib.streamOpen(id, group, width = mode.width, height = mode.height, rotation = rotation, audio = microphone,
                    videoCodec = mode.videoCodec.id, fastVideo = initialConfig.fastVideo, stripes = initialConfig.stripeCount)) { "Publisher open rejected" }
                originNs = System.nanoTime()
                if (microphone) startAudio()
                configure(initialConfig)
            } catch (e: Exception) { failed("setup: ${e.message}") }
        }) { LogManager.addLog("ERROR", "stream", "capture startup post rejected id=$id; partial owner retained"); "Capture start rejected" }
    }

    fun change(config: StreamCaptureConfig) {
        check(::handler.isInitialized) { "Capture change before start" }
        check(handler.post {
            if (stopping || stopped || terminalFailure || waitingFirst || confirming || releaseDone != null) {
                LogManager.addLog("WARN", "video", "capture change rejected id=$id busy=$waitingFirst stopping=$stopping"); return@post
            }
            if (config == lastGood) { ready(config, false); return@post }
            val previous = lastGood
            if (previous != null && config.mode == previous.mode &&
                config.copy(orientation = previous.orientation, videoBitrate = previous.videoBitrate) == previous) {
                try {
                    if (config.videoBitrate != previous.videoBitrate) {
                        val target = videoRate(config)
                        rawCapture?.bitrate(target) ?: encoder!!.setParameters(Bundle().apply {
                            putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, target)
                        })
                        appliedBitrate = target
                    }
                    observeOrientation(!config.mode.screen && config.orientation == StreamOrientation.AUTO)
                    if (config.stripeCount > 0 && config.orientation != previous.orientation) {
                        requestKey(immediate = true)
                        turnKeyRequested = true
                    }
                    lastGood = config; activeConfig = config; ready(config, false)
                    LogManager.addLog("INFO", "video", "live capture settings id=$id revision=$videoRevision orientation=${config.orientation} " +
                        "nominal=${config.bitrate} target=$appliedBitrate")
                    return@post
                } catch (e: Exception) {
                    LogManager.addLog("WARN", "video", "live capture settings refused id=$id target=${config.bitrate}; reconfigure: ${e.message}")
                }
            }
            waitingFirst = true; reverting = false; switchStartedNs = System.nanoTime()
            LogManager.addLog("INFO", "video", "switch capture id=$id camera=${config.mode.camera} ${config.mode.label} " +
                "orientation=${config.orientation} latency=${config.latency} stripeInput=${previous?.stripeInput}->${config.stripeInput}")
            releaseVideo { configure(config) }
        }) { LogManager.addLog("ERROR", "video", "capture change post rejected id=$id"); "Capture change rejected" }
    }

    @SuppressLint("MissingPermission")
    private fun configure(config: StreamCaptureConfig) {
        if (stopping || stopped || terminalFailure) return
        val mode = config.mode
        val token = ++generation
        progress = CaptureProgress(mode, encodedFrames, frames)
        try {
            check(config.latency == initialConfig.latency && config.fastVideo == initialConfig.fastVideo &&
                (!config.fastVideo || mode.fastCapable)) { "Incompatible capture profile latency=${config.latency} fast=${config.fastVideo}" }
            val target = videoRate(config)
            check(++videoRevision <= 0xffffffffL) { "Video revision exhausted" }
            val cameraPose = if (mode.screen) StreamPreviewCamera(0, false) else manager.getCameraCharacteristics(mode.camera).streamCameraPose()
            videoRotation = if (mode.screen) 0 else config.orientation.sensorRotation(cameraPose.sensor, cameraPose.front, orientation.degrees)
            activeConfig = config
            encoderDrops = if (mode.screen) null else StreamEncoderDrops(config.stripeCount.coerceAtLeast(1),
                directCamera = config.directCamera, fixedFps = if (mode.minimumFps == mode.fps && !config.directCamera) mode.outputFps else 0)
            StreamController.encoderLoss(id, 0, 0, 0)
            encoderDrops?.let { monitorDrops(token, it) }
            observeOrientation(!mode.screen && config.orientation == StreamOrientation.AUTO)
            preview.update(null)
            LogManager.videoTrace("capture camera id=$id revision=$videoRevision generation=$token camera=${mode.camera} " +
                "sensor=${cameraPose.sensor} front=${cameraPose.front} orientation=${config.orientation} broadcastRotation=$videoRotation")
            csd = byteArrayOf(); partial.reset(); partialConfig.reset(); requireKey = true; lastKeyRequest = 0; waitingFirst = true
            turnKeyRequested = false; lastSingleKey = -1L; singleDeltaSeen = false
            bestEncodeAge = Long.MAX_VALUE; backlogSince = 0L
            confirming = mode.highSpeed || config.gpuInput || config.raw60 || (config.stripeCount > 0 && mode.software)
            confirmStartNs = 0
            sensorToFeedUs = 0L; timedFrames = 0
            reportNs = System.nanoTime(); reportFrames = encodedFrames; reportBytes = bytesSent
            if (switchStartedNs == 0L) switchStartedNs = reportNs
            if (config.stripeInput != null) {
                val raw = StreamRawCapture(handler, config, { current(token) }, { captureError(token, it) },
                    { stamp, lane, key, full, data -> publishStripe(config, cameraPose, stamp, lane, key, full, data) },
                    { reason ->
                        if (++dropped == 1L || dropped % 30 == 0L) LogManager.addLog("WARN", "video", "stripes recovery id=$id drops=$dropped $reason")
                        requestKey()
                    })
                raw.timing.stats = preview.stats
                raw.drops = encoderDrops
                rawCapture = raw
                appliedBitrate = target
                input = raw.open(manager.getCameraCharacteristics(mode.camera), target)
            } else openEncoder(config, token, target, cameraPose)
            if (mode.screen) {
                checkNotNull(projection).attach(checkNotNull(input), mode.width, mode.height)
                monitorScreen(token, mode)
                check(handler.postDelayed({ if (current(token) && waitingFirst) captureError(token, "screen keyframe timeout") }, 8000))
                return
            }
            opening = true; openingGeneration = token
            try {
                manager.openCamera(mode.camera, object : CameraDevice.StateCallback() {
                    override fun onOpened(device: CameraDevice) {
                        if (device in closedCameras) { LogManager.addLog("WARN", "video", "closed capture camera callback ignored id=$id token=$token"); return }
                        if (openingGeneration == token) opening = false
                        if (!current(token)) { closingCameras.add(device); queueCleanup(0); return }
                        camera = device
                        createSession(device, config, token)
                    }
                    override fun onClosed(device: CameraDevice) {
                        if (!closedCameras.add(device)) { LogManager.videoTrace("duplicate capture camera close id=$id token=$token"); return }
                        if (camera === device) camera = null
                        closingCameras.remove(device)
                        val pending = cameraSessions.values.filter { it.first === device }.map { it.second }
                        LogManager.videoTrace("camera closed id=$id generation=$token retiringSessions=${pending.size}")
                        pending.forEach { it("cameraClosed") }
                        if (session?.let { ownedSessions[it] === device } == true) session = null
                        ownedSessions.entries.removeAll { it.value === device }; closingSessions.removeAll { it !in ownedSessions }
                        queueCleanup(0)
                    }
                    override fun onDisconnected(device: CameraDevice) { cameraFailure(device, token, "camera disconnected") }
                    override fun onError(device: CameraDevice, error: Int) { cameraFailure(device, token, "camera error=$error") }
                }, handler)
            } catch (e: Exception) {
                val awaitsCallback = e is CameraAccessException && e.reason in listOf(CameraAccessException.CAMERA_IN_USE,
                    CameraAccessException.CAMERA_DISABLED, CameraAccessException.CAMERA_DISCONNECTED)
                if (!awaitsCallback && openingGeneration == token) opening = false
                LogManager.addLog("ERROR", "video", "capture camera open failed id=$id token=$token awaitingCallback=$awaitsCallback: $e")
                throw e
            }
            check(handler.postDelayed({ if (current(token) && (waitingFirst || confirming))
                captureError(token, "keyframe/capture rate validation timeout") }, 8000)) { "Capture validation timer rejected" }
        } catch (e: Exception) { captureError(token, "video setup: ${e.message}") }
    }

    private fun monitorDrops(token: Long, drops: StreamEncoderDrops) {
        val timer = object : Runnable {
            override fun run() {
                if (!current(token)) return
                drops.poll(System.nanoTime()) { sample ->
                    if (sample.overload) {
                        val percent = "%.2f".format(100.0 * sample.lost / sample.expected)
                        LogManager.addLog("ERROR", "video", "video frame loss id=$id codec=${progress.mode.codec} mode=${progress.mode.label} " +
                            "lost=${sample.lost}/${sample.expected} ($percent%) beforeEncoder=${sample.expected - sample.submitted} encoder=${sample.encoderLost}")
                    }
                    StreamController.encoderLoss(id, sample.lost, sample.expected, sample.encoderLost)
                }
                if (!handler.postDelayed(this, 250)) LogManager.addLog("ERROR", "video", "encoder drop timer rejected id=$id")
            }
        }
        timer.run()
    }

    private fun openEncoder(config: StreamCaptureConfig, token: Long, target: Int, cameraPose: StreamPreviewCamera) {
        val mode = config.mode
        val cbr = config.singleStripe && mode.outputFps == 60 && mode.supportsCbr
        val format = MediaFormat.createVideoFormat(mode.videoCodec.mime, mode.width, mode.height).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            if (mode.screen) {
                setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 200_000L)
                if (Build.VERSION.SDK_INT >= 29) setFloat(MediaFormat.KEY_MAX_FPS_TO_ENCODER, mode.fps.toFloat())
            }
            mode.encoderProfile?.let { setInteger(MediaFormat.KEY_PROFILE, it) }
            mode.encoderLevel?.let { setInteger(MediaFormat.KEY_LEVEL, it) }
            setInteger(MediaFormat.KEY_BIT_RATE, target)
            if (cbr) setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
            setInteger(MediaFormat.KEY_FRAME_RATE, mode.outputFps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, if (config.singleStripe) mode.stripeInterval else 1)
            if (Build.VERSION.SDK_INT >= 29) setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
            if (config.singleStripe) {
                setInteger(MediaFormat.KEY_PRIORITY, 0)
                setInteger(MediaFormat.KEY_OPERATING_RATE, mode.operatingRate)
            }
            if (config.fastVideo || config.singleStripe) setInteger(MediaFormat.KEY_LATENCY, 0)
        }
        encoderResources = VideoCodecResources(MediaCodec.createByCodecName(mode.codec), mode.codec)
        appliedBitrate = target
        encoder!!.also { codec ->
            codec.setCallback(object : MediaCodec.Callback() {
                override fun onInputBufferAvailable(codec: MediaCodec, index: Int) {}
                override fun onError(codec: MediaCodec, error: MediaCodec.CodecException) { captureError(token, "encoder: ${error.diagnosticInfo}") }
                override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) {
                    if (!current(token)) return
                    try {
                        csd = listOf("csd-0", "csd-1").mapNotNull { name -> format.getByteBuffer(name)?.duplicate()?.let { b ->
                            if (b.hasRemaining()) ByteArray(b.remaining()).also { b.get(it) }.let(mode.videoCodec::normalize) else null
                        } }.fold(byteArrayOf()) { a, b -> a + b }
                        check(csd.size <= StreamVideoCodec.MAX_CONFIG) { "Codec configuration too large" }
                        if (config.fastVideo || config.singleStripe) {
                            fun actual(key: String) = if (format.containsKey(key)) format.getInteger(key) else null
                            val latency = actual(MediaFormat.KEY_LATENCY); val bFrames = actual(MediaFormat.KEY_MAX_B_FRAMES)
                            val profile = actual(MediaFormat.KEY_PROFILE)
                            LogManager.addLog(if (latency == 0) "INFO" else "WARN", "video", "fast encoder id=$id codec=${codec.name} " +
                                "cbr=$cbr requestedLatency=0 actualLatency=${latency ?: "unreported"} requestedB=0 actualB=${bFrames ?: "unreported"} " +
                                "requestedProfile=${mode.encoderProfile} actualProfile=$profile requestedOperatingRate=${if (config.singleStripe) mode.operatingRate else "default"} surface=true")
                            check(bFrames == null || bFrames == 0) { "Fast encoder reports B frames=$bFrames" }
                            check(!config.fastVideo || profile == null || profile == MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline ||
                                profile == MediaCodecInfo.CodecProfileLevel.AVCProfileConstrainedBaseline) { "Fast encoder used profile=$profile" }
                        }
                        LogManager.addLog("INFO", "video", "encoder format id=$id generation=$token codec=${codec.name} csd=${csd.size} format=$format")
                    } catch (e: Exception) { captureError(token, "encoder format: ${e.message}") }
                }
                override fun onOutputBufferAvailable(codec: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
                    if (!current(token)) return
                    var problem: String? = null
                    try {
                        if (info.size > 0) {
                            val buffer = codec.getOutputBuffer(index) ?: error("Missing video encoder output")
                            buffer.position(info.offset); buffer.limit(info.offset + info.size)
                            if (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0) {
                                val bytes = ByteArray(info.size).also { buffer.get(it) }
                                check(partialConfig.size() + bytes.size <= StreamVideoCodec.MAX_CONFIG)
                                partialConfig.write(bytes)
                                if (info.flags and MediaCodec.BUFFER_FLAG_PARTIAL_FRAME == 0) {
                                    csd = mode.videoCodec.mergeConfig(csd, partialConfig.toByteArray()); partialConfig.reset()
                                }
                            } else encoded(buffer, info, config, cameraPose, token)
                        }
                        if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) problem = "unexpected encoder EOS"
                    } catch (e: Exception) { problem = "encoded frame: ${e.message}" }
                    finally {
                        try { codec.releaseOutputBuffer(index, false) }
                        catch (e: Exception) { problem = "encoder output release: ${e.message}" }
                    }
                    problem?.let { captureError(token, it) }
                }
            }, handler)
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            input = codec.createInputSurface(); codec.start()
        }
    }

    /** Угол фиксируем один раз на PTS. Кодер продолжает выдавать кадры в координатах сенсора. */
    private fun updateRotation(pose: StreamPreviewCamera, pts: Long, fullKey: Boolean) {
        val config = checkNotNull(activeConfig)
        if (config.mode.screen) return
        if (orientationEnabled && orientation.confirm(SystemClock.elapsedRealtime())) logOrientation()
        val rotation = config.orientation.sensorRotation(pose.sensor, pose.front, orientation.degrees)
        if (rotation == videoRotation) { turnKeyRequested = false; return }
        if (config.stripeCount > 0 && !fullKey) {
            // До первого общего KEY продолжаем публиковать все опоры в прежнем повороте.
            requestKey(immediate = !turnKeyRequested)
            turnKeyRequested = true
            return
        }
        turnKeyRequested = false
        LogManager.addLog("INFO", "video", "stream rotation id=$id revision=$videoRevision device=${orientation.degrees} " +
            "sensor=${pose.sensor} front=${pose.front} rotation=$videoRotation->$rotation pts=$pts stripes=${config.stripeCount}")
        videoRotation = rotation
    }

    private fun publishStripe(config: StreamCaptureConfig, pose: StreamPreviewCamera, stamp: Long,
                              lane: Int, key: Boolean, full: Boolean, data: ByteBuffer): Boolean {
        val pts = stamp - originNs / 1000
        if (lane == 0) {
            check(pts > lastPts && pts >= 0) { "stripes pts=$pts last=$lastPts" }
            lastPts = pts
            updateRotation(pose, pts, full)
        }
        check(pts == lastPts)
        val sensorUs = if (config.raw60 && lane + 1 == config.stripeCount) rawCapture?.sensorUs(stamp) ?: 0L else 0L
        val mode = config.mode
        val size = data.remaining()
        val direct = if (data.isDirect) NativeLib.streamFeedDelta(id, pts, data, data.position(), size, videoRevision,
            mode.width, mode.height, videoRotation, microphone, mode.videoCodec.id, config.stripeCount, lane, sensorUs, stamp) else 2
        val rc = if (direct != 2) direct else {
            // Отложенный пакет уже нормализован. Для length-prefixed из слота это первая копия.
            val packet = if (data.isDirect) mode.videoCodec.normalizeOwned(ByteArray(size).also { data.get(it) }) else data.array()
            NativeLib.streamStripe(id, pts, key, full, packet, videoRevision, mode.width, mode.height, videoRotation, microphone,
                mode.videoCodec.id, config.stripeCount, lane, sensorUs, stamp)
        }
        LogManager.videoTrace { "stripes feed id=$id pts=$pts lane=$lane key=$key full=$full bytes=$size direct=${direct != 2} " +
            "status=$rc elapsedUs=${System.nanoTime()/1000-stamp}" }
        check(rc >= 0) { "stripes publisher detached" }
        if (rc == 0) return false
        bytesSent += size
        if (lane + 1 == config.stripeCount) {
            preview.stats.sent.incrementAndGet()
            frames++
            encodedFrames++
            if (waitingFirst) {
                check(full)
                waitingFirst = false
                confirmStartNs = System.nanoTime(); confirmFrames = encodedFrames; confirmPts = pts
                if (!confirming) confirmed(config, videoRevision, pts)
            }
            val now = System.nanoTime()
            if (sensorUs > 0) {
                sensorToFeedUs += now / 1000 - sensorUs
                timedFrames++
            }
            if (!checkRate(config, generation, pts, now)) return true
            if (now - reportNs >= 1_000_000_000L) {
                LogManager.addLog("INFO", "video", "stripes id=$id count=${config.stripeCount} frames=$frames drops=$dropped " +
                    "fps=${"%.1f".format((frames - reportFrames) * 1e9 / (now - reportNs))} bytes=$bytesSent")
                if (config.raw60) {
                    val average = if (timedFrames > 0) sensorToFeedUs / timedFrames else null
                    LogManager.addLog(if (average == null) "WARN" else "INFO", "video",
                        "RAW60 sensor to publisher id=$id meanUs=$average matched=$timedFrames frames=${frames - reportFrames}")
                    sensorToFeedUs = 0L; timedFrames = 0
                }
                reportNs = now
                reportFrames = frames
            }
            if (!confirming) adaptBitrate()
        }
        return true
    }

    /** Обновляем вывод статичного экрана для KEY позднему зрителю. */
    private fun monitorScreen(token: Long, mode: StreamCaptureMode) {
        val count = encodedFrames
        check(handler.postDelayed({
            if (current(token)) try {
                if (count == encodedFrames) {
                    val session = checkNotNull(projection)
                    requestKey()
                    session.detach()
                    session.attach(checkNotNull(input), mode.width, mode.height)
                }
                monitorScreen(token, mode)
            } catch (e: Exception) { captureError(token, "screen refresh: $e") }
        }, 1000)) { "Screen refresh timer rejected" }
    }

    private fun current(token: Long) = token == generation && !stopping && !stopped && !terminalFailure && !videoReleasing

    private fun cameraFailure(device: CameraDevice, token: Long, detail: String) {
        if (device in closedCameras) { LogManager.addLog("WARN", "video", "closed capture camera error ignored id=$id token=$token: $detail"); return }
        if (openingGeneration == token) opening = false
        closingCameras.add(device)
        if (current(token)) { camera = device; captureError(token, detail) }
        else LogManager.addLog("WARN", "video", "stale capture camera error id=$id token=$token/$generation: $detail")
        queueCleanup(0)
    }

    /** Меняется только набор Camera2 outputs; encoder, audio и origin не перезапускаются. */
    private fun createSession(device: CameraDevice, config: StreamCaptureConfig, token: Long, withPreview: Boolean = true) {
        val mode = config.mode
        val serial = ++sessionGeneration
        val gpuPreview = config.stripeCount > 0 || config.gpuInput
        val output = if (withPreview && !gpuPreview) previewTarget?.takeIf { it.window == null }?.retain() else null
        var format: StreamPreviewFormat? = null
        var completed = false
        fun complete(reason: String) {
            if (completed) return
            completed = true; cameraSessions.remove(serial); output?.release()
            LogManager.videoTrace("camera session output released id=$id session=$serial reason=$reason remaining=${cameraSessions.size}")
            if (releaseDone != null || stopping) queueCleanup(0)
        }
        cameraSessions[serial] = device to ::complete
        fun valid() = current(token) && serial == sessionGeneration
        fun rejected(detail: String) {
            if (!valid()) { LogManager.videoTrace("stale camera session failure id=$id session=$serial: $detail"); return }
            if (config.gpuInput || !withPreview || (!gpuPreview && output == null)) { captureError(token, detail); return }
            LogManager.addLog("ERROR", "video", "direct preview failed id=$id session=$serial; keep encoder output: $detail")
            preview.update(format, failed = true)
            createSession(device, config, token, withPreview = false)
        }
        var submitted = false
        try {
            if (output != null || (withPreview && gpuPreview)) {
                format = manager.getCameraCharacteristics(mode.camera).streamPreviewFormat(mode, mode.highSpeed || config.gpuInput, gpuPreview)
                    .copy(rolling = config.raw60, sensorBuffer = config.gpuInput && Build.VERSION.SDK_INT >= 29)
                if (gpuPreview) {
                    val gpu = StreamCameraPreviewGpu(format.width, format.height, format.realtimeTimestamp && !format.sensorBuffer)
                    previewGpu = gpu
                    val striped = rawCapture.takeIf { config.gpuInput || config.raw60 }
                    if (config.raw60) gpu.onRawPreview = { active ->
                        if (!handler.post { if (valid()) preview.update(format.copy(sensorBuffer = active), active = previewTarget != null) })
                            LogManager.addLog("WARN", "video", "RAW preview format rejected after stop")
                    }
                    val encoder = if (config.gpuInput) striped?.outputs?.first() ?: checkNotNull(input) else null
                    if (encoder != null && striped == null) gpu.onEncoderInput = { pts ->
                        if (!handler.post { if (current(token)) encoderDrops?.input(pts, System.nanoTime()) })
                            LogManager.addLog("ERROR", "video", "encoder input accounting rejected id=$id")
                    }
                    gpu.open(encoder, striped, mode.divideFrames) { issue ->
                        if (!handler.post { captureError(token, issue) }) LogManager.addLog("ERROR", "video", "late GPU failure: $issue")
                    }
                    gpu.timing?.stats = preview.stats
                    gpu.attach(previewTarget?.retain())
                } else output!!.texture.setDefaultBufferSize(format.width, format.height)
                preview.update(format)
            } else if (withPreview) preview.update(preview.state.value.format)
            val previewSurface = if (gpuPreview && withPreview) previewGpu?.input else output?.surface
            val videoSurface = checkNotNull(if (config.gpuInput) previewSurface else input) { "Missing camera video surface" }
            val targets = if (config.gpuInput) listOf(videoSurface) else listOfNotNull(videoSurface, previewSurface)
            progress.preview = previewSurface != null
            progress.batch = 0
            val request = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                targets.forEach(::addTarget)
                set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(mode.minimumFps, mode.fps))
                if (config.exposure4ms) streamExposure(checkNotNull(mode.exposure4msIso), mode.fps)
            }.build()
            val callback = object : CameraCaptureSession.StateCallback() {
                override fun onConfigured(configured: CameraCaptureSession) {
                    if (completed) { LogManager.addLog("WARN", "video", "closed capture session callback ignored id=$id serial=$serial"); return }
                    ownedSessions[configured] = device
                    if (!valid()) { closingSessions.add(configured); queueCleanup(0); return }
                    session = configured
                    try {
                        val checkExposureAfter = System.nanoTime() + 1_000_000_000L
                        var checkExposure = config.exposure4ms
                        var sensorResults = 0L
                        var sensorReportCount = 0L
                        var sensorReportNs = System.nanoTime()
                        var lastFailureLog = 0L
                        val direct = if (config.directCamera) encoderDrops else null
                        val characteristics = manager.getCameraCharacteristics(mode.camera)
                        val realtime = characteristics.get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE) ==
                            CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME
                        val offset = if (realtime) SystemClock.elapsedRealtimeNanos() - System.nanoTime() else 0L
                        directTiming = if (config.directCamera) StreamFrameTrace(handler, "direct", 1) else null
                        directTiming?.stats = preview.stats
                        if (directTiming != null) previewGpu?.timing = directTiming
                        val diagnostics = object : CameraCaptureSession.CaptureCallback() {
                            override fun onCaptureStarted(session: CameraCaptureSession, request: CaptureRequest,
                                                          timestamp: Long, frameNumber: Long) {
                                if (!valid()) return
                                val mono = timestamp - offset
                                direct?.input(mono / 1000, System.nanoTime(), frameNumber)
                                directTiming?.begin(mono / 1000, if (realtime) mono else 0)?.let { sample ->
                                    sample.cameraNs = timestamp
                                    output?.recordPreview(timestamp, sample)
                                }
                                StreamFrameTrace.mark { "VC capture $timestamp $mono $frameNumber" }
                                if (++progress.starts == 1L) LogManager.addLog("DEBUG", "video",
                                    "first camera exposure id=$id session=$serial frame=$frameNumber timestampNs=$timestamp")
                            }
                            override fun onCaptureCompleted(session: CameraCaptureSession, request: CaptureRequest, result: TotalCaptureResult) {
                                if (!valid()) return
                                rawCapture?.color(result)
                                sensorResults++
                                if (++progress.results == 1L)
                                    LogManager.addLog("INFO", "video", "first camera result id=$id session=$serial requestedFps=${mode.fps} " +
                                        "aeRange=${result.get(CaptureResult.CONTROL_AE_TARGET_FPS_RANGE)} " +
                                        "durationNs=${result.get(CaptureResult.SENSOR_FRAME_DURATION)} exposureNs=${result.get(CaptureResult.SENSOR_EXPOSURE_TIME)} " +
                                        "iso=${result.get(CaptureResult.SENSOR_SENSITIVITY)} requested4ms=${config.exposure4ms}")
                                val now = System.nanoTime()
                                if (checkExposure && now >= checkExposureAfter) {
                                    checkExposure = false
                                    val measured = result.get(CaptureResult.SENSOR_EXPOSURE_TIME)
                                    if (measured == null || measured !in 3_800_000L..4_200_000L) {
                                        LogManager.addLog("WARN", "video", "4 ms exposure unconfirmed id=$id camera=${mode.camera} " +
                                            "actualNs=$measured; restoring automatic exposure")
                                        reverting = true; waitingFirst = true; switchStartedNs = now
                                        releaseVideo { configure(config.copy(exposure4ms = false)) }
                                        return
                                    }
                                    LogManager.addLog("INFO", "video", "4 ms exposure confirmed id=$id actualNs=$measured")
                                }
                                if (now - sensorReportNs < 1_000_000_000) return
                                val fps = (sensorResults - sensorReportCount) * 1_000_000_000.0 / (now - sensorReportNs)
                                LogManager.addLog("DEBUG", "video", "sensor id=$id generation=$token session=$serial results=$sensorResults " +
                                    "callbackFps=${"%.1f".format(fps)} range=${result.get(CaptureResult.CONTROL_AE_TARGET_FPS_RANGE)} " +
                                    "durationNs=${result.get(CaptureResult.SENSOR_FRAME_DURATION)} " +
                                    "exposureNs=${result.get(CaptureResult.SENSOR_EXPOSURE_TIME)} timestamp=${result.get(CaptureResult.SENSOR_TIMESTAMP)}")
                                sensorReportNs = now; sensorReportCount = sensorResults
                            }
                            override fun onCaptureFailed(session: CameraCaptureSession, request: CaptureRequest,
                                                         failed: android.hardware.camera2.CaptureFailure) {
                                if (!valid()) return
                                if (!failed.wasImageCaptured()) direct?.cameraLost(failed.frameNumber)
                                progress.failures++
                                val now = System.nanoTime()
                                val detail = "camera request failed id=$id session=$serial frame=${failed.frameNumber} reason=${failed.reason} " +
                                    "captured=${failed.wasImageCaptured()} failures=${progress.failures}"
                                if (progress.failures == 1L || now - lastFailureLog >= 1_000_000_000) {
                                    LogManager.addLog("WARN", "video", detail); lastFailureLog = now
                                } else LogManager.videoTrace(detail)
                            }
                            override fun onCaptureBufferLost(session: CameraCaptureSession, request: CaptureRequest,
                                                             target: Surface, frameNumber: Long) {
                                if (!valid()) return
                                val encoderTarget = target === videoSurface
                                if (encoderTarget) direct?.cameraLost(frameNumber)
                                val count = if (encoderTarget) ++progress.lostEncoder else ++progress.lostPreview
                                val detail = "camera buffer lost id=$id session=$serial frame=$frameNumber " +
                                    "target=${if (encoderTarget) "encoder" else "preview"} count=$count"
                                if (count == 1L) LogManager.addLog("WARN", "video", detail) else LogManager.videoTrace(detail)
                            }
                        }
                        if (mode.highSpeed) {
                            val highSpeed = configured as CameraConstrainedHighSpeedCaptureSession
                            val burst = highSpeed.createHighSpeedRequestList(request)
                            progress.batch = burst.size
                            highSpeed.setRepeatingBurst(burst, diagnostics, handler)
                        } else {
                            progress.batch = 1
                            configured.setRepeatingRequest(request, diagnostics, handler)
                        }
                        if (previewSurface != null) preview.update(format, active = previewTarget != null)
                        LogManager.addLog("INFO", "video", "capture started id=$id generation=$token session=$serial camera=${mode.camera} ${mode.label} " +
                            "range=${mode.minimumFps}..${mode.fps} highSpeed=${mode.highSpeed} sendFps=${mode.outputFps} outputs=${targets.size} batch=${progress.batch} encoder=${encoder?.name} " +
                            "latency=${config.latency} stripes=${config.stripeCount} stripeInput=${config.stripeInput} preferRaw=${config.preferRaw} " +
                            "preview=${previewSurface != null} previewSize=${format?.let { "${it.width}x${it.height}" }} origin=$originNs")
                    } catch (e: Exception) { closingSessions.add(configured); queueCleanup(0); rejected("camera request: ${e.message}") }
                }
                override fun onConfigureFailed(session: CameraCaptureSession) {
                    complete("configureFailed"); rejected("camera session configuration")
                }
                override fun onClosed(closed: CameraCaptureSession) {
                    ownedSessions.remove(closed); closingSessions.remove(closed)
                    if (session === closed) session = null
                    complete("sessionClosed")
                }
            }
            LogManager.videoTrace("camera session configuring id=$id generation=$token session=$serial outputs=${targets.size}")
            submitted = true
            if (mode.gpuHighSpeed || config.raw60) createTimedSession(device, targets, mode.highSpeed, request, callback, handler)
            else if (mode.highSpeed) device.createConstrainedHighSpeedCaptureSession(targets, callback, handler)
            else device.createCaptureSession(targets, callback, handler)
        } catch (e: Exception) {
            if (!submitted) { complete("exception before submit"); rejected("camera session: ${e.message}") }
            else {
                LogManager.addLog("ERROR", "video", "capture session submit failed id=$id serial=$serial; outputs retained until device closes: $e")
                captureError(token, "camera session: ${e.message}")
            }
        }
    }

    private fun captureError(token: Long, detail: String) {
        if (!current(token)) { LogManager.videoTrace("stale capture error generation=$token: $detail"); return }
        val mode = progress.mode
        LogManager.addLog("ERROR", "video", "capture error id=$id generation=$token session=$sessionGeneration camera=${mode.camera} " +
            "mode=${mode.label} waitingFirst=$waitingFirst confirming=$confirming ${captureProgress()}: $detail")
        val previous = lastGood
        if (previous == null || reverting) { failed(detail); return }
        waitingFirst = true; reverting = true
        LogManager.addLog("WARN", "video", "restoring camera=${previous.mode.camera} ${previous.mode.label} orientation=${previous.orientation} id=$id")
        releaseVideo { configure(previous) }
    }

    private fun checkRate(config: StreamCaptureConfig, token: Long, pts: Long, now: Long): Boolean {
        val mode = config.mode
        if (config.stripeCount > 0 && mode.software) {
            // Отсчёт от лучшего времени текущей сессии исключает постоянное смещение часов Camera2.
            val age = now / 1000 - originNs / 1000 - pts
            bestEncodeAge = minOf(bestEncodeAge, age)
            val backlog = age - bestEncodeAge
            if (backlog <= 100_000) backlogSince = 0L
            else if (backlogSince == 0L) backlogSince = now
            else if (now - backlogSince >= 500_000_000) {
                val detail = "CPU encoder ${mode.codec} backlog=${backlog / 1000} ms stripes=${config.stripeCount} target=${mode.outputFps} fps"
                if (confirming) captureError(token, detail) else failed(detail)
                return false
            }
        }
        if (confirming && confirmStartNs != 0L && now - confirmStartNs >= 3_000_000_000) {
            // После медленного открытия кодера первый burst догоняет камеру. PTS сохраняют реальный период кадров.
            val wallFps = (encodedFrames - confirmFrames) * 1_000_000_000.0 / (now - confirmStartNs)
            val actualFps = (encodedFrames - confirmFrames) * 1_000_000.0 / (pts - confirmPts)
            LogManager.addLog("INFO", "video", "camera rate check id=$id requested=${mode.fps} target=${mode.outputFps} " +
                "encodedFps=${"%.1f".format(actualFps)} wallFps=${"%.1f".format(wallFps)} ${captureProgress()}")
            if (config.singleStripe && !singleDeltaSeen) {
                captureError(token, "No delta frames from ${mode.codec} in 3 s")
                return false
            }
            if (minOf(actualFps, wallFps) < mode.outputFps * 0.8 || actualFps > mode.outputFps * 1.2) {
                captureError(token, "camera=${mode.camera} requested=${mode.fps} target=${mode.outputFps} " +
                    "encoded=${"%.1f".format(actualFps)} wall=${"%.1f".format(wallFps)} fps")
                return false
            }
            confirmed(config, videoRevision, pts)
        }
        return true
    }

    private fun encoded(buffer: ByteBuffer, info: MediaCodec.BufferInfo, config: StreamCaptureConfig, pose: StreamPreviewCamera, token: Long) {
        val encodedAtUs = System.nanoTime() / 1000
        val mode = config.mode
        val end = info.flags and MediaCodec.BUFFER_FLAG_PARTIAL_FRAME == 0
        val slotKey = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
        val direct = mode.videoCodec != StreamVideoCodec.H266 && end && !slotKey && partial.size() == 0 && buffer.isDirect
        check(info.size > 0 && info.size <= H264AnnexB.MAX_FRAME - partial.size()) { "Video frame exceeds limit" }
        var key = slotKey
        var output: ByteArray? = null
        if (!direct) {
            var bytes = ByteArray(info.size).also { buffer.get(it) }
            if (!end || partial.size() != 0) {
                if (partial.size() == 0) { partialPts = info.presentationTimeUs; partialKey = false }
                check(info.presentationTimeUs == partialPts) { "Partial video frame PTS changed" }
                partial.write(bytes); partialKey = partialKey || slotKey
                if (!end) return
                bytes = partial.toByteArray(); partial.reset(); key = partialKey
            }
            output = if (key) mode.videoCodec.keyFrame(bytes, csd, checkStream = true) else mode.videoCodec.normalizeOwned(bytes)
        }
        val stage = (directTiming ?: previewGpu?.timing)?.find(info.presentationTimeUs)?.lanes?.firstOrNull()
        stage?.encoded = encodedAtUs * 1000
        stage?.bytes = output?.size ?: info.size
        StreamFrameTrace.mark { "VC encoded ${info.presentationTimeUs} 0 ${encodedAtUs * 1000}" }
        encoderDrops?.output(info.presentationTimeUs, 0)
        val pts = info.presentationTimeUs - originNs / 1000
        check(pts >= 0 && pts > lastPts) { "Video PTS outside timeline pts=$pts last=$lastPts" }
        if (mode.divideFrames && encodedFrames > progress.encodedBase) {
            val interval = pts - lastPts
            progress.maxIntervalUs = maxOf(progress.maxIntervalUs, interval)
            if (interval !in 12_500L..20_833L && ++progress.gaps == 1L) {
                LogManager.addLog("WARN", "video", "irregular 120→60 PTS id=$id intervalUs=$interval pts=$pts")
            }
        }
        lastPts = pts; encodedFrames++
        if (config.fastVideo) LogManager.videoTrace("fast encode output id=$id revision=$videoRevision pts=$pts " +
            "surfacePtsUs=${info.presentationTimeUs} encodedAtUs=$encodedAtUs bytes=${info.size} key=$key")
        updateRotation(pose, pts, key)
        if (config.singleStripe) {
            if (!key) singleDeltaSeen = true
            if (key) lastSingleKey = pts
            else if (lastSingleKey >= 0 && pts - lastSingleKey >= 1_000_000L - 1_000_000L / mode.outputFps) {
                check(pts - lastSingleKey < 2_000_000L) { "Missing KEY encoder=${mode.codec} pts=$pts last=$lastSingleKey" }
                requestKey()
            }
        }
        if (requireKey && !key) { dropped++; requestKey() }
        else {
            var result = if (direct) NativeLib.streamFeedDelta(id, pts, buffer, info.offset, info.size,
                videoRevision, mode.width, mode.height, videoRotation, microphone, mode.videoCodec.id, config.stripeCount, 0, 0, 0) else 2
            val usedDirect = direct && result != 2
            if (result == 2) {
                val packet = output ?: mode.videoCodec.normalizeOwned(ByteArray(info.size).also { buffer.get(it) })
                result = NativeLib.streamFeed(id, true, pts, key, packet, videoRevision, mode.width, mode.height, videoRotation, microphone,
                    mode.videoCodec.id, singleStripe = config.singleStripe)
            }
            val feedUs = System.nanoTime() / 1000
            stage?.feed = feedUs * 1000
            stage?.accepted = result == 1
            StreamFrameTrace.mark { "VC feed ${info.presentationTimeUs} 0 ${result == 1}" }
            LogManager.videoTrace { "encoder to publisher id=$id pts=$pts surfaceToAvcUs=${encodedAtUs - info.presentationTimeUs} " +
                "outputToFeedUs=${feedUs - encodedAtUs} encodedAtUs=$encodedAtUs feedAtUs=$feedUs bytes=${info.size} direct=$usedDirect result=$result" }
            when (result) {
                1 -> {
                    preview.stats.sent.incrementAndGet()
                    requireKey = false; frames++; bytesSent += output?.size ?: info.size
                    if (waitingFirst) {
                        check(key); waitingFirst = false
                        confirmStartNs = System.nanoTime(); confirmFrames = encodedFrames; confirmPts = pts
                        if (!confirming) confirmed(config, videoRevision, pts)
                    }
                }
                0 -> { dropped++; requireKey = true; requestKey() }
                else -> failed("stream publisher detached")
            }
        }
        val now = System.nanoTime()
        if (!checkRate(config, token, pts, now)) return
        if (!waitingFirst && !confirming) adaptBitrate()
        if (now - reportNs >= 1_000_000_000) {
            val seconds = (now - reportNs) / 1_000_000_000.0
            LogManager.videoTrace("capture id=$id revision=$videoRevision cameraFps=${mode.fps} targetFps=${mode.outputFps} " +
                "fps=${"%.1f".format((encodedFrames - reportFrames) / seconds)} bitrate=${((bytesSent - reportBytes) * 8 / seconds).toLong()} " +
                "frames=$frames dropped=$dropped pts=$pts waitingKey=$requireKey")
            reportNs = now; reportFrames = encodedFrames; reportBytes = bytesSent
        }
    }

    /** Конфигурация остаётся исходной: временное снижение не меняет Auto и сохранённый bitrate пользователя. */
    private fun videoRate(config: StreamCaptureConfig): Int = NativeLib.streamVideoRate(id,
        config.videoBitrate == null, config.bitrate, config.mode.minimumBitrate).also { check(it > 0) { "Publisher bitrate unavailable" } }

    private fun adaptBitrate() {
        val config = activeConfig ?: return
        val target = videoRate(config)
        if (target == appliedBitrate || stopping || stopped || terminalFailure || releaseDone != null) return
        try {
            rawCapture?.bitrate(target) ?: encoder!!.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, target) })
            LogManager.addLog("INFO", "video", "automatic bitrate id=$id $appliedBitrate->$target nominal=${config.bitrate}")
            appliedBitrate = target
        } catch (e: Exception) {
            LogManager.addLog("WARN", "video", "automatic bitrate needs encoder replacement id=$id target=$target: ${e.message}")
            waitingFirst = true; reverting = false; switchStartedNs = System.nanoTime()
            releaseVideo { configure(config) }
        }
    }

    /** Новый скоростной режим подтверждается реальной скоростью; до этого lastGood сохраняется для rollback. */
    private fun confirmed(config: StreamCaptureConfig, revision: Long, pts: Long) {
        val mode = config.mode
        confirming = false; lastGood = config
        LogManager.addLog("INFO", "video", "capture ready id=$id revision=$revision screen=${mode.screen} camera=${mode.camera} ${mode.label} " +
            "orientation=${config.orientation} rotation=$videoRotation switchMs=${(System.nanoTime() - switchStartedNs) / 1_000_000} restored=$reverting pts=$pts")
        ready(config, reverting); reverting = false; switchStartedNs = 0
    }

    private fun requestKey(immediate: Boolean = false) {
        val now = System.nanoTime()
        if (!immediate && now - lastKeyRequest < 500_000_000) return
        lastKeyRequest = now
        rawCapture?.requestKey() ?: encoder?.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
        LogManager.videoTrace("requested video keyframe id=$id encoder=${encoder?.name} revision=$videoRevision")
    }

    /** Новая камера открывается только после onClosed; старые codec callbacks уже отсечены. */
    private fun releaseVideo(done: () -> Unit) {
        if (!videoReleasing) {
            ++generation; sessionGeneration++; videoReleasing = true
            videoReleaseSince = System.nanoTime(); slowReleaseReported = false
            preview.update(preview.state.value.format)
        }
        releaseDone = done; retained.add(this); queueCleanup(0)
    }

    /** Только capture worker: независимый cleanup, refs снимаются после возврата SDK либо callback закрытия. */
    private fun cleanupResources() {
        if (stopping) {
            if (!stopVideoRequested) { stopVideoRequested = true; releaseVideo {} }
            releaseDone = null; audioRunning = false
            try { observeOrientation(false) } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "capture orientation release failed id=$id; retained: $e")
            }
            preview.close(); previewTarget?.release(); previewTarget = null
            try { audioCapture?.close(); audioCapture = null } catch (e: Exception) {
                LogManager.addLog("ERROR", "stream", "capture microphone subscription close failed id=$id; retained: $e")
            }
            val worker = audioThread
            if (worker?.isAlive == true) try { worker.join(250) } catch (e: InterruptedException) {
                Thread.currentThread().interrupt()
                LogManager.addLog("ERROR", "stream", "capture audio join interrupted id=$id; worker retained: $e")
            }
            if (worker?.isAlive != true) audioThread = null
        }
        if (videoReleasing) {
            closingSessions.addAll(ownedSessions.keys); camera?.let { closingCameras.add(it) }
        }
        for (owned in closingSessions.toList()) try { owned.close() } catch (e: Exception) {
            LogManager.addLog("ERROR", "video", "capture session close failed id=$id; retained: $e")
        }
        for (owned in closingCameras.toList()) try { owned.close() } catch (e: Exception) {
            LogManager.addLog("ERROR", "video", "capture camera close failed id=$id device=${owned.id}; retained: $e")
        }
        val cameraClosed = !opening && camera == null && closingCameras.isEmpty() && ownedSessions.isEmpty() && cameraSessions.isEmpty()
        if (videoReleasing && cameraClosed) {
            directTiming = null
            try { previewGpu?.close(); previewGpu = null } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "capture preview close pending id=$id: $e")
            }
            // EGL-поток пишет в кодер. До завершения worker его Surface должна жить.
            if (previewGpu != null) { queueCleanup(cleanupDelay); return }
            try { rawCapture?.close(); rawCapture = null } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "stripes cleanup pending id=$id: $e")
                queueCleanup(cleanupDelay)
                return
            }
            try { projection?.detach(); encoderResources?.close(); encoderResources = null } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "capture encoder close failed id=$id; input Surface retained: $e")
            }
            if (encoderResources == null) try { input?.release(); input = null } catch (e: Exception) {
                LogManager.addLog("ERROR", "video", "capture input Surface close failed id=$id; retained: $e")
            }
            if (encoderResources == null && input == null && previewGpu == null) {
                videoReleasing = false; partial.reset(); partialConfig.reset(); csd = byteArrayOf()
                val done = releaseDone; releaseDone = null
                LogManager.addLog("INFO", "video", "capture video cleanup confirmed id=$id generation=$generation ${captureProgress()}")
                if (!stopping) try { done?.invoke() } catch (e: Exception) { failed("capture continuation: $e") }
            }
        }
        if (stopping && !videoReleasing && !opening && camera == null && closingCameras.isEmpty() &&
            ownedSessions.isEmpty() && cameraSessions.isEmpty() && encoderResources == null && input == null &&
            audioCapture == null && audioThread == null && !orientationEnabled) {
            stopped = true; retained.remove(this)
            synchronized(this) { handler.removeCallbacks(cleanupTask); cleanupQueued = false }
            thread.quitSafely()
            LogManager.addLog("INFO", "stream", "capture cleanup confirmed id=$id frames=$frames dropped=$dropped bytes=$bytesSent")
            return
        }
        val pending = videoReleasing || closingCameras.isNotEmpty() || closingSessions.isNotEmpty() || stopping
        if (pending) {
            val detail = "id=$id stopping=$stopping opening=$opening devices=${closingCameras.size} " +
                "sessions=${ownedSessions.size}/${cameraSessions.size} codec=${encoderResources != null} input=${input != null} " +
                "audio=${audioThread?.state} subscription=${audioCapture != null} sensor=$orientationEnabled"
            if (videoReleasing && !slowReleaseReported && System.nanoTime() - videoReleaseSince >= 3_000_000_000) {
                slowReleaseReported = true
                LogManager.addLog("ERROR", "video", "capture close awaiting SDK acknowledgement; owners retained $detail")
            }
            LogManager.addLog("DEBUG", "stream", "capture cleanup pending $detail delayMs=$cleanupDelay")
            queueCleanup(cleanupDelay); cleanupDelay = (cleanupDelay * 2).coerceAtMost(30_000)
        } else { retained.remove(this); cleanupDelay = 250 }
    }

    @Synchronized private fun queueCleanup(delay: Long): Boolean {
        if (stopped) return true
        val due = System.nanoTime() + delay * 1_000_000
        if (cleanupQueued && cleanupDue <= due) return true
        handler.removeCallbacks(cleanupTask); cleanupDue = due
        cleanupQueued = if (delay == 0L) handler.post(cleanupTask) else handler.postDelayed(cleanupTask, delay)
        if (!cleanupQueued) LogManager.addLog("ERROR", "stream", "capture cleanup post rejected id=$id; owner retained")
        return cleanupQueued
    }
    /** Меняем только свою копию PCM; общий микрофон и рация продолжают работать. */
    fun setAudioEnabled(enabled: Boolean): Boolean {
        if (!microphone || stopping || stopped) {
            LogManager.addLog("WARN", "stream", "audio change without capture id=$id enabled=$enabled"); return false
        }
        val accepted = synchronized(audioAdmission) {
            val previous = audioMuted
            if (enabled && previous) audioUnmutedAtNs = System.nanoTime()
            audioMuted = !enabled
            val changed = try { NativeLib.streamSetAudioEnabled(id, enabled) } catch (e: Exception) {
                LogManager.addLog("ERROR", "stream", "audio change failed id=$id enabled=$enabled: $e"); false
            }
            if (!changed) audioMuted = previous
            changed
        }
        if (!accepted) {
            LogManager.addLog("ERROR", "stream", "audio change refused id=$id enabled=$enabled"); return false
        }
        LogManager.addLog("INFO", "stream", "source audio id=$id enabled=$enabled")
        return true
    }

    @SuppressLint("MissingPermission")
    private fun startAudio() {
        val lc3plus = initialConfig.stripeCount > 0
        val subscription = MediaAudioController.subscribe("stream", lowLatency = lc3plus)
        audioCapture = subscription
        audioRunning = true
        val blockFrames = if (lc3plus) 480 else 960
        val blockNs = blockFrames * 1_000_000_000L / 48000
        val codec = if (lc3plus) "LC3plus" else "Opus"
        LogManager.addLog("INFO", "stream", "shared audio subscribed id=$id codec=$codec rate=48000 channels=2 block=$blockFrames compressor=$audioCompressorSettings")
        audioThread = Thread({
            var encoder = 0L
            try {
                try { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO) } catch (e: Exception) {
                    LogManager.addLog("WARN", "stream", "audio encoder priority unavailable id=$id: $e")
                }
                encoder = NativeLib.streamAudioEncoderCreate(lc3plus); check(encoder != 0L)
                var waitingStamp = true; var last = -1L; var expected = -1L
                var skipped = 0; var retryFirst = false; var waitingCapture = true
                var latencyReportNs = 0L
                val vad = BooleanArray(1)
                while (audioRunning) {
                    val frame = subscription.poll() as? MicrophoneCapture.Frame ?: continue
                    if (!audioRunning) break
                    if (frame.timeNs == 0L) {
                        if (waitingStamp) LogManager.addLog("DEBUG", "stream", "audio timestamp pending id=$id samples=${frame.sequence}")
                        continue
                    }
                    waitingStamp = false
                    // При долгом запуске аппаратуры InputBridge может выдать сразу весь резерв тишины.
                    // Держим для неё только текущий период с запасом на DSP. Время настоящего PCM не сдвигаем.
                    if (frame.timeNs < originNs || (waitingCapture && subscription.framePending)) { skipped++; continue }
                    val stamp = if (waitingCapture && !frame.hasCapture) {
                        val late = (System.nanoTime() - frame.timeNs) / blockNs - 2
                        frame.timeNs + late.coerceAtLeast(0) * blockNs
                    } else frame.timeNs
                    val pts = (stamp - originNs) / 1000
                    if (waitingCapture && last >= 0 && pts < last + blockNs / 1000) { skipped++; continue }
                    check(pts > last) { "Audio timestamp discontinuity pts=$pts last=$last" }
                    if (retryFirst || (expected >= 0 && frame.sequence != expected)) {
                        if (!waitingCapture) LogManager.addLog("WARN", "stream", "audio queue discontinuity id=$id expected=$expected sequence=${frame.sequence}")
                        check(NativeLib.streamAudioEncoderReset(encoder)) { "Stream $codec reset failed after capture gap" }
                    }
                    val muted = audioMuted || frame.timeNs < audioUnmutedAtNs
                    if (muted) frame.pcm.fill(0)
                    val reportLatency = lc3plus && frame.hasCapture && frame.createdNs >= latencyReportNs
                    val encodeStart = if (reportLatency) System.nanoTime() else 0L
                    val packet = NativeLib.streamAudioEncode(encoder, frame.pcm, audioCompressorSettings, vad)
                        ?: error("Stream compressor/$codec encode failed")
                    val encodeEnd = if (reportLatency) System.nanoTime() else 0L
                    // При долгом первом вызове берём свежий блок с чистым состоянием кодера. Повторяем только один раз.
                    if (waitingCapture && !retryFirst && subscription.framePending) { skipped++; retryFirst = true; continue }
                    retryFirst = false
                    val admitted = synchronized(audioAdmission) {
                        // Кнопка могла измениться во время кодирования. Не передаём уже закодированный старый голос.
                        if (!muted && (audioMuted || frame.timeNs < audioUnmutedAtNs)) 0
                        else NativeLib.streamFeed(id, false, pts, false, packet, vadActive = vad[0] && !muted)
                    }
                    check(admitted >= 0) { "Stream audio publisher detached" }
                    if (admitted == 0) { skipped++; retryFirst = true; continue }
                    if (reportLatency) {
                        val fed = System.nanoTime()
                        LogManager.addLog("DEBUG", "stream", "source audio latency id=$id codec=$codec sequence=${frame.sequence} " +
                            "pcmAgeUs=${(frame.createdNs - stamp) / 1000} queueUs=${(encodeStart - frame.createdNs) / 1000} " +
                            "encodeUs=${(encodeEnd - encodeStart) / 1000} feedUs=${(fed - encodeEnd) / 1000} ptsAgeUs=${(fed - stamp) / 1000}")
                        latencyReportNs = fed + 5_000_000_000L
                    }
                    if (last < 0 || (waitingCapture && frame.hasCapture)) {
                        val now = System.nanoTime()
                        LogManager.addLog("INFO", "stream", "first source audio id=$id codec=$codec capture=${frame.hasCapture} ptsUs=$pts " +
                            "ptsAgeUs=${(now - stamp) / 1000} inputToFeedUs=${(now - frame.createdNs) / 1000} skippedBlocks=$skipped")
                        waitingCapture = !frame.hasCapture
                    }
                    last = pts; expected = frame.sequence + blockFrames
                }
            } catch (e: Exception) {
                LogManager.addLog(if (audioRunning) "ERROR" else "WARN", "stream", "capture audio worker ended id=$id running=$audioRunning: $e")
                if (audioRunning && !handler.post { failed("audio capture: ${e.message}") })
                    LogManager.addLog("ERROR", "stream", "capture audio failure notification rejected id=$id")
            } finally {
                var delay = 250L
                if (Thread.interrupted()) LogManager.addLog("WARN", "stream", "capture audio interrupted before $codec release id=$id")
                while (encoder != 0L) try { NativeLib.streamAudioEncoderClose(encoder); encoder = 0 } catch (e: Exception) {
                    LogManager.addLog("ERROR", "stream", "capture $codec close failed id=$id handle=$encoder; retained: $e")
                    try { Thread.sleep(delay) } catch (interrupted: InterruptedException) {
                        LogManager.addLog("WARN", "stream", "capture $codec cleanup wait interrupted id=$id; retrying")
                    }
                    delay = (delay * 2).coerceAtMost(30_000)
                }
            }
        }, "stream-audio-capture")
        audioThread!!.start()
    }

    private fun failed(detail: String) {
        if (stopping || stopped || terminalFailure) return
        terminalFailure = true
        LogManager.addLog("ERROR", "stream", "capture failed id=$id $detail")
        stopping = true; audioRunning = false; retained.add(this); queueCleanup(0)
        try { failure(detail) } catch (e: Exception) { LogManager.addLog("ERROR", "stream", "capture failure callback failed id=$id: $e") }
    }

    /** Producers закрываются до native FIN; уже принятые кадры дренирует native publisher. */
    fun stop(): Boolean {
        check(Looper.myLooper() == Looper.getMainLooper()) { "Capture stop requires main" }
        if (stopped) return true
        stopping = true; audioRunning = false; retained.add(this)
        if (!::handler.isInitialized) {
            preview.close(); stopped = true; retained.remove(this); thread.quitSafely()
            LogManager.addLog("INFO", "stream", "passive capture released before worker startup id=$id")
            return true
        }
        check(queueCleanup(0)) { "Capture cleanup worker rejected stop id=$id" }
        return stopped
    }
}

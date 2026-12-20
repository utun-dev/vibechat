package com.utun.chat.data

import android.content.Context
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.os.Build
import org.utunlab.cameragpu.Raw60

/** Кандидат режима камеры/Surface encoder: codec — имя MediaCodec, videoCodec — wire ID/MIME.
 * minimumFps/fps задают AE range, highSpeed требует constrained session; bitrate/границы — бит/с.
 * regular — обычная публикация, singleStripeCapable — немедленная отправка целого кадра.
 * stripeInput — вход четырёх кодеров. null, если нет четырёх экземпляров или не поддерживается размер полосы.
 * encoderLevel — объявленный уровень для старых OMX-кодеров, которые отвергают профиль без уровня.
 * Наличие capability ещё требует реального запуска encoder/camera владельцем захвата. */
data class StreamCaptureMode(val camera: String, val width: Int, val height: Int, val fps: Int,
                             val minimumFps: Int, val highSpeed: Boolean, val codec: String, val bitrate: Int,
                             val videoCodec: StreamVideoCodec = StreamVideoCodec.H264,
                             val minimumBitrate: Int = 1, val maximumBitrate: Int = Int.MAX_VALUE,
                             val encoderProfile: Int? = videoCodec.profile, val screen: Boolean = false, val fastCapable: Boolean = false,
                             val singleStripeCapable: Boolean = false, val exposure4msIso: Int? = null, val supportsCbr: Boolean = false,
                             val stripeInput: StreamStripeInput? = null, val fullRate120: Boolean = false,
                             val software: Boolean = false, val regular: Boolean = true, val encoderLevel: Int? = null) {
    val label get() = "${width}×${height} · $fpsLabel fps"
    val codecLabel get() = if (software) "${videoCodec.label} · CPU" else videoCodec.label
    val manualBitrateRange get() = minimumBitrate..minOf(maximumBitrate, 12_000_000)
}
data class StreamCamera(val id: String, val lens: LensOption, val modes: List<StreamCaptureMode>)

/** Capability enumeration без открытия camera/codec: обычные <=1080p, high speed 120/240 при поддержке.
 * Ошибка одного encoder/камеры логируется и пропускается; ошибка получения общего списка API передаётся caller. */
object StreamCameraModes {
    fun enumerate(context: Context): List<StreamCamera> {
        val manager = context.getSystemService(CameraManager::class.java)
        val codecs = encoders()
        return CameraLensManager.enumerate(manager).mapNotNull { lens ->
            try {
                val c = manager.getCameraCharacteristics(lens.cameraId)
                val map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: error("Missing stream map")
                val output = map.getOutputSizes(android.media.MediaCodec::class.java).orEmpty().toList()
                val common = output.filter { it.width <= 1920 && it.height <= 1080 &&
                    (it.width to it.height) in setOf(640 to 480, 1280 to 720, 1920 to 1080) }
                val sizes = common.ifEmpty { output.filter { it.width <= 1280 && it.height <= 720 }
                    .maxByOrNull { it.width * it.height }?.let { listOf(it) }.orEmpty() }
                val modes = mutableListOf<StreamCaptureMode>()
                val rates = c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES).orEmpty()
                val normalFps = listOf(30, 60).filter { fps -> rates.any { it.upper == fps } }
                    .ifEmpty { rates.map { it.upper }.filter { it <= 30 }.maxOrNull()?.let { listOf(it) }.orEmpty() }
                for (size in sizes) for (fps in normalFps) {
                    val duration = map.getOutputMinFrameDuration(android.media.MediaCodec::class.java, size)
                    if (duration > 0 && duration > 1_000_000_000L / fps + 1) continue
                    val range = rates.filter { it.upper == fps }.maxByOrNull { it.lower } ?: continue
                    add(codecs, modes, lens.cameraId, false, size.width, size.height, fps, range.lower, false)
                }
                if ((c.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES) ?: intArrayOf())
                    .contains(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO)) {
                    for (size in map.highSpeedVideoSizes.orEmpty()) {
                        if (size !in output || size.width > 1920 || size.height > 1080) continue
                        for (rate in map.getHighSpeedVideoFpsRangesFor(size)) {
                            // Эта сборка LineageOS перезапускает CamX до первого кадра даже с одним выходом и AE.
                            if (Build.MODEL == "CPH2749" && Build.VERSION.INCREMENTAL == "fdc0b2de65" && lens.cameraId == "0" &&
                                size.width == 1280 && size.height == 720 && rate.lower == 120 && rate.upper == 120) {
                                LogManager.addLog("WARN", "video", "skipping camera 0 720p120 on CPH2749 fdc0b2de65: CamX provider abort")
                                continue
                            }
                            if (rate.lower == rate.upper && (rate.upper == 240 || (rate.upper == 120 && Build.VERSION.SDK_INT >= 29))) {
                                add(codecs, modes, lens.cameraId, false, size.width, size.height, rate.upper, rate.lower, true)
                                if (rate.upper == 120)
                                    add(codecs, modes, lens.cameraId, false, size.width, size.height, 120, 120, true, fullRate120 = true)
                            }
                        }
                    }
                }
                if (modes.isEmpty()) { LogManager.addLog("WARN", "video", "camera has no compatible live modes id=${lens.cameraId}"); null }
                else {
                    val manual = c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES)?.contains(CameraCharacteristics.CONTROL_AE_MODE_OFF) == true
                    val iso = if (manual && c.get(CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE)?.contains(4_000_000L) == true)
                        c.get(CameraCharacteristics.SENSOR_INFO_SENSITIVITY_RANGE)?.clamp(1200) else null
                    LogManager.addLog("INFO", "video", "camera=${lens.cameraId} aeOff=$manual fixed4msIso=$iso")
                    val rawSizes = c.streamRawSizes(lens.cameraId)
                    val raw = rawSizes.isNotEmpty() &&
                        c.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT) in 0..3 &&
                        c.get(CameraCharacteristics.SENSOR_BLACK_LEVEL_PATTERN) != null &&
                        c.get(CameraCharacteristics.SENSOR_INFO_WHITE_LEVEL) != null
                    val raw60 = raw && rawSizes.any { Raw60.supported(lens.cameraId, it) }
                    LogManager.addLog("INFO", "video", "camera=${lens.cameraId} stripe inputs 720p30 RAW=$raw fixed720p60 RAW=$raw60")
                    StreamCamera(lens.cameraId, lens, modes.map { mode ->
                        mode.copy(exposure4msIso = if (!mode.highSpeed || mode.gpuHighSpeed) iso else null,
                            stripeInput = mode.stripeSource(raw, raw60))
                    }.distinct().sortedWith(compareBy({ it.videoCodec.id }, { it.fps }, { it.width * it.height })))
                }
            } catch (e: Exception) { LogManager.addLog("ERROR", "video", "camera mode enumeration id=${lens.cameraId}: ${e.message}"); null }
        }.sortedBy { when (it.lens.type) { LensType.MAIN -> 0; LensType.SELFIE -> 1; else -> 2 } }
    }

    private fun add(codecs: List<MediaCodecInfo>, modes: MutableList<StreamCaptureMode>, cameraId: String,
                    screen: Boolean, width: Int, height: Int, fps: Int, lower: Int, highSpeed: Boolean, fullRate120: Boolean = false) {
        val outputFps = if (fullRate120) fps else streamOutputFps(fps)
        for (type in StreamVideoCodec.values()) {
            var needRegular = true
            var needSingle = !screen && type != StreamVideoCodec.H266 && width >= 16 && height >= 16 && width % 2 == 0 && height % 2 == 0
            var needFour = needSingle && height >= 64 && (!highSpeed || Build.VERSION.SDK_INT >= 29)
            for (codec in codecs) {
                try {
                    if (codec.supportedTypes.none { it.equals(type.mime, true) }) continue
                    val hardware = Build.VERSION.SDK_INT >= 29 && codec.isHardwareAccelerated
                    val allowCpu = type == StreamVideoCodec.VP9 || type == StreamVideoCodec.AV1
                    if (highSpeed && Build.VERSION.SDK_INT >= 29 && !hardware && !allowCpu) continue
                    val caps = codec.getCapabilitiesForType(type.mime)
                    val video = caps.videoCapabilities ?: continue
                    val profile = type.encoderProfile(caps.profileLevels.map { it.profile }.toIntArray())
                    if (!caps.colorFormats.contains(MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)) continue
                    val full = video.areSizeAndRateSupported(width, height, outputFps.toDouble())
                    val regular = needRegular && full && (!highSpeed || hardware || Build.VERSION.SDK_INT < 29)
                    val bitrate = (width.toLong() * height * outputFps / 14).coerceIn(512_000L, 16_000_000L).toInt()
                    val hardwareAvc = type == StreamVideoCodec.H264 && hardware
                    val fast = regular && hardwareAvc &&
                        !highSpeed && fps == 60 && minOf(width, height) == 720 && maxOf(width, height) == 1280 &&
                        (profile == MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline ||
                            profile == MediaCodecInfo.CodecProfileLevel.AVCProfileConstrainedBaseline)
                    val cbr = caps.encoderCapabilities?.isBitrateModeSupported(MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR) == true
                    val lowLatency = profile != null && (profile == type.profile ||
                        (type == StreamVideoCodec.H264 && profile == MediaCodecInfo.CodecProfileLevel.AVCProfileConstrainedBaseline))
                    val single = needSingle && full && lowLatency && (!highSpeed || hardware || Build.VERSION.SDK_INT < 29)
                    val four = needFour && lowLatency && caps.maxSupportedInstances >= 4 && (0 until 4).all { lane ->
                        val rows = stripeHeight(height, lane)
                        rows >= 16 && video.areSizeAndRateSupported(width, rows, outputFps.toDouble())
                    }
                    if (!regular && !single && !four) continue
                    val level = if (Build.VERSION.SDK_INT < 29) caps.profileLevels
                        .filter { it.profile == profile && it.level > 0 }.maxOfOrNull { it.level } else null
                    modes.add(StreamCaptureMode(cameraId, width, height, fps, lower, highSpeed, codec.name,
                        video.bitrateRange.clamp(bitrate), type, video.bitrateRange.lower, video.bitrateRange.upper, profile, screen, fast, single,
                        supportsCbr = cbr, stripeInput = if (four) StreamStripeInput.GPU else null, fullRate120 = fullRate120,
                        software = Build.VERSION.SDK_INT >= 29 && !hardware, regular = regular, encoderLevel = level))
                    LogManager.addLog("INFO", "video", "capture mode camera=$cameraId screen=$screen ${width}x$height fps=$lower..$fps " +
                        "highSpeed=$highSpeed outputFps=$outputFps type=${type.label} hardware=$hardware regular=$regular single=$single " +
                        "fourStripes=$four instances=${caps.maxSupportedInstances} encoder=${codec.name} profile=$profile level=$level " +
                        "bitrate=${modes.last().bitrate} " +
                        "range=${video.bitrateRange} achievable=${if (full) video.getAchievableFrameRatesFor(width, height) else null}")
                    if (regular) needRegular = false
                    if (single) needSingle = false
                    if (four) needFour = false
                    if (!needRegular && !needSingle && !needFour) break
                } catch (e: Exception) { LogManager.addLog("WARN", "video", "codec probe ${codec.name}: ${e.message}") }
            }
        }
    }

    private fun encoders() = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.filter { it.isEncoder }
        .sortedBy { if (Build.VERSION.SDK_INT >= 29 && it.isHardwareAccelerated) 0 else 1 }

    fun screenModes(portrait: Boolean): List<StreamCaptureMode> {
        val modes = mutableListOf<StreamCaptureMode>()
        val codecs = encoders()
        for ((long, short) in listOf(1280 to 720, 1920 to 1080, 640 to 480)) {
            add(codecs, modes, "", true, if (portrait) short else long, if (portrait) long else short, 30, 30, false)
        }
        return modes
    }

    fun fastScreenMode(portrait: Boolean): StreamCaptureMode? {
        val modes = mutableListOf<StreamCaptureMode>()
        add(encoders(), modes, "", true, if (portrait) 720 else 1280, if (portrait) 1280 else 720, 60, 60, false)
        return modes.firstOrNull { it.fastCapable }
    }

    /** Сохранить codec, если он доступен; затем размер/FPS либо тот же размер с меньшей FPS.
     * Fallback: 720p30, затем обычный режим с максимумом FPS/площади, затем первый; пустой список даёт null. */
    fun choose(modes: List<StreamCaptureMode>, previous: StreamCaptureMode? = null): StreamCaptureMode? {
        val preferred = modes.filter { it.videoCodec == (previous?.videoCodec ?: StreamVideoCodec.H264) }
        if (preferred.isNotEmpty() && preferred.size != modes.size) return choose(preferred, previous)
        if (previous != null) {
            modes.firstOrNull { it.width == previous.width && it.height == previous.height && it.fps == previous.fps && it.fullRate120 == previous.fullRate120 }?.let { return it }
            modes.filter { it.width == previous.width && it.height == previous.height && it.fps <= previous.fps }
                .maxByOrNull { it.fps }?.let { return it }
        }
        return modes.firstOrNull { it.width == 1280 && it.height == 720 && it.fps == 30 }
            ?: modes.filter { !it.highSpeed }.maxWithOrNull(compareBy({ it.fps }, { it.width * it.height })) ?: modes.firstOrNull()
    }
}

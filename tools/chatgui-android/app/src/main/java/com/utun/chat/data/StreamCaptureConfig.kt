package com.utun.chat.data

/** AUTO следует датчику, остальные углы задаются относительно обычного положения устройства.
 * deviceDegrees/sensor — четверти оборота 0/90/180/270; targetDegrees даёт ориентацию Surface,
 * sensorRotation добавляет положение сенсора и направление front. На wire AUTO=-1 не передаётся. */
enum class StreamOrientation(val degrees: Int) {
    // -1 хранится только в настройках; в видео передаётся вычисленный угол 0/90/180/270.
    AUTO(-1), UPRIGHT(0), RIGHT(90), UPSIDE_DOWN(180), LEFT(270);

    /** Целевой поворот CameraX/Surface; датчик положения отсчитывает угол в противоположную сторону. */
    fun targetDegrees(deviceDegrees: Int = 0): Int = if (this == AUTO) (360 - deviceDegrees) % 360 else degrees

    fun sensorRotation(sensor: Int, front: Boolean, deviceDegrees: Int = 0): Int {
        val turn = targetDegrees(deviceDegrees)
        return (sensor + (if (front) turn else -turn) + 360) % 360
    }
}

/** Camera2 сохраняет выбранную частоту. В потоке 120 → 60 оставляем более свежий кадр каждой пары. */
internal fun streamOutputFps(fps: Int) = if (fps == 120) 60 else fps
internal val StreamCaptureMode.outputFps get() = if (fullRate120) fps else streamOutputFps(fps)
internal val StreamCaptureMode.gpuHighSpeed get() = highSpeed && fps == 120
internal val StreamCaptureConfig.raw60 get() = stripeInput == StreamStripeInput.RAW && mode.fps == 60
internal val StreamCaptureConfig.gpuInput get() = mode.gpuHighSpeed || stripeInput == StreamStripeInput.GPU
internal val StreamCaptureConfig.directCamera get() = stripeInput == null && !gpuInput
internal val StreamCaptureMode.divideFrames get() = fps != outputFps
internal val StreamCaptureMode.fpsLabel get() = if (divideFrames) "$fps → $outputFps" else "$fps"

// В c2.android.vp9/av1 значение -1 делает каждый кадр KEY. Большой интервал не мешает ручным запросам.
internal val StreamCaptureMode.stripeInterval get() = if (videoCodec == StreamVideoCodec.VP9 || videoCodec == StreamVideoCodec.AV1) 600 else -1
internal val StreamCaptureMode.operatingRate get() = if (software) outputFps else maxOf(120, fps)

/** RAW обрабатывает 720p30 и проверенные камеры с фиксированными 60 fps. Остальные кадры делит GPU. */
enum class StreamStripeInput { RAW, GPU }

private val StreamCaptureMode.rawFormat get() = width == 1280 && height == 720 && (fps == 30 || (fps == 60 && minimumFps == 60))

internal fun StreamCaptureMode.stripeSource(raw: Boolean, raw60: Boolean): StreamStripeInput? = when {
    stripeInput == null -> null
    rawFormat && raw && (fps == 30 || raw60) -> StreamStripeInput.RAW
    else -> StreamStripeInput.GPU
}

/** В протоколе 0 включает обычную буферизацию, 1 отправляет целый кадр сразу, 4 делит его между кодерами. */
enum class StreamCaptureLatency(val stripes: Int) {
    NORMAL(0), WHOLE_FRAME(1), FOUR_STRIPES(4);

    fun supports(mode: StreamCaptureMode): Boolean = when (this) {
        NORMAL -> mode.regular
        WHOLE_FRAME -> !mode.screen && mode.singleStripeCapable
        FOUR_STRIPES -> !mode.screen && mode.stripeInput != null
    }
}

/** Подтверждаемый режим камеры/ориентации: videoBitrate=null использует автоматически рассчитанный mode.bitrate.
 * Битрейт в бит/с проверяется по аппаратному диапазону; withMode сохраняет ориентацию и ограничивает
 * ручной выбор новым manualBitrateRange (до 12 Мбит/с), либо снимает ручной выбор при пустом диапазоне.
 * preferRaw сохраняется при смене камеры. Без RAW выбранный режим всегда работает с GPU. */
data class StreamCaptureConfig(val mode: StreamCaptureMode, val orientation: StreamOrientation = StreamOrientation.AUTO,
                               val videoBitrate: Int? = null, val fastVideo: Boolean = false,
                               val latency: StreamCaptureLatency = StreamCaptureLatency.NORMAL, val exposure4ms: Boolean = false,
                               val preferRaw: Boolean = true) {
    val stripeCount get() = latency.stripes
    val singleStripe get() = latency == StreamCaptureLatency.WHOLE_FRAME
    val stripeInput get() = when {
        latency != StreamCaptureLatency.FOUR_STRIPES -> null
        preferRaw -> mode.stripeInput
        else -> StreamStripeInput.GPU
    }
    val bitrate get() = videoBitrate ?: if (fastVideo) 2_000_000.coerceIn(mode.minimumBitrate, mode.maximumBitrate) else mode.bitrate
    init {
        require(bitrate in mode.minimumBitrate..mode.maximumBitrate)
        require(latency.supports(mode) && (!fastVideo || stripeCount == 0)) { "Incompatible latency=$latency fast=$fastVideo mode=$mode" }
        require(stripeInput != StreamStripeInput.RAW || mode.rawFormat) { "Unsupported RAW format ${mode.label}" }
        require(!exposure4ms || ((stripeCount > 0 || mode.gpuHighSpeed) && mode.exposure4msIso != null))
    }
    fun withMode(next: StreamCaptureMode, latency: StreamCaptureLatency = this.latency) = copy(mode = next, latency = latency,
        exposure4ms = next.exposure4msIso != null && if (latency == this.latency) exposure4ms && (latency.stripes > 0 || next.gpuHighSpeed)
            else latency == StreamCaptureLatency.FOUR_STRIPES,
        videoBitrate = videoBitrate?.takeUnless { next.manualBitrateRange.isEmpty() }?.coerceIn(next.manualBitrateRange))
}

/** Четыре полосы. Округление до границы макроблока совпадает с desktop и stream_bridge.c. */
internal fun stripeBoundary(height: Int, index: Int) = if (index == 4) height else ((height * index / 4 + 7) / 16) * 16
internal fun stripeHeight(height: Int, index: Int) = stripeBoundary(height, index + 1) - stripeBoundary(height, index)

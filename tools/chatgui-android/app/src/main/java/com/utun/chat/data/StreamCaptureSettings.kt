package com.utun.chat.data

/** Сохранённый выбор без аппаратных capabilities; resolve сопоставляет его с новым списком камер/modes.
 * Камера по ID, затем MAIN/первая. Если нет четырёх кодеров, пробуем целый кадр с низкой задержкой.
 * Для подходящего режима сохраняем кодек и размер/FPS, если возможно.
 * Дальнейший fallback выбирает StreamCameraModes, неверная orientation становится AUTO, bitrate ограничивается.
 * Пустой набор камеры/modes возвращает null с WARN; фактическое восстановление логируется, audio хранится отдельно. */
data class StreamCaptureSettings(val camera: String = "", val width: Int = 1280, val height: Int = 720, val fps: Int = 30,
                                 val codec: Int = StreamVideoCodec.H264.id, val rotation: Int = StreamOrientation.AUTO.degrees,
                                 val bitrate: Int? = null, val audio: Boolean = true, val stripes: Int = 0,
                                 val exposure4ms: Boolean = false, val fullRate120: Boolean = false, val preferRaw: Boolean = true) {
    fun resolve(cameras: List<StreamCamera>): StreamCaptureConfig? {
        val selected = cameras.firstOrNull { it.id == camera }
            ?: cameras.firstOrNull { it.lens.type == LensType.MAIN } ?: cameras.firstOrNull()
        if (selected == null) {
            LogManager.addLog("WARN", "stream", "capture settings: no available camera"); return null
        }
        val restored = restore(selected.modes)
        if (restored == null) {
            LogManager.addLog("WARN", "stream", "capture settings: camera=${selected.id} has no available mode"); return null
        }
        val mode = restored.mode
        if (camera.isNotEmpty() && (camera != mode.camera || width != mode.width || height != mode.height || fps != mode.fps ||
                codec != mode.videoCodec.id || rotation != restored.orientation.degrees || bitrate != restored.videoBitrate ||
                fullRate120 != mode.fullRate120 || stripes != restored.stripeCount || exposure4ms != restored.exposure4ms))
            LogManager.addLog("WARN", "stream", "capture settings adjusted: saved=$this restored=$restored")
        LogManager.addLog("INFO", "stream", "capture settings restored camera=${mode.camera} mode=${mode.label} " +
            "codec=${mode.codecLabel} latency=${restored.latency} rotation=${restored.orientation.degrees} " +
            "bitrate=${restored.videoBitrate ?: "auto"} audio=$audio preferRaw=$preferRaw stripeInput=${restored.stripeInput}")
        return restored
    }

    internal fun restore(cameraModes: List<StreamCaptureMode>): StreamCaptureConfig? {
        val latency = when {
            stripes == 4 && cameraModes.any(StreamCaptureLatency.FOUR_STRIPES::supports) -> StreamCaptureLatency.FOUR_STRIPES
            stripes in 1..4 && cameraModes.any(StreamCaptureLatency.WHOLE_FRAME::supports) -> StreamCaptureLatency.WHOLE_FRAME
            else -> StreamCaptureLatency.NORMAL
        }
        val candidates = cameraModes.filter(latency::supports)
        val modes = candidates.filter { it.videoCodec.id == codec }.ifEmpty { candidates }
        val mode = modes.firstOrNull { it.width == width && it.height == height && it.fps == fps && it.fullRate120 == fullRate120 }
            ?: modes.filter { it.width == width && it.height == height && it.fps <= fps }.maxByOrNull { it.fps }
            ?: StreamCameraModes.choose(modes) ?: return null
        val orientation = StreamOrientation.values().firstOrNull { it.degrees == rotation } ?: StreamOrientation.AUTO
        return StreamCaptureConfig(mode, orientation,
            bitrate?.takeUnless { mode.manualBitrateRange.isEmpty() }?.coerceIn(mode.manualBitrateRange),
            latency = latency, exposure4ms = (latency.stripes > 0 || mode.gpuHighSpeed) && exposure4ms && mode.exposure4msIso != null,
            preferRaw = preferRaw)
    }
}

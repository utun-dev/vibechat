package org.utunlab.cameragpu

import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.TotalCaptureResult
import android.util.Size
import android.view.Surface

/** Только граница RAW16/JNI. Захват сам создаёт кодеры, резервирует PTS и обрабатывает их callbacks. */
internal class Probe(private val count: Int, private val begin: (Long) -> Unit, error: (String) -> Unit) {
    interface Timing {
        fun returned(ptsUs: Long, sensorNs: Long, acquiredNs: Long): Boolean
        fun lane(ptsUs: Long, index: Int, readyNs: Long, drawNs: Long, queuedNs: Long)
    }
    interface Preview
    var timing: Timing? = null

    fun open(c: CameraCharacteristics, width: Int, height: Int, activeRows: Int, outputs: Array<Surface>, heights: IntArray): Surface {
        check(count == 4 && outputs.size == count && outputs.all { it.isValid })
        check(width >= 1280 && activeRows in 720..height && heights.sum() == 720)
        return Surface().apply { rendered = begin }
    }
    fun setPreview(next: Preview?) {}
    fun sensorUs(pts: Long) = 0L
    fun color(result: TotalCaptureResult) {}
    fun close() {}
}

internal object Raw60 {
    const val ACTIVE_ROWS = 1856
    fun supported(camera: String, size: Size) = camera == "1" && size == Size(3280, 2464)
}

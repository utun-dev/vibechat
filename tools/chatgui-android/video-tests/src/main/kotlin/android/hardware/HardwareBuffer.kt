package android.hardware

/** Контракт gralloc для проверки входа RAW16 и YUV-поверхностей кодеров без устройства. */
object HardwareBuffer {
    const val USAGE_CPU_READ_OFTEN = 3L
    const val USAGE_GPU_SAMPLED_IMAGE = 256L
    const val USAGE_GPU_COLOR_OUTPUT = 512L
    const val USAGE_VIDEO_ENCODE = 65536L
    const val YCBCR_420_888 = 35
    var supported: (Int, Int, Int, Long) -> Boolean = { _, _, _, _ -> true }
    fun isSupported(width: Int, height: Int, format: Int, layers: Int, usage: Long): Boolean {
        require(layers == 1)
        return supported(width, height, format, usage)
    }
}

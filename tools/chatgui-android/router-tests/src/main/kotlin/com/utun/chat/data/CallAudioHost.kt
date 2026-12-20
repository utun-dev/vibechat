package com.utun.chat.data

/** Граница Telecom для настоящего CallAudioEngine; DSP заменён только в host NativeLib. */
object TelecomCallManager {
    var connection: UtunConnection? = null
    fun connectionFor(id: Long) = connection
}

internal class FastMicrophone {
    val meta = LongArray(10)
    val source = 9
    fun read(out: ShortArray, offset: Int) = error("native input on host") as Int
    fun close() {}
    companion object { fun open(manager: android.media.AudioManager, preferred: Int, capacity: Int): FastMicrophone? = null }
}
internal class RecordingEffects(record: android.media.AudioRecord, speaker: Boolean) {
    val clean = false
    val device = 0
    val system: Boolean? = null
    fun update() {}
    fun close() {}
}

internal class AudioRouteMemory(path: AudioPath, track: CallAudioOutput) {
    val start = path.startPeriods
    fun observe(now: Long, track: CallAudioOutput, played: Long) {}
}

internal fun AndroidMicDsp.callSource(manager: android.media.AudioManager, mic: AudioPath.Mic) = preferredSource(manager)

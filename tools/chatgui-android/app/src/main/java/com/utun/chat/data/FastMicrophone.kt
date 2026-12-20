package com.utun.chat.data

import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.media.AudioRecord
import android.media.MediaRecorder.AudioSource
import android.media.audiofx.AcousticEchoCanceler
import android.media.audiofx.AudioEffect
import android.os.Build

/** Нативный reader на встроенном микрофоне. Владельцем handle остаётся capture worker. */
internal class FastMicrophone private constructor(
    private val manager: AudioManager, private var handle: Long, val source: Int, private val device: Int
) : AutoCloseable {
    // Позиция и время ADC, момент чтения, burst, остаток reader, XRUN, размер, ёмкость и остаток AAudio.
    // Последнее поле — число кадров прогрева до первого запроса PCM.
    val meta = LongArray(10)
    private var started = false
    private var nextCheck = 0L
    private var confirmed = false
    private val deadline = System.nanoTime() + 1_000_000_000L

    /** 1 — устройства и эффекты подтверждены, 0 — ждём регистрацию, -1 — нужен AudioRecord. */
    fun configuration(): Int {
        val now = System.nanoTime()
        if (now >= nextCheck && Build.VERSION.SDK_INT >= 29) {
            val config = manager.activeRecordingConfigurations.singleOrNull {
                it.clientAudioSource == source && it.audioDevice?.id == device
            }
            if (config != null) {
                if (config.isClientSilenced || config.effects.isNotEmpty() || config.clientEffects.isNotEmpty()) {
                    LogManager.addLog("WARN", "aec", "AAudio mic silenced=${config.isClientSilenced} " +
                        "effects=${config.effects.size}/${config.clientEffects.size}, switching to AudioRecord")
                    return -1
                }
                confirmed = true
            } else if (confirmed || now > deadline) {
                LogManager.addLog("WARN", "aec", "Cannot confirm AAudio mic device=$device source=$source")
                return -1
            }
            nextCheck = now + if (confirmed) 500_000_000 else 25_000_000
        }
        return if (confirmed) 1 else 0
    }

    fun read(out: ShortArray, offset: Int): Int {
        val status = configuration()
        if (status <= 0) return status
        val n = FastInput.read(handle, out, offset, meta)
        if (!started && n > 0) {
            started = true
            LogManager.addLog("INFO", "CallAudio", "Shared mic ready preset=$source burst=${meta[3]} size=${meta[6]} " +
                "capacity=${meta[7]} startupFrames=${meta[9]} readerFrames=${meta[4]}")
        }
        if (n < 0) LogManager.addLog("WARN", "CallAudio",
            "Shared mic read failed rc=$n lastReaderFrames=${meta[4]} pending=${meta[8]} xruns=${meta[5]}")
        return n
    }

    override fun close() {
        if (handle != 0L) FastInput.close(handle)
        handle = 0
    }

    companion object {
        fun open(manager: AudioManager, preferred: Int, capacity: Int): FastMicrophone? {
            if (Build.VERSION.SDK_INT < 31) return null
            val mic = manager.getDevices(AudioManager.GET_DEVICES_INPUTS).firstOrNull {
                it.type == AudioDeviceInfo.TYPE_BUILTIN_MIC
            } ?: return null
            for (preset in listOf(preferred, AudioSource.VOICE_RECOGNITION).distinct()) {
                val handle = FastInput.open(mic.id, preset, capacity)
                if (handle != 0L) return FastMicrophone(manager, handle, preset, mic.id)
                LogManager.addLog("WARN", "CallAudio", "AAudio SHARED mic unavailable device=${mic.id} source=$preset")
            }
            return null
        }
    }
}

/** Проверяет фактические эффекты AudioRecord. Управление AEC живёт ровно одну сессию записи. */
internal class RecordingEffects(private val record: AudioRecord, speaker: Boolean) : AutoCloseable {
    private val aec = if (speaker && record.audioSource == AudioSource.VOICE_COMMUNICATION &&
        AcousticEchoCanceler.isAvailable()) runCatching {
        AcousticEchoCanceler.create(record.audioSessionId)?.also {
            if (!it.enabled && it.setEnabled(true) != AudioEffect.SUCCESS)
                LogManager.addLog("WARN", "aec", "Android failed to enable AEC session=${record.audioSessionId}")
        }
    }.onFailure { LogManager.addLog("WARN", "aec", "Android AEC unavailable: $it") }.getOrNull() else null
    var device = 0
        private set
    var system: Boolean? = null
        private set
    var clean = false
        private set
    private var nextCheck = 0L
    fun update() {
        val now = System.nanoTime()
        if (now < nextCheck) return
        val config = if (Build.VERSION.SDK_INT >= 29) record.activeRecordingConfiguration else null
        device = record.routedDevice?.id ?: 0
        val effects = if (Build.VERSION.SDK_INT >= 29 && config != null) config.effects + config.clientEffects else null
        system = if (aec?.enabled == true) true else effects?.any { it.type == AudioEffect.EFFECT_TYPE_AEC }
        clean = system != true && effects?.isNotEmpty() != true && AndroidMicDsp.verifiedSource(record.audioSource, config) &&
            (Build.VERSION.SDK_INT < 29 || config != null && !config.isClientSilenced)
        nextCheck = now + if (config != null || Build.VERSION.SDK_INT < 29) 500_000_000 else 50_000_000
    }
    override fun close() { aec?.release() }
}

internal object FastInput {
    init { System.loadLibrary("utun") }
    external fun open(device: Int, preset: Int, capacity: Int): Long
    external fun read(handle: Long, pcm: ShortArray, offset: Int, meta: LongArray): Int
    external fun close(handle: Long)
    external fun locate(marker: ShortArray, mic: ShortArray, count: Int): Int
}

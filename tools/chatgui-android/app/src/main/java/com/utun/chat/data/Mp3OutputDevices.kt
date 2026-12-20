package com.utun.chat.data

import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.os.Build
import android.os.Handler
import java.util.concurrent.atomic.AtomicReference

internal enum class Mp3OutputKind { Speaker, Wired, Bluetooth, Other }

internal data class Mp3OutputDevice(val id: Int, val type: Int, val name: String, val kind: Mp3OutputKind) {
    val bluetooth get() = kind == Mp3OutputKind.Bluetooth
}

internal fun mp3OutputDevice(info: AudioDeviceInfo): Mp3OutputDevice {
    val type = info.type
    val kind = when {
        type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER ||
            (Build.VERSION.SDK_INT >= 30 && type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER_SAFE) -> Mp3OutputKind.Speaker
        type == AudioDeviceInfo.TYPE_WIRED_HEADSET || type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES ||
            type == AudioDeviceInfo.TYPE_USB_HEADSET || type == AudioDeviceInfo.TYPE_USB_DEVICE ||
            type == AudioDeviceInfo.TYPE_USB_ACCESSORY -> Mp3OutputKind.Wired
        type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP ||
            (Build.VERSION.SDK_INT >= 28 && type == AudioDeviceInfo.TYPE_HEARING_AID) ||
            (Build.VERSION.SDK_INT >= 31 && (type == AudioDeviceInfo.TYPE_BLE_HEADSET || type == AudioDeviceInfo.TYPE_BLE_SPEAKER)) ->
            Mp3OutputKind.Bluetooth
        else -> Mp3OutputKind.Other
    }
    return Mp3OutputDevice(info.id, type, info.productName.toString(), kind)
}

private val mp3OutputPriority = listOf(Mp3OutputKind.Wired, Mp3OutputKind.Bluetooth, Mp3OutputKind.Speaker)

/** Ручной выбор живёт, пока доступен выбранный выход. Авто предпочитает проводные уши, затем Bluetooth. */
internal fun mp3PreferredOutput(devices: List<Mp3OutputDevice>, selectedId: Int?, currentId: Int? = null): Mp3OutputDevice? {
    devices.firstOrNull { it.id == selectedId }?.let { return it }
    for (kind in mp3OutputPriority) {
        devices.firstOrNull { it.kind == kind && it.id == currentId }?.let { return it }
        devices.firstOrNull { it.kind == kind }?.let { return it }
    }
    return null // Android сам выбирает выход, если устройство не представлено в списке.
}

/** Управляет только предпочтением конкретного AudioTrack, не режимом звонка/рации. */
internal class Mp3TrackRouting {
    data class Target(val id: Int?, val request: Long, val topology: Long)
    data class State(val waiting: Boolean = false, val fallback: Boolean = false)
    private var target: Target? = null
    private var deadline = 0L
    private var state = State()

    fun update(wanted: Target, actual: Int?, now: Long, apply: (Int?) -> Boolean): State {
        fun fallback() {
            apply(null)
            state = State(fallback = true)
        }
        if (wanted != target) {
            val sameDevice = target?.id == wanted.id && target?.request == wanted.request && !state.fallback
            target = wanted
            if (!sameDevice) {
                deadline = now + 2_000_000
                state = State()
                if (!apply(wanted.id)) fallback()
            }
        }
        if (state.fallback || wanted.id == null) return state
        if (wanted.id == actual) {
            deadline = 0L
            state = State()
        } else {
            if (deadline == 0L) deadline = now + 2_000_000
            if (now >= deadline) fallback() else state = State(waiting = true)
        }
        return state
    }
}

/** Инвентарь музыкальных выходов обновляется callback Android даже на паузе и при скрытом окне. */
internal class Mp3OutputDevices(private val manager: AudioManager, private val handler: Handler) : AutoCloseable {
    private data class Inventory(val version: Long, val devices: List<Mp3OutputDevice>, val android: Map<Int, AudioDeviceInfo>)
    private data class Choice(val id: Int? = null, val revision: Long = 0)
    data class Snapshot(val devices: List<Mp3OutputDevice>, val selectedId: Int?, val target: Mp3TrackRouting.Target,
        val android: Map<Int, AudioDeviceInfo>)
    private val choice = AtomicReference(Choice())
    @Volatile private var inventory = Inventory(0, emptyList(), emptyMap())
    private var registered = false
    private var closed = false
    private val callback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>) = refreshFromCallback()
        override fun onAudioDevicesRemoved(removedDevices: Array<out AudioDeviceInfo>) = refreshFromCallback()
    }

    fun start() {
        manager.registerAudioDeviceCallback(callback, handler)
        registered = true
        refresh()
    }

    private fun refreshFromCallback() {
        try { refresh() }
        catch (e: Exception) { LogManager.addLog("ERROR", "MP3 listener", "Audio output inventory update failed: $e") }
    }

    @Synchronized private fun refresh() {
        if (closed) return
        val entries = manager.getDevices(AudioManager.GET_DEVICES_OUTPUTS).map { mp3OutputDevice(it) to it }
            .filter { it.first.kind != Mp3OutputKind.Other }.sortedBy { it.first.id }
        val devices = entries.map { it.first }
        val previous = inventory
        if (previous.devices == devices) return
        inventory = Inventory(previous.version + 1, devices, entries.associate { (device, info) -> device.id to info })
        LogManager.addLog("INFO", "MP3 listener", "Audio outputs changed: " +
            devices.joinToString { "${it.id}/${it.type}/${it.name}" })
    }

    fun select(id: Int?) {
        if (id != null && inventory.devices.none { it.id == id }) {
            LogManager.addLog("WARN", "MP3 listener", "Audio output no longer available id=$id")
            return
        }
        choice.updateAndGet { Choice(id, it.revision + 1) }
        LogManager.addLog("INFO", "MP3 listener", "Audio output selection=${id ?: "auto"}")
    }

    fun snapshot(currentId: Int?): Snapshot {
        val known = inventory
        val requested = choice.get()
        val selected = requested.id?.takeIf { it in known.android }
        if (requested.id != null && selected == null && choice.compareAndSet(requested, Choice(null, requested.revision)))
            LogManager.addLog("INFO", "MP3 listener", "Selected audio output disconnected id=${requested.id}; using auto")
        val preferred = mp3PreferredOutput(known.devices, selected, currentId)
        return Snapshot(known.devices, selected, Mp3TrackRouting.Target(preferred?.id, requested.revision, known.version), known.android)
    }

    override fun close() {
        synchronized(this) { closed = true }
        if (registered) manager.unregisterAudioDeviceCallback(callback)
        registered = false
    }
}

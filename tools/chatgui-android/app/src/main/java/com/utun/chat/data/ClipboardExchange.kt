package com.utun.chat.data

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.widget.Toast
import androidx.core.content.FileProvider
import com.utun.chat.ChatApplication
import com.utun.chat.R
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.UUID

/** Main владеет состоянием буфера. Только явный Send читает системный буфер, камера передаёт собственный файл.
 * Текст/PNG применяются до ACK, MP4 своих устройств подтверждается после принятия описания и скачивается по нажатию. */
object ClipboardExchange {
    const val TEXT = 1
    const val PNG = 2
    private const val FILES = 3
    private const val MAX_PIXELS = 8L * 1024 * 1024
    private const val MAX_IMAGE = 32 * 1024 * 1024
    private const val EVENT_HEADER_SIZE = 82
    private const val EVENT_PEER_OFFSET = 48
    private const val EVENT_TYPE_OFFSET = 80
    private const val EVENT_SCOPE_OFFSET = 81
    data class MemberOffer(val group: String, val peer: String, val kind: Int, val clip: ClipData)
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val busy = MutableStateFlow(false)
    val sending = busy.asStateFlow()
    sealed class Received(val kind: Int) {
        val needsDownload get() = this is Offer
        internal class Ready(kind: Int, val clip: ClipData, val file: File? = null) : Received(kind)
        internal class Offer(val header: ByteArray, val video: ClipboardVideo) : Received(FILES)
    }
    private val receivedState = MutableStateFlow<Received?>(null)
    val received = receivedState.asStateFlow()
    private val fetching = MutableStateFlow(false)
    val downloading = fetching.asStateFlow()
    private val memberState = MutableStateFlow<Map<String, MemberOffer>>(emptyMap())
    val memberOffers = memberState.asStateFlow()
    private val memberTickets = mutableMapOf<String, Long>()
    private var memberSequence = 0L
    fun dismissMember(offer: MemberOffer) {
        if (memberState.value[offer.group] === offer) {
            memberState.value = memberState.value - offer.group
            LogManager.addLog("INFO", "Clipboard", "Member notification dismissed group=${offer.group}")
        }
    }
    fun copyMember(offer: MemberOffer) {
        try { clipboard.setPrimaryClip(offer.clip); notify(R.string.clipboard_member_copied) }
        catch (e: Exception) { LogManager.addLog("WARN", "Clipboard", "Cannot copy member clipboard: $e"); notify(R.string.clipboard_failed) }
    }
    fun sender(offer: MemberOffer): String = app.members.list(offer.group).firstOrNull { it.ed25519 == offer.peer }?.name ?: offer.peer
    fun copyReceived() {
        val item = receivedState.value ?: return
        if (item is Received.Offer) { download(item); return }
        try { clipboard.setPrimaryClip((item as Received.Ready).clip) }
        catch (e: Exception) { LogManager.addLog("WARN", "Clipboard", "Cannot restore received clipboard: $e"); notify(R.string.clipboard_failed) }
    }
    private var request = 0L
    private var generation = 0L
    private val app get() = ChatApplication.instance
    private val clipboard get() = app.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
    private fun notify(id: Int) { Toast.makeText(app, AppLanguage.text(id), Toast.LENGTH_LONG).show() }
    private val directory by lazy {
        // Очистка только при первом обращении процесса. После публикации путь может использоваться до stop ядра.
        File(app.cacheDir, "clipboard").also { root ->
            check(root.isDirectory || root.mkdirs()) { "Cannot create clipboard cache" }
            val cutoff = System.currentTimeMillis() - 24 * 60 * 60 * 1000
            root.listFiles()?.filter { it.isFile && it.lastModified() < cutoff }?.forEach(::remove)
        }
    }
    private fun remove(file: File) {
        if (!file.delete() && file.exists()) LogManager.addLog("WARN", "Clipboard", "Cannot remove cached file path=$file")
    }
    private fun fileClip(file: File): ClipData = ClipData.newUri(app.contentResolver, file.extension,
        FileProvider.getUriForFile(app, "${app.packageName}.memberfiles", file))

    private fun apply(ready: Received.Ready) {
        clipboard.setPrimaryClip(ready.clip)
        receivedState.value = ready
    }

    private fun download(offer: Received.Offer) {
        if (fetching.value) return
        fetching.value = true
        scope.launch {
            var temp: File? = null
            try {
                val video = offer.video
                LogManager.addLog("INFO", "Clipboard", "Video download requested bytes=${video.size}")
                val file = withContext(Dispatchers.IO) {
                    val target = File(directory, "${UUID.randomUUID()}.mp4")
                    temp = target
                    check(directory.usableSpace >= video.size) { "Insufficient space for ${video.size} bytes" }
                    check(NativeLib.nativeClipboardPull(offer.header, video.id, video.size, target.path)) { "Video transfer failed" }
                    video.verify(target)
                    target
                }
                if (receivedState.value !== offer) {
                    LogManager.addLog("INFO", "Clipboard", "Discarding download after clipboard replacement or core stop")
                    return@launch
                }
                apply(Received.Ready(FILES, fileClip(file), file))
                temp = null
                LogManager.addLog("INFO", "Clipboard", "Downloaded video verified and copied bytes=${video.size}")
                notify(R.string.clipboard_member_copied)
            } catch (e: Exception) {
                LogManager.addLog("WARN", "Clipboard", "Video download failed: $e")
                if (receivedState.value === offer) notify(R.string.clipboard_video_failed)
            } finally {
                temp?.let { file -> withContext(Dispatchers.IO) { remove(file) } }
                fetching.value = false
            }
        }
    }
    private fun image(bytes: ByteArray): Bitmap {
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeByteArray(bytes, 0, bytes.size, bounds)
        check(bounds.outWidth > 0 && bounds.outHeight > 0 && bounds.outWidth.toLong() * bounds.outHeight <= MAX_PIXELS)
        return checkNotNull(BitmapFactory.decodeByteArray(bytes, 0, bytes.size))
    }
    private class Payload(val kind: Int, val bytes: ByteArray, val file: File? = null, val video: ClipboardVideo? = null)
    private fun videoPayload(file: File): Payload {
        val video = ClipboardVideo.prepare(file)
        return Payload(FILES, video.manifest(), file, video)
    }
    private fun pngPayload(file: File): Payload {
        check(file.length() in 1..MAX_IMAGE.toLong()) { "Invalid cached PNG size=${file.length()}" }
        return Payload(PNG, file.readBytes(), file)
    }

    private fun convertPhoto(path: String, file: File): Payload {
        val (width, height) = PhotoUtil.metadata(path)
        var sample = 1
        while (((width + sample - 1L) / sample) * ((height + sample - 1L) / sample) > MAX_PIXELS) sample *= 2
        val bitmap = checkNotNull(PhotoUtil.decodeOriented(path, sample)) { "Cannot decode camera JPEG" }
        try {
            check(bitmap.width.toLong() * bitmap.height <= MAX_PIXELS) { "Decoded image exceeds clipboard limit" }
            file.outputStream().use { check(bitmap.compress(Bitmap.CompressFormat.PNG, 100, it)) { "PNG encoding failed" } }
            LogManager.addLog("INFO", "Clipboard", "Photo converted ${width}x$height to ${bitmap.width}x${bitmap.height} bytes=${file.length()}")
        } finally { bitmap.recycle() }
        return pngPayload(file)
    }

    /** Файл уже закрыт и проверен CameraRecordScreen. После приёма только этот владелец убирает исходник. */
    fun sendCapture(path: String, video: Boolean) {
        check(!busy.value) { "Clipboard transfer already active" }
        val source = File(path)
        val ticket = ++generation
        LogManager.addLog("INFO", "Clipboard", "Preparing camera capture video=$video for own devices")
        submit(capture = ticket) {
            var target: File? = null
            try {
                val extension = if (video) "mp4" else "png"
                val file = File(directory, "${UUID.randomUUID()}.$extension")
                target = file
                val result = if (video) {
                    check(source.renameTo(file)) { "Cannot move video to clipboard cache" }
                    videoPayload(file)
                } else convertPhoto(path, file)
                target = null
                result
            } finally {
                target?.let(::remove)
                remove(source)
            }
        }
    }

    fun send() = sendTo(null, null)
    fun sendTo(group: String?, peer: String?) {
        if (busy.value) return
        try {
            val address = peer?.hexToByteArray()?.also { check(it.size == 32 && it.any { byte -> byte != 0.toByte() }) }
            val groupKey = group?.let { check(MemberFilesProtocol.validAddress(it)); it.hexToByteArray() }
            check((groupKey != null) == (address != null))
            val clip = clipboard.primaryClip
            if (clip == null || clip.itemCount != 1) { notify(R.string.clipboard_unsupported); return }
            val item = clip.getItemAt(0)
            val uri = item.uri
            val text = item.text?.toString()
            val ready = receivedState.value as? Received.Ready
            // Проверенный PNG передаём без повторного кодирования. Путь MP4 публикуем только своим устройствам.
            if (uri != null && ready?.file != null && uri == ready.clip.getItemAt(0).uri) {
                if (ready.kind == PNG) { submit(groupKey, address) { pngPayload(ready.file) }; return }
                if (ready.kind == FILES && peer == null) { submit { videoPayload(ready.file) }; return }
            }
            if (uri != null && !clip.description.hasMimeType("image/*")) { notify(R.string.clipboard_unsupported); return }
            submit(groupKey, address) {
                if (uri == null) {
                    val bytes = checkNotNull(text).toByteArray(Charsets.UTF_8)
                    check(bytes.isNotEmpty() && bytes.size <= 1024 * 1024) { "Invalid clipboard text length=${bytes.size}" }
                    Payload(TEXT, bytes)
                } else {
                    val input = checkNotNull(app.contentResolver.openInputStream(uri)).use { stream ->
                        val out = ByteArrayOutputStream()
                        val block = ByteArray(65536)
                        while (true) {
                            val n = stream.read(block); if (n < 0) break
                            check(out.size() + n <= MAX_IMAGE) { "Clipboard image exceeds 32 MiB" }
                            out.write(block, 0, n)
                        }
                        out.toByteArray()
                    }
                    val bitmap = image(input)
                    try {
                        val out = ByteArrayOutputStream()
                        check(bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)) { "PNG encoding failed" }
                        check(out.size() <= MAX_IMAGE) { "Clipboard PNG exceeds 32 MiB" }
                        Payload(PNG, out.toByteArray())
                    } finally { bitmap.recycle() }
                }
            }
        } catch (e: Exception) { LogManager.addLog("WARN", "Clipboard", "Cannot read system clipboard: $e"); notify(R.string.clipboard_failed) }
    }

    private fun submit(group: ByteArray? = null, peer: ByteArray? = null, capture: Long? = null, prepare: () -> Payload) {
        busy.value = true
        val id = ++request
        scope.launch {
            var queued = false
            try {
                val payload = withContext(Dispatchers.IO) { prepare() }
                if (capture != null && capture == generation) {
                    val file = checkNotNull(payload.file)
                    apply(Received.Ready(payload.kind, fileClip(file), file))
                    LogManager.addLog("INFO", "Clipboard", "Camera capture copied locally request=$id type=${payload.kind}")
                }
                check(id == request) { "Core stopped during clipboard preparation" }
                val video = payload.video
                queued = if (video == null) NativeLib.nativeClipboardSend(id, payload.kind, payload.bytes, group, peer)
                    else NativeLib.nativeClipboardOffer(id, payload.bytes, video.id, video.size, checkNotNull(payload.file).path)
                check(queued) { "Core rejected request=$id" }
                LogManager.addLog("INFO", "Clipboard", "Send queued request=$id type=${payload.kind} bytes=${video?.size ?: payload.bytes.size}")
            } catch (e: OutOfMemoryError) {
                LogManager.addLog("ERROR", "Clipboard", "Send image memory limit: $e"); notify(R.string.clipboard_failed)
            } catch (e: Exception) {
                LogManager.addLog("WARN", "Clipboard", "Send failed request=$id: $e"); notify(R.string.clipboard_failed)
            } finally {
                if (!queued && id == request) busy.value = false
            }
        }
    }
    fun onEvent(type: Int, data: ByteArray?) {
        if (type == 13) {
            generation++; request++; busy.value = false
            if (receivedState.value is Received.Offer) receivedState.value = null
            memberTickets.clear(); memberState.value = emptyMap()
            return
        }
        if (type == 78) {
            if (data == null || data.size != 25) { LogManager.addLog("ERROR", "Clipboard", "Invalid result"); return }
            val buffer = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
            if (buffer.long != request) return
            val state = buffer.get().toInt()
            if (state == 0) return
            busy.value = false
            val total = buffer.int; val delivered = buffer.int; val unavailable = buffer.int; val failed = buffer.int
            LogManager.addLog("INFO", "Clipboard", "Result state=$state total=$total delivered=$delivered unavailable=$unavailable failed=$failed")
            if (state == 2) notify(R.string.clipboard_failed)
            else Toast.makeText(app, AppLanguage.text(R.string.clipboard_result, delivered, unavailable, failed), Toast.LENGTH_LONG).show()
            return
        }
        if (type != 77 || data == null || data.size <= EVENT_HEADER_SIZE || data.size > EVENT_HEADER_SIZE + MAX_IMAGE) {
            LogManager.addLog("ERROR", "Clipboard", "Invalid received snapshot"); return
        }
        val header = data.copyOfRange(0, EVENT_HEADER_SIZE); val kind = data[EVENT_TYPE_OFFSET].toInt(); val member = data[EVENT_SCOPE_OFFSET].toInt() == 1
        val groupKey = data.copyOfRange(16, EVENT_PEER_OFFSET)
        val group = groupKey.toHexString()
        val peerBytes = data.copyOfRange(EVENT_PEER_OFFSET, EVENT_TYPE_OFFSET)
        val peer = peerBytes.toHexString()
        if (groupKey.all { it == 0.toByte() } || peerBytes.all { it == 0.toByte() } || data[EVENT_SCOPE_OFFSET].toInt() !in 0..1 || (member && group !in memberState.value && memberState.value.size >= 8)) {
            LogManager.addLog("WARN", "Clipboard", "Invalid scope or pending limit"); NativeLib.nativeClipboardApplied(header, false); return
        }
        val ticket = if (member) (++memberSequence).also { memberTickets[group] = it } else ++generation
        scope.launch {
            var success = false
            try {
                val content = withContext(Dispatchers.IO) {
                    val payload = data.copyOfRange(EVENT_HEADER_SIZE, data.size)
                    when (kind) {
                        TEXT -> String(payload, Charsets.UTF_8).also { check(payload.size <= 1024 * 1024 && it.toByteArray(Charsets.UTF_8).contentEquals(payload)) }
                        PNG -> {
                            check(payload.take(8).toByteArray().contentEquals(byteArrayOf(-119, 80, 78, 71, 13, 10, 26, 10)))
                            image(payload).recycle()
                            File(directory, "${UUID.randomUUID()}.png").also { it.writeBytes(payload) }
                        }
                        FILES -> {
                            check(!member) { "Video clipboard requires own device" }
                            Received.Offer(header, ClipboardVideo.parse(payload))
                        }
                        else -> error("Unknown clipboard type=$kind")
                    }
                }
                check(ticket == if (member) memberTickets[group] else generation)
                if (content is Received.Offer) {
                    receivedState.value = content
                    LogManager.addLog("INFO", "Clipboard", "Video available for download bytes=${content.video.size}")
                    notify(R.string.clipboard_video_available)
                } else {
                    val clip = if (content is File) fileClip(content) else ClipData.newPlainText("text", content as String)
                    if (member) {
                        check(group in memberState.value || memberState.value.size < 8)
                        memberState.value = memberState.value + (group to MemberOffer(group, peer, kind, clip)); app.members.ensure(group)
                    } else apply(Received.Ready(kind, clip, content as? File))
                }
                success = true
                LogManager.addLog("INFO", "Clipboard", "Received type=$kind bytes=${data.size - EVENT_HEADER_SIZE} member=$member applied=${!member && kind != FILES}")
            } catch (e: OutOfMemoryError) { LogManager.addLog("ERROR", "Clipboard", "Receive image memory limit: $e") }
            catch (e: Exception) { LogManager.addLog("WARN", "Clipboard", "Receive failed: $e") }
            if (member && memberTickets[group] == ticket) memberTickets.remove(group)
            if (!NativeLib.nativeClipboardApplied(header, success)) LogManager.addLog("WARN", "Clipboard", "Cannot post applied ACK")
        }
    }
}

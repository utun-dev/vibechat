package com.utun.chat.data

import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.security.MessageDigest
import java.util.UUID

/** Один MP4 в общем файловом формате ClipboardFiles v1. Путь из манифеста никогда не используется на диске.
 * Вычисление и проверка SHA-256 идут на IO, файл целиком в память не читается. Ошибки логирует ClipboardExchange. */
internal class ClipboardVideo private constructor(val id: ByteArray, val size: Long, private val sha256: String) {
    fun manifest(): ByteArray {
        val hex = id.toHexString()
        val name = "VibeChat-$hex.mp4"
        val entry = JSONObject().put("path", name).put("directory", false).put("id", hex)
            .put("size", size.toString()).put("sha256", sha256)
        return JSONObject().put("version", 1).put("roots", JSONArray().put(name))
            .put("entries", JSONArray().put(entry)).toString().encodeToByteArray()
    }

    fun verify(file: File) {
        check(file.length() == size) { "Video size mismatch expected=$size actual=${file.length()}" }
        check(digest(file) == sha256) { "Video SHA-256 mismatch" }
    }

    companion object {
        private fun digest(file: File): String {
            val hash = MessageDigest.getInstance("SHA-256")
            file.inputStream().use { input ->
                val buffer = ByteArray(256 * 1024)
                while (true) {
                    val count = input.read(buffer)
                    if (count < 0) break
                    hash.update(buffer, 0, count)
                }
            }
            return hash.digest().toHexString()
        }

        fun prepare(file: File): ClipboardVideo {
            val size = file.length()
            require(size > 0) { "Missing or empty video snapshot" }
            val id = UUID.randomUUID().toString().replace("-", "").hexToByteArray()
            return ClipboardVideo(id, size, digest(file))
        }

        fun parse(bytes: ByteArray): ClipboardVideo {
            require(bytes.size in 1..1024 * 1024) { "Invalid file manifest size" }
            val json = JSONObject(bytes.decodeToString(throwOnInvalidSequence = true))
            val roots = json.getJSONArray("roots")
            val entries = json.getJSONArray("entries")
            require(json.get("version") == 1 && roots.length() == 1 && entries.length() == 1) { "Expected a single file in manifest v1" }
            val entry = entries.getJSONObject(0)
            fun field(key: String) = entry.get(key) as? String ?: throw IllegalArgumentException("Expected a string for MP4 field $key")
            val name = field("path")
            require(roots.get(0) == name && entry.get("directory") == false && name.endsWith(".mp4", ignoreCase = true) &&
                name.length > 4 && name.encodeToByteArray().size <= 255 && name.none { it.isISOControl() || it in "/\\:*?\"<>|" }) {
                "Expected a single MP4 at the clipboard root"
            }
            val decimal = field("size")
            val size = decimal.toLongOrNull()
            require(size != null && size > 0 && size.toString() == decimal) { "Invalid video size" }
            val id = field("id")
            val hash = field("sha256")
            require(id.matches(Regex("[0-9a-f]{32}")) && hash.matches(Regex("[0-9a-f]{64}"))) { "Invalid video object ID or SHA-256" }
            return ClipboardVideo(id.hexToByteArray(), size, hash)
        }
    }
}

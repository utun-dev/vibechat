package com.utun.chat.data

import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ClipboardVideoTest {
    @get:Rule val folder = TemporaryFolder()

    private val id = "0123456789abcdef0123456789abcdef"
    private val hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    private val manifest = """{"version":1,"roots":["clip.mp4"],"entries":[
        {"path":"clip.mp4","id":"$id","directory":false,"size":"3","sha256":"$hash"}]}"""

    @Test fun cameraSnapshotMatchesDesktopFormatAndPreservesBytes() {
        val file = folder.newFile("private-camera-name.mp4").apply { writeText("abc") }
        val offer = ClipboardVideo.prepare(file)
        val data = offer.manifest()
        val json = JSONObject(data.decodeToString())
        val entry = json.getJSONArray("entries").getJSONObject(0)
        assertEquals(1, json.get("version"))
        assertEquals(false, entry.get("directory"))
        assertEquals("3", entry.get("size"))
        assertEquals(hash, entry.get("sha256"))
        assertEquals(json.getJSONArray("roots").getString(0), entry.getString("path"))
        assertTrue(entry.getString("path").endsWith(".mp4"))
        assertFalse(data.decodeToString().contains(file.name))
        assertEquals(16, offer.id.size)
        assertFalse(offer.id.contentEquals(ClipboardVideo.prepare(file).id))
        val received = ClipboardVideo.parse(data)
        assertArrayEquals(offer.id, received.id)
        received.verify(file)
    }

    @Test fun onlyExactVerifiedContentCanBeCopied() {
        val offer = ClipboardVideo.parse(manifest.encodeToByteArray())
        val file = folder.newFile()
        assertEquals(3L, offer.size)
        assertEquals(id, offer.id.toHexString())
        assertThrows(IllegalArgumentException::class.java) { ClipboardVideo.prepare(file) }
        file.writeText("ab")
        assertThrows(IllegalStateException::class.java) { offer.verify(file) }
        file.writeText("xyz")
        assertThrows(IllegalStateException::class.java) { offer.verify(file) }
        file.writeText("abc")
        offer.verify(file)
    }

    @Test fun malformedOrUnsupportedOffersAreRejectedBeforeDownload() {
        val invalid = listOf(
            manifest.replace("clip.mp4", "../clip.mp4"), manifest.replace("clip.mp4", "clip.txt"),
            manifest.replaceFirst("clip.mp4", "other.mp4"), manifest.replace("false", "true"),
            manifest.replace("false", "\"false\""), manifest.replace("1,", "2,"),
            manifest.replace("\"3\"", "3"), manifest.replace("\"3\"", "\"03\""), manifest.replace("\"3\"", "\"0\""),
            manifest.replace("\"3\"", "\"9223372036854775808\""), manifest.replace(id, "ff"), manifest.replace(hash, "g".repeat(64)),
            manifest.replace("entries\":[", "entries\":[{},")
        )
        invalid.forEach { json -> assertThrows(IllegalArgumentException::class.java) { ClipboardVideo.parse(json.encodeToByteArray()) } }
    }

    @Test fun videoSizeIsNotLimitedToAnIntOrClipboardImageSize() {
        val data = manifest.replace("\"3\"", "\"4294967296\"").encodeToByteArray()
        assertEquals(4294967296L, ClipboardVideo.parse(data).size)
    }
}

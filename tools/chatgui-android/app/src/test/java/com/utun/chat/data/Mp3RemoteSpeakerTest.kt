package com.utun.chat.data

import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.async
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.yield
import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Test

class Mp3RemoteSpeakerTest {
    private fun page(seq: Int, first: Int, numbers: List<Int>, version: Int = 1) = JSONObject()
        .put("view", "window").put("revision", version.toString()).put("sequence", seq)
        .put("count", 65).put("first", first).put("numbers", JSONArray(numbers))

    @Test fun accumulatePagesAndDiscardObsoleteReplies() {
        val first = Mp3Remote.Speakers.read(null, "host", page(1, 0, (1..64).toList()), 10)
        assertEquals(64, first.nextPage())
        val complete = Mp3Remote.Speakers.read(first, "host", page(3, 64, listOf(70)), 20)
        assertEquals(0, complete.nextPage())
        assertEquals(70, complete.numbers[64])
        assertSame(complete, Mp3Remote.Speakers.read(complete, "host", page(2, 64, listOf(65)), 30))
        val changed = Mp3Remote.Speakers.read(complete, "host", page(4, 64, listOf(71), 2), 40)
        assertEquals(mapOf(64 to 71), changed.numbers)
        val closed = Mp3Remote.Speakers.read(changed, "host", JSONObject().put("sequence", 5), 50)
        assertTrue(closed.numbers.isEmpty())
    }

    @Test fun rapidTapsToggleTheAcknowledgedSelection() = runBlocking {
        val shown = Mp3Remote.Speakers.read(null, "host", page(1, 0, listOf(1, 2)), 10)
        val states = MutableStateFlow(mapOf("peer" to shown))
        val keys = Mp3Remote.SpeakerKeys()
        val sent = mutableListOf<Int>()
        fun press(number: Int) = async(start = CoroutineStart.UNDISPATCHED) {
            keys.press("peer", shown, number, states) { _, pin -> sent.add(pin); Mp3Remote.SendResult.Queued }
        }
        val taps = listOf(press(1), press(1), press(2), press(1))
        listOf(1, 0, 2, 1).forEachIndexed { index, pin ->
            assertEquals(index + 1, sent.size)
            assertEquals(pin, sent.last())
            states.value = mapOf("peer" to shown.copy(pin = pin, revision = (index + 2).toString()))
            assertEquals(Mp3Remote.SendResult.Queued, taps[index].await())
            yield()
        }
    }
}

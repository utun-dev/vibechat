package com.utun.chat.data

import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Test

class OwnJournalReviewTest {
    @Test fun displayKeepsExactSequenceAndText() {
        val seq = Long.MAX_VALUE - 1
        val action = JSONObject().put("seq", seq.toString()).put("action", "edit")
            .put("target", "1".repeat(64)).put("preview", "Исправленное сообщение")
        val page = JSONObject().put("channel", "a".repeat(64)).put("name", "Группа")
            .put("first", seq.toString()).put("through", seq.toString()).put("actions", JSONArray().put(action))
        val review = OwnJournalReview.decode(page)
        assertEquals(seq, review.through)
        assertEquals("Исправленное сообщение", review.actions.single().preview)
        assertThrows(IllegalArgumentException::class.java) {
            OwnJournalReview.decode(page.put("through", Long.MAX_VALUE.toString()))
        }
    }
}

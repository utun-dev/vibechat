package com.utun.chat.data

import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Test

class OwnJournalReviewTest {
    @Test fun conflictIdentifiesOneBlockWithoutReplayableActions() {
        val page = JSONObject().put("channel", "b".repeat(64)).put("name", "Группа").put("conflict", true)
            .put("first", "12").put("through", "12").put("actions", JSONArray())
        val review = OwnJournalReview.decode(page)
        assertTrue(review.conflict)
        assertEquals(12L, review.first)
        assertTrue(review.actions.isEmpty())
        assertThrows(IllegalArgumentException::class.java) { OwnJournalReview.decode(page.put("through", "13")) }
    }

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

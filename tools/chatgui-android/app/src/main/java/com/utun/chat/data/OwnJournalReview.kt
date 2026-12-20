package com.utun.chat.data

import org.json.JSONObject

/** Строковые номера сохраняют точное 64-битное значение подписанной записи. */
data class OwnJournalReview(
    val channel: String,
    val name: String,
    val first: Long,
    val through: Long,
    val actions: List<Action>,
    val conflict: Boolean = false,
    val waiting: Boolean = false,
    val failed: Boolean = false,
) {
    data class Action(val seq: Long, val kind: String, val target: String, val preview: String)

    companion object {
        fun decode(json: JSONObject): OwnJournalReview {
            val channel = json.getString("channel")
            val first = json.getString("first").toLong()
            val through = json.getString("through").toLong()
            val rows = json.getJSONArray("actions")
            val conflict = json.optBoolean("conflict")
            require(channel.length == 64 && channel.all { it in '0'..'9' || it in 'a'..'f' })
            require(first > 0 && through >= first && through - first < 8)
            require(if (conflict) first == through && rows.length() == 0 else rows.length().toLong() == through - first + 1)
            val actions = List(rows.length()) { index ->
                val row = rows.getJSONObject(index)
                val seq = row.getString("seq").toLong()
                require(seq == first + index)
                Action(seq, row.getString("action"), row.getString("target"), row.getString("preview"))
            }
            return OwnJournalReview(channel, json.getString("name"), first, through, actions, conflict)
        }
    }
}

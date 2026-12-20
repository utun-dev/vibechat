package com.utun.chat.data

import java.nio.ByteBuffer
import java.util.UUID

/** Порядок значений совпадает с ma_stage ядра. Неизвестный размер даёт percent=null. */
enum class PreparationStage { Preparing, Copy, Video, Voice, Encrypt, Hash, Sign }
data class PreparationProgress(val stage: PreparationStage, val percent: Int?)

/** CHAT_EVT_ATTACHMENT_PREPARATION. Состояние относится только к UUID одной задачи в одном чате. */
data class PreparationEvent(val target: String, val job: UUID, val state: Int, val progress: PreparationProgress) {
    val finished get() = state == 1 || state == 2

    companion object {
        fun read(data: ByteArray?): PreparationEvent? {
            val length = data?.firstOrNull()?.toInt() ?: return null
            if (length !in 1..67 || data.size != length + 20) return null
            val bytes = ByteBuffer.wrap(data, length + 1, 19)
            val id = UUID(bytes.long, bytes.long)
            val stage = PreparationStage.entries.getOrNull(bytes.get().toInt()) ?: return null
            val percent = bytes.get().toInt()
            val state = bytes.get().toInt()
            if (percent !in -1..99 || state !in 0..3) return null
            return PreparationEvent(String(data, 1, length, Charsets.UTF_8), id, state, PreparationProgress(stage, percent.takeIf { it >= 0 }))
        }
    }
}

/** Первой показываем самую раннюю активную задачу. Поздний прогресс не возобновляет завершённую задачу. */
data class AttachmentPreparation(val jobs: Map<UUID, PreparationProgress> = emptyMap(), val failed: Boolean = false) {
    fun apply(event: PreparationEvent) = when {
        event.finished -> copy(jobs = jobs - event.job, failed = failed || event.state == 2)
        event.state == 0 -> AttachmentPreparation(jobs + (event.job to event.progress))
        event.job in jobs -> copy(jobs = jobs + (event.job to event.progress))
        else -> this
    }
}

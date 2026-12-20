package com.utun.chat.data

import java.nio.ByteBuffer
import java.util.UUID
import org.junit.Assert.*
import org.junit.Test

class AttachmentPreparationTest {
    private fun packet(id: Long, state: Int, stage: Int = 0, percent: Int = 255): ByteArray =
        ByteBuffer.allocate(25).put(5).put("dm:42".toByteArray()).putLong(0).putLong(id)
            .put(stage.toByte()).put(percent.toByte()).put(state.toByte()).array()

    @Test fun progressIsPerJobAndCannotRestartCompletedWork() {
        var current = AttachmentPreparation()
        fun receive(data: ByteArray) {
            val event = requireNotNull(PreparationEvent.read(data))
            assertEquals("dm:42", event.target)
            current = current.apply(event)
        }
        receive(packet(10, 0))
        assertNull(current.jobs.values.first().percent)
        receive(packet(20, 0, 1, 12))
        receive(packet(10, 3, 2, 45))
        assertEquals(PreparationProgress(PreparationStage.Video, 45), current.jobs.values.first())
        receive(packet(20, 3, 4, 33))
        assertEquals(PreparationProgress(PreparationStage.Encrypt, 33), current.jobs[UUID(0, 20)])
        receive(packet(10, 2))
        receive(packet(10, 3, 2, 70))
        assertTrue(current.failed)
        assertEquals(1, current.jobs.size)
        receive(packet(20, 1))
        assertTrue(current.failed && current.jobs.isEmpty())
        receive(packet(30, 0))
        assertFalse(current.failed)
    }

    @Test fun rejectsBadPreparationPayload() {
        assertNull(PreparationEvent.read(null))
        assertNull(PreparationEvent.read(packet(1, 0).copyOf(23)))
        assertNull(PreparationEvent.read(packet(1, 3, 2, 101)))
        assertNull(PreparationEvent.read(packet(1, 4)))
        assertNull(PreparationEvent.read(packet(1, 0, 7)))
    }
}

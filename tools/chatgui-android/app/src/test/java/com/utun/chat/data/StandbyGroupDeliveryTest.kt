package com.utun.chat.data

import org.junit.Assert.assertEquals
import org.junit.Test

class StandbyGroupDeliveryTest {
    @Test fun defaultModeAndLimit() {
        assertEquals(StandbyGroupDelivery.Limit, StandbyGroupDelivery.fromValue(null))
        assertEquals(StandbyGroupDelivery.Limit, StandbyGroupDelivery.fromValue(4))
        assertEquals(10, StandbyGroupDelivery.limit(null))
    }

    @Test fun settingCodesAndLimitsRoundTrip() {
        val modes = listOf(StandbyGroupDelivery.Send, StandbyGroupDelivery.Skip, StandbyGroupDelivery.Delay, StandbyGroupDelivery.Limit)
        modes.forEachIndexed { code, mode ->
            assertEquals(code, mode.wireValue)
            assertEquals(mode, StandbyGroupDelivery.fromValue(code))
        }
        for (limit in listOf(1, 10, 25, 65535)) assertEquals(limit, StandbyGroupDelivery.limit(limit))
        for (limit in listOf(-1, 0, 65536)) assertEquals(10, StandbyGroupDelivery.limit(limit))
    }
}

package dev.pdisp

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class RefreshPolicyTest {
    private fun modes(vararg hz: Float) = hz.mapIndexed { i, f -> RefreshPolicy.Mode(i + 1, f) }

    @Test fun exactRateWins() {
        val m = modes(60f, 90f, 120f)
        assertEquals(90f, RefreshPolicy.pick(m, 90000)!!.hz, 0.01f)
        assertEquals(120f, RefreshPolicy.pick(m, 120000)!!.hz, 0.01f)
        assertEquals(60f, RefreshPolicy.pick(m, 60000)!!.hz, 0.01f)
    }

    @Test fun panelReportsSlightlyOffRates() { // 59.99 and 119.99 are what some panels report for 60 and 120
        val m = modes(59.99f, 119.99f)
        assertEquals(119.99f, RefreshPolicy.pick(m, 120000)!!.hz, 0.01f)
        assertEquals(59.99f, RefreshPolicy.pick(m, 60000)!!.hz, 0.01f)
    }

    @Test fun wholeMultipleBeatsAnUnevenRate() { // 60 Hz stream, panel has 90 and 120: 120 shows each picture for two refreshes, 90 would judder
        assertEquals(120f, RefreshPolicy.pick(modes(90f, 120f), 60000)!!.hz, 0.01f)
        assertEquals(90f, RefreshPolicy.pick(modes(30f, 90f), 60000)!!.hz, 0.01f) // no 60 and no multiple of it: the next rate up
    }

    @Test fun noMultipleTakesTheNextRateUp() { // 90 stream on a 60 and 120 panel: 120 (a refresh longer for some pictures)
        assertEquals(120f, RefreshPolicy.pick(modes(60f, 120f), 90000)!!.hz, 0.01f)
    }

    @Test fun streamFasterThanThePanelTakesTheFastestMode() {
        assertEquals(60f, RefreshPolicy.pick(modes(30f, 60f), 120000)!!.hz, 0.01f)
    }

    @Test fun nothingToChooseFrom() {
        assertNull(RefreshPolicy.pick(emptyList(), 90000))
        assertNull(RefreshPolicy.pick(modes(60f), 0))
    }
}

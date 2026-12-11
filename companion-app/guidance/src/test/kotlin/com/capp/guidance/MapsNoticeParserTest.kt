package com.capp.guidance

import com.capp.protocol.TurnType
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

/**
 * Golden samples: the strings below are the shapes Maps actually posts in its
 * navigation notification (title = instruction, text = distance/remaining).
 */
class MapsNoticeParserTest {

    private val now = 1_764_000_000L

    @Test
    fun readsTurnOntoStreetWithDistance() {
        val cue = assertNotNull(MapsNoticeParser.parse("Turn right onto Oak Avenue", "In 200 m", now))
        assertEquals(TurnType.RIGHT, cue.turn)
        assertEquals(200, cue.distanceM)
        assertEquals("Oak Avenue", cue.streetName)
        assertTrue(cue.isUseful)
    }

    @Test
    fun sharpLeftWinsOverLeft() {
        val cue = assertNotNull(MapsNoticeParser.parse("Sharp left onto Le Loi", "In 80 m", now))
        assertEquals(TurnType.SHARP_LEFT, cue.turn)
    }

    @Test
    fun keepLeftIsSlightLeft() {
        val cue = assertNotNull(MapsNoticeParser.parse("Keep left toward Nguyen Hue", "300 m", now))
        assertEquals(TurnType.SLIGHT_LEFT, cue.turn)
        assertEquals("Nguyen Hue", cue.streetName)
    }

    @Test
    fun kilometresConvertToMeters() {
        val cue = assertNotNull(MapsNoticeParser.parse("Turn left onto Highway 1", "In 1.5 km", now))
        assertEquals(1500, cue.distanceM)
    }

    @Test
    fun milesAndFeetConvert() {
        assertEquals(1609, MapsNoticeParser.parse("Turn left", "In 1 mi", now)?.distanceM)
        assertEquals(91, MapsNoticeParser.parse("Turn left", "In 300 ft", now)?.distanceM)
    }

    @Test
    fun roundaboutAndUturn() {
        assertEquals(TurnType.ROUNDABOUT,
                     MapsNoticeParser.parse("At the roundabout, take the 2nd exit", "120 m", now)?.turn)
        assertEquals(TurnType.UTURN,
                     MapsNoticeParser.parse("Make a U-turn onto Main St", "50 m", now)?.turn)
    }

    @Test
    fun arrivalIsRecognised() {
        assertEquals(TurnType.ARRIVE,
                     MapsNoticeParser.parse("Arrive at your destination", "", now)?.turn)
    }

    @Test
    fun remainingTimeBecomesAbsoluteEta() {
        val cue = assertNotNull(MapsNoticeParser.parse("Turn right onto Oak Ave", "3.2 km · 12 min", now))
        // 3200 m, and an ETA 12 minutes from the sample clock.
        assertEquals(3200, cue.distanceM)
        assertEquals(now + 12 * 60, cue.etaEpochSeconds)
    }

    @Test
    fun unknownTextDegradesToNoTurnButKeepsTheRest() {
        val cue = assertNotNull(MapsNoticeParser.parse("Continue straight for a while", "400 m", now))
        assertEquals(TurnType.NONE, cue.turn)
        assertEquals(400, cue.distanceM)
        // No "onto"/"on", so no name is claimed rather than guessing the line.
        assertEquals("", cue.streetName)
        assertTrue(cue.isUseful)
    }

    @Test
    fun blankNotificationIsIgnored() {
        assertNull(MapsNoticeParser.parse("", "", now))
        assertNull(MapsNoticeParser.parse("   ", "\n", now))
    }

    @Test
    fun streetNameIsTrimmedOfDistanceTail() {
        assertEquals("Oak Ave", MapsNoticeParser.streetName("Turn right onto Oak Ave · 200 m"))
        assertEquals("Oak Ave", MapsNoticeParser.streetName("Turn right onto Oak Ave, 200 m"))
    }
}

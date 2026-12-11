package com.capp

import com.capp.guidance.MapsNoticeParser
import com.capp.protocol.TurnType

/**
 * The live navigation session, as far as the phone knows it.
 *
 * Google Maps will not hand out a route or a position, so this holds only what
 * its notification does expose: the instruction, the distance to it and the
 * remaining time. [WatchService] streams a STATE packet from here once a second,
 * which is what makes the watch draw an arrow and a distance at all: the
 * watch's HUD reads the turn from STATE, not from the street-name
 * characteristic.
 *
 * The position comes from the phone's own last known fix when CApp has location
 * permission. Without it the watch still gets the instruction and distance, and
 * the map simply has nothing to centre on (0,0), which is honest rather than a
 * fake location.
 */
object NavSession {
    /** Latest cue read from Maps' notification. */
    data class Active(
        val turn: TurnType,
        val distanceM: Int?,
        val streetName: String,
        val etaEpochSeconds: Long?,
        val updatedAtMs: Long,
    )

    @Volatile
    var active: Active? = null
        private set

    /** Coarse phone position, or null when location is unavailable. */
    @Volatile
    var lat: Double? = null

    @Volatile
    var lon: Double? = null

    /**
     * Set when the user deliberately stopped guidance, and kept until Maps'
     * navigation notification is actually removed.
     *
     * Without it the next notification update — which Maps posts every few
     * seconds while still navigating — would recreate the session immediately,
     * and "stop" would look like it did nothing.
     */
    @Volatile
    var dismissed = false
        private set

    /** Called on every notification update from Maps. */
    fun update(cue: MapsNoticeParser.Cue, nowMs: Long = System.currentTimeMillis()) {
        val previous = active
        // A new trip starts with a new instruction; carrying the old arrival
        // time across would show an ETA from the previous destination.
        val isNewTrip = previous == null
        active = Active(
            turn = cue.turn,
            distanceM = cue.distanceM,
            // Maps omits the remaining time on some updates, so within one trip
            // the newest value that exists is kept.
            etaEpochSeconds = if (isNewTrip) cue.etaEpochSeconds
                              else cue.etaEpochSeconds ?: previous.etaEpochSeconds,
            streetName = cue.streetName,
            updatedAtMs = nowMs,
        )
        notifyChanged()
    }

    /** User asked to stop: clear now and ignore updates until Maps ends the trip. */
    fun stop() {
        active = null
        dismissed = true
        notifyChanged()
    }

    fun updatePosition(latValue: Double?, lonValue: Double?) {
        lat = latValue
        lon = lonValue
    }

    /** Maps' navigation notification went away, so a new trip may start cleanly. */
    fun clear() {
        active = null
        dismissed = false
        notifyChanged()
    }

    /**
     * Called whenever the session changes, including a stop from the watch while
     * the Activity is in the foreground. Kept deliberately tiny: the only
     * listener is the nav card.
     */
    var onChange: (() -> Unit)? = null

    private fun notifyChanged() {
        onChange?.invoke()
    }
}

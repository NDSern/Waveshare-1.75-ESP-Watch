package com.capp.protocol

/**
 * Translates routing-engine lane data into the watch's LANES payload.
 *
 * OSRM gives one object per physical lane: `indications` (what the road paint
 * says) and `valid` (is this lane a legal choice for the manoeuvre). Valhalla
 * gives the same information as bitmasks (`directions` / `active`). This maps
 * either shape onto [Lane], which is what goes over the air.
 *
 * Only the recommended lane set is emitted. A lane that is `valid` but not
 * `active` means "legal now, but you would need another lane change", which a
 * glanceable strip cannot express; MapMap drops the same flag from its banner
 * for the same reason.
 */
object LaneMapper {

    /** OSRM indication string -> wire bit. Unknown values are ignored. */
    private val OSRM_NAMES = mapOf(
        "none" to LaneBits.NONE,
        "straight" to LaneBits.STRAIGHT,
        "slight left" to LaneBits.SLIGHT_LEFT,
        "left" to LaneBits.LEFT,
        "sharp left" to LaneBits.SHARP_LEFT,
        "slight right" to LaneBits.SLIGHT_RIGHT,
        "right" to LaneBits.RIGHT,
        "sharp right" to LaneBits.SHARP_RIGHT,
        "uturn" to LaneBits.UTURN,
    )

    /** Maneuver modifier -> the bit that should light up for it. */
    private val MODIFIER_BITS = mapOf(
        "straight" to LaneBits.STRAIGHT,
        "slight left" to LaneBits.SLIGHT_LEFT,
        "left" to LaneBits.LEFT,
        "sharp left" to LaneBits.SHARP_LEFT,
        "slight right" to LaneBits.SLIGHT_RIGHT,
        "right" to LaneBits.RIGHT,
        "sharp right" to LaneBits.SHARP_RIGHT,
        "uturn" to LaneBits.UTURN,
    )

    /** One OSRM `intersections[].lanes[]` entry. */
    data class OsrmLane(val indications: List<String>, val valid: Boolean)

    /**
     * Builds the strip for an approaching manoeuvre.
     *
     * @param lanes OSRM lanes for the intersection.
     * @param modifier the manoeuvre's modifier ("left", "straight", ...).
     * @return lanes to send, or an empty list when there is nothing worth
     *   showing (no data, or no lane is actually recommended).
     */
    fun fromOsrm(lanes: List<OsrmLane>, modifier: String?): List<Lane> {
        if (lanes.isEmpty()) return emptyList()
        val want = MODIFIER_BITS[modifier?.lowercase() ?: ""] ?: 0

        val mapped = lanes.map { lane ->
            var bits = 0
            for (name in lane.indications) {
                bits = bits or (OSRM_NAMES[name.lowercase()] ?: 0)
            }
            if (bits == 0) bits = LaneBits.NONE
            // Only a valid lane can be the recommended one.
            val highlight = if (lane.valid && want != 0 && (bits and want) != 0) want else 0
            Lane(LaneIndicationSet(bits), highlight)
        }

        // Nothing recommended (or no usable modifier): the strip would say
        // nothing useful, so send nothing.
        if (mapped.none { it.highlight != 0 }) return emptyList()
        return mapped
    }

    /**
     * Valhalla `turn_lanes` shape, for when the client moves to Valhalla.
     * `active` is a bitmask, not a boolean; a non-zero mask marks the
     * recommended lane.
     */
    data class ValhallaLane(val directions: Int, val active: Int = 0)

    fun fromValhalla(lanes: List<ValhallaLane>): List<Lane> {
        if (lanes.isEmpty()) return emptyList()
        val mapped = lanes.map { lane ->
            var highlight = 0
            if (lane.active != 0) {
                // Single-indication active masks name the direction; multi-bit
                // masks only say "be here", so light the first known bit.
                highlight = firstBit(lane.active)
            }
            val bits = if (lane.directions != 0) lane.directions else LaneBits.NONE
            Lane(LaneIndicationSet(bits), highlight)
        }
        if (mapped.none { it.highlight != 0 }) return emptyList()
        return mapped
    }

    private fun firstBit(mask: Int): Int {
        for (b in listOf(
            LaneBits.STRAIGHT, LaneBits.SLIGHT_LEFT, LaneBits.LEFT, LaneBits.SHARP_LEFT,
            LaneBits.SLIGHT_RIGHT, LaneBits.RIGHT, LaneBits.SHARP_RIGHT, LaneBits.UTURN,
        )) {
            if ((mask and b) != 0) return b
        }
        return 0
    }
}

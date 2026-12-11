package com.capp.guidance

import com.capp.protocol.TurnType

/**
 * What Google Maps puts in its ongoing navigation notification, turned into the
 * fields the watch draws.
 *
 * Maps shares no route with other apps, but it must publish a navigation
 * notification (that is how the foreground service stays alive), and a
 * NotificationListenerService can read it. So the clone is: read the cue the
 * user is being told, and show the same cue.
 *
 * Everything here is heuristic on purpose: the strings come from Maps, not from
 * us, and they change between versions. Anything unrecognised degrades to
 * "no turn" while the distance and street name still pass through, so a parser
 * miss shows a straight-ahead cue rather than a wrong arrow.
 */
object MapsNoticeParser {

    /**
     * One step of guidance as read off the notification.
     *
     * [turn] is [TurnType.NONE] when the text says "continue" or could not be
     * recognised; [distanceM] is null when no distance was found.
     */
    data class Cue(
        val turn: TurnType,
        val distanceM: Int?,
        val streetName: String,
        /** Arrival time in epoch seconds, when the text carried a remaining time. */
        val etaEpochSeconds: Long?,
        /** The text the cue came from, kept for the activity log. */
        val source: String,
    ) {
        /** True when there is something worth drawing. */
        val isUseful: Boolean
            get() = turn != TurnType.NONE || streetName.isNotEmpty() || distanceM != null
    }

    private val DISTANCE = Regex(
        """(\d+(?:[.,]\d+)?)\s*(km|m|mi|ft)\b""",
        RegexOption.IGNORE_CASE,
    )

    private val MINUTES = Regex("""(\d+)\s*(?:min|minute|phút)""", RegexOption.IGNORE_CASE)

    /**
     * Parses the notification's text fields. [title] is normally the turn line
     * ("Turn right onto Oak Ave"), [text] the distance ("In 200 m").
     */
    fun parse(title: String, text: String, nowEpochSeconds: Long): Cue? {
        val combined = listOf(title, text).filter { it.isNotBlank() }.joinToString(" · ")
        if (combined.isBlank()) return null

        val turn = classify(title, text)
        // The distance can live in either field ("In 200 m", "200 m · 4 min").
        val distance = DISTANCE.find(text)?.groupValues
            ?.let { toMeters(it[1], it[2]) }
            ?: DISTANCE.find(title)?.groupValues?.let { toMeters(it[1], it[2]) }
        val eta = MINUTES.find(text)?.groupValues?.get(1)?.toLongOrNull()
            ?.let { nowEpochSeconds + it * 60 }

        return Cue(
            turn = turn,
            distanceM = distance,
            streetName = streetName(title),
            etaEpochSeconds = eta,
            source = combined,
        )
    }

    /**
     * Maps' instruction verb -> wire turn. Ordered longest-first: "sharp left"
     * must not be read as "left", and "keep left" is a slight left.
     */
    private val TURN_PATTERNS: List<Pair<Regex, TurnType>> = listOf(
        Regex("""\b(arrive|arriv(?:ing|ed)|destination|you have reached)\b""", RegexOption.IGNORE_CASE)
            to TurnType.ARRIVE,
        Regex("""\b(u-?turn|make a u)\b""", RegexOption.IGNORE_CASE) to TurnType.UTURN,
        Regex("""\b(roundabout|rotary|take the \w+ exit|exit the roundabout)\b""", RegexOption.IGNORE_CASE)
            to TurnType.ROUNDABOUT,
        Regex("""\bsharp left\b""", RegexOption.IGNORE_CASE) to TurnType.SHARP_LEFT,
        Regex("""\bsharp right\b""", RegexOption.IGNORE_CASE) to TurnType.SHARP_RIGHT,
        Regex("""\b(slight left|keep left|bear left|stay left)\b""", RegexOption.IGNORE_CASE)
            to TurnType.SLIGHT_LEFT,
        Regex("""\b(slight right|keep right|bear right|stay right)\b""", RegexOption.IGNORE_CASE)
            to TurnType.SLIGHT_RIGHT,
        Regex("""\b(turn left|left onto|left at|take a left)\b""", RegexOption.IGNORE_CASE)
            to TurnType.LEFT,
        Regex("""\b(turn right|right onto|right at|take a right)\b""", RegexOption.IGNORE_CASE)
            to TurnType.RIGHT,
    )

    private fun classify(title: String, text: String): TurnType {
        for (source in listOf(title, text)) {
            if (source.isBlank()) continue
            for ((pattern, turn) in TURN_PATTERNS) {
                if (pattern.containsMatchIn(source)) return turn
            }
        }
        return TurnType.NONE
    }

    /** "Turn right onto Oak Ave" -> "Oak Ave"; empty when there is no name. */
    fun streetName(title: String): String {
        val marker = Regex("""\b(?:onto|toward|towards|on)\s+(.+)$""", RegexOption.IGNORE_CASE)
            .find(title) ?: return ""
        var name = marker.groupValues[1]
        // Some locales append the distance to the same line.
        name = name.substringBefore(" · ")
        name = DISTANCE.find(name)?.let { name.substring(0, it.range.first) } ?: name
        return name.trim().trim(',', '.', ';', '·')
    }

    private fun toMeters(number: String, unit: String): Int {
        val value = number.replace(',', '.').toDoubleOrNull() ?: return 0
        val meters = when (unit.lowercase()) {
            "km" -> value * 1000
            "mi" -> value * 1609.344
            "ft" -> value * 0.3048
            else -> value
        }
        return meters.toInt().coerceAtLeast(0)
    }
}

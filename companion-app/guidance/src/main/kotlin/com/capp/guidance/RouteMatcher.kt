package com.capp.guidance

import com.capp.protocol.LatLon
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.sqrt

/** A raw position fix from the phone's location provider. */
data class Fix(
    val lat: Double,
    val lon: Double,
    /** GNSS course over ground, degrees clockwise from north, or null. */
    val bearingDeg: Double?,
    val speedMps: Double,
    val timeMs: Long,
)

/** A manoeuvre along the route, with its distance from the route start. */
data class Maneuver(val distanceFromStartM: Double)

/**
 * What the guidance layer should send to the watch.
 *
 * [lat]/[lon] and [headingDeg] are what go on the wire: snapped to the route
 * while on it, raw while off it. Snapping stops the puck sitting beside the
 * road and stops turn distances jittering with GPS noise.
 */
data class MatchResult(
    val lat: Double,
    val lon: Double,
    val headingDeg: Double,
    val snapped: Boolean,
    val offRoute: Boolean,
    /** Metres along the route to the next manoeuvre, or null when there is none. */
    val distanceToNextManeuverM: Double?,
    /** Metres along the route from the snapped position to the route end. */
    val remainingRouteM: Double,
) {
    val flags: Int
        get() = if (offRoute) FLAG_OFFROUTE else 0

    companion object {
        const val FLAG_OFFROUTE = 0x01
    }
}

/**
 * Projects fixes onto a route and decides whether the user is on it.
 *
 * Mirrors the firmware's route_progress.c: a windowed search around the last
 * match, falling back to a full scan when the nearest point is far away.
 */
class RouteMatcher(
    private val route: List<LatLon>,
    private val maneuvers: List<Maneuver> = emptyList(),
    private val offRouteM: Double = 30.0,
    private val offRouteDwellMs: Long = 5_000,
) {
    init {
        require(route.size >= 2) { "route needs at least 2 points" }
    }

    private data class Projection(
        val seg: Int,
        val t: Double,
        val crossM: Double,
        val snapped: LatLon,
        val bearingDeg: Double,
    )

    // Cumulative distance to the start of each route point, in metres.
    private val cumulativeM: DoubleArray = DoubleArray(route.size).also { cum ->
        for (i in 1 until route.size) {
            cum[i] = cum[i - 1] + distM(route[i - 1], route[i])
        }
    }

    private var lastSeg = 0
    private var offRouteSinceMs: Long? = null
    private var lastResult: MatchResult? = null

    val routeLengthM: Double get() = cumulativeM.last()

    fun update(fix: Fix): MatchResult {
        val p = project(fix.lat, fix.lon)
        val offNow = p.crossM > offRouteM

        // Off-route needs dwell, so a single bad fix does not flip the UI.
        if (offNow) {
            if (offRouteSinceMs == null) offRouteSinceMs = fix.timeMs
        } else {
            offRouteSinceMs = null
        }
        val dwell = offRouteSinceMs?.let { fix.timeMs - it } ?: 0L
        val offRoute = offNow && dwell >= offRouteDwellMs

        if (!offRoute) {
            lastSeg = p.seg
        }

        val snappedPos = if (offRoute) LatLon(fix.lat, fix.lon) else p.snapped
        val heading = if (offRoute) {
            // Raw GNSS course is only meaningful while moving.
            if (fix.speedMps > 2.0 && fix.bearingDeg != null) fix.bearingDeg else p.bearingDeg
        } else {
            // Snapped: the road's bearing, which removes course noise entirely.
            p.bearingDeg
        }

        val alongM = cumulativeM[p.seg] + p.t * distM(route[p.seg], route[p.seg + 1])
        val remaining = (routeLengthM - alongM).coerceAtLeast(0.0)
        val next = maneuvers
            .filter { it.distanceFromStartM > alongM + 1.0 }
            .minByOrNull { it.distanceFromStartM }
            ?.let { it.distanceFromStartM - alongM }

        return MatchResult(
            lat = snappedPos.lat,
            lon = snappedPos.lon,
            headingDeg = normalizeDeg(heading),
            snapped = !offRoute,
            offRoute = offRoute,
            distanceToNextManeuverM = next,
            remainingRouteM = remaining,
        ).also { lastResult = it }
    }

    private fun project(lat: Double, lon: Double): Projection {
        var best: Projection? = null
        val lo = (lastSeg - BACK).coerceAtLeast(0)
        val hi = min(lastSeg + AHEAD, route.size - 2)
        best = scan(lo, hi, lat, lon)

        if (best == null || best.crossM > JUMP_M) {
            val full = scan(0, route.size - 2, lat, lon)
            if (full != null && (best == null || full.crossM < best.crossM)) best = full
        }
        return best!!
    }

    private fun scan(from: Int, to: Int, lat: Double, lon: Double): Projection? {
        var best: Projection? = null
        for (i in from..to) {
            val a = route[i]
            val b = route[i + 1]
            // Local equirectangular plane, as in formats.py.
            val kx = M_PER_DEG_LON * cos(Math.toRadians((a.lat + b.lat) / 2))
            val ky = M_PER_DEG_LAT
            val ax = a.lon * kx; val ay = a.lat * ky
            val bx = b.lon * kx; val by = b.lat * ky
            val px = lon * kx;   val py = lat * ky
            val dx = bx - ax;    val dy = by - ay
            val len2 = dx * dx + dy * dy
            val t = if (len2 == 0.0) 0.0 else (((px - ax) * dx + (py - ay) * dy) / len2).coerceIn(0.0, 1.0)
            val cx = ax + t * dx
            val cy = ay + t * dy
            val cross = hypot(px - cx, py - cy)
            if (best == null || cross < best.crossM) {
                val snappedLat = a.lat + (b.lat - a.lat) * t
                val snappedLon = a.lon + (b.lon - a.lon) * t
                // Bearing of this segment, 0 = north.
                val segBearing = normalizeDeg(
                    Math.toDegrees(atan2((b.lon - a.lon) * cos(Math.toRadians(a.lat)), b.lat - a.lat))
                )
                best = Projection(i, t, cross, LatLon(snappedLat, snappedLon), segBearing)
            }
        }
        return best
    }

    companion object {
        private const val BACK = 2
        private const val AHEAD = 64
        private const val JUMP_M = 50.0
        private const val M_PER_DEG_LAT = 110_540.0
        private const val M_PER_DEG_LON = 111_320.0

        fun distM(a: LatLon, b: LatLon): Double {
            val kx = M_PER_DEG_LON * cos(Math.toRadians((a.lat + b.lat) / 2))
            val dx = (b.lon - a.lon) * kx
            val dy = (b.lat - a.lat) * M_PER_DEG_LAT
            return sqrt(dx * dx + dy * dy)
        }

        fun normalizeDeg(deg: Double): Double = ((deg % 360.0) + 360.0) % 360.0
    }
}

/** Small helper kept for callers that want the shorter signed angle. */
fun signedAngleDeg(fromDeg: Double, toDeg: Double): Double {
    var d = (toDeg - fromDeg + 180.0) % 360.0
    if (d < 0) d += 360.0
    return d - 180.0
}


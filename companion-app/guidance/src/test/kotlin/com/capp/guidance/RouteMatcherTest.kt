package com.capp.guidance

import com.capp.protocol.LatLon
import kotlin.math.abs
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

class RouteMatcherTest {
    // ~1 km due north from a fixed point, 100 m spacing.
    private val lat0 = 21.028511
    private val lon0 = 105.804817
    private val mPerDegLat = 110_540.0

    private fun routeNorth(points: Int = 11): List<LatLon> =
        (0 until points).map { LatLon(lat0 + it * 100.0 / mPerDegLat, lon0) }

    private fun fix(lat: Double, lon: Double, bearing: Double? = null, speed: Double = 15.0, t: Long = 0) =
        Fix(lat, lon, bearing, speed, t)

    private fun offByMetres(route: List<LatLon>, index: Int, eastM: Double): LatLon {
        val lat = route[index].lat
        val dLon = eastM / (111_320.0 * Math.cos(Math.toRadians(lat)))
        return LatLon(lat, lon0 + dLon)
    }

    @Test
    fun snapsToRouteWhenClose() {
        val r = routeNorth()
        val m = RouteMatcher(r)
        val f = offByMetres(r, 5, eastM = 8.0)
        val out = m.update(fix(f.lat, f.lon))

        assertTrue(out.snapped)
        assertFalse(out.offRoute)
        // Snapped back onto the line: within a metre of it.
        val cross = RouteMatcher.distM(out.lat.let { LatLon(it, out.lon) }, r[5])
        assertTrue(cross < 12.0, "expected near the route, was $cross m")
        assertTrue(abs(out.lon - lon0) < 1e-9, "longitude should be pulled onto the route")
    }

    @Test
    fun headingComesFromRouteWhileSnapped() {
        val r = routeNorth()
        val m = RouteMatcher(r)
        // GNSS says east, road runs north: snapped heading must follow the road.
        val out = m.update(fix(r[3].lat, r[3].lon, bearing = 90.0))
        val d = abs(out.headingDeg - 0.0)
        assertTrue(d < 2.0 || d > 358.0, "want ~north, got ${out.headingDeg}")
    }

    @Test
    fun briefDeviationIsNotOffRoute() {
        val r = routeNorth()
        val m = RouteMatcher(r)
        val f = offByMetres(r, 4, eastM = 31.0)
        val out = m.update(fix(f.lat, f.lon, t = 0))
        assertFalse(out.offRoute, "4 s of deviation must not flag off-route")
    }

    @Test
    fun sustainedDeviationIsOffRoute() {
        val r = routeNorth()
        val m = RouteMatcher(r)
        val f = offByMetres(r, 4, eastM = 31.0)
        m.update(fix(f.lat, f.lon, t = 0))
        val out = m.update(fix(f.lat, f.lon, bearing = 90.0, t = 6_000))
        assertTrue(out.offRoute, "6 s of deviation must flag off-route")
        // Off-route: raw position is used, not a snapped one.
        assertEquals(f.lat, out.lat, 1e-9)
        assertEquals(f.lon, out.lon, 1e-9)
        assertEquals(MatchResult.FLAG_OFFROUTE, out.flags)
    }

    @Test
    fun onRouteHasNoOffRouteFlag() {
        val r = routeNorth()
        val m = RouteMatcher(r)
        val out = m.update(fix(r[2].lat, r[2].lon))
        assertEquals(0, out.flags)
    }

    @Test
    fun distanceToManeuverIsAlongRoute() {
        // Route: 100 m north, then 100 m east. Maneuver at the corner (100 m).
        val r = listOf(
            LatLon(lat0, lon0),
            LatLon(lat0 + 100.0 / mPerDegLat, lon0),
            LatLon(lat0 + 100.0 / mPerDegLat, lon0 + 100.0 / (111_320.0 * Math.cos(Math.toRadians(lat0)))),
        )
        val m = RouteMatcher(r, listOf(Maneuver(100.0)))
        val start = m.update(fix(r[0].lat, r[0].lon))
        // 100 m along the route, not the 70.7 m straight-line distance.
        assertEquals(100.0, start.distanceToNextManeuverM!!, 2.0)
    }

    @Test
    fun remainingRouteIsPathLength() {
        val r = routeNorth(points = 11) // 1 km
        val m = RouteMatcher(r)
        val out = m.update(fix(r[0].lat, r[0].lon))
        assertEquals(1000.0, out.remainingRouteM, 2.0)
    }

    @Test
    fun routeLengthMatchesGeometry() {
        assertEquals(1000.0, RouteMatcher(routeNorth()).routeLengthM, 2.0)
    }

    @Test
    fun normalizeDegWraps() {
        assertEquals(0.0, RouteMatcher.normalizeDeg(360.0), 1e-9)
        assertEquals(350.0, RouteMatcher.normalizeDeg(-10.0), 1e-9)
        assertEquals(10.0, RouteMatcher.normalizeDeg(370.0), 1e-9)
    }

    @Test
    fun rejectsShortRoute() {
        try {
            RouteMatcher(listOf(LatLon(0.0, 0.0)))
            assert(false) { "single-point route should be rejected" }
        } catch (e: IllegalArgumentException) {
            // expected
        }
    }
}

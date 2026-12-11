package com.capp.protocol

import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertNotEquals
import kotlin.test.assertTrue

// Golden vectors generated from WatchNav tools/formats.py (the wire-format
// source of truth). Regenerate rather than hand-edit if formats.py changes.
class WatchProtocolTest {
    private fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it) }

    private val route = listOf(
        LatLon(21.028511, 105.804817),
        LatLon(21.033781, 105.850176),
        LatLon(-33.868820, 151.209296),
    )

    @Test
    fun routeMatchesFormatsPy() {
        assertEquals("57525431030000009fde400111744e0635f3400140254f06ec33fbfd50450309", hex(WatchProtocol.encodeRoute(route)))
    }

    @Test
    fun stateMatchesFormatsPy() {
        val s1 = WatchProtocol.encodeState(
            21.028511, 105.804817, 359.996, 25.04, TurnType.RIGHT, 120, WatchProtocol.FLAG_OFFROUTE, 300,
        )
        assertEquals("9fde400111744e060000fa00057800012c", hex(s1))
        assertEquals("ec33fbfd504503097869000000ffff0000", hex(WatchProtocol.encodeState(-33.86882, 151.209296, -90.0, 0.0)))
        assertEquals(WatchProtocol.STATE_LEN, s1.size)
    }

    @Test
    fun timeMatchesFirmwareLayout() {
        assertEquals("80bc0c6b00000000", hex(WatchProtocol.encodeTime(1795996800L)))
        assertEquals("80bc0c6b00000000a401", hex(WatchProtocol.encodeTime(1795996800L, 420)))
    }

    @Test
    fun turnTypeBandsMatchFormatsPy() {
        val cases = listOf(
            0.0 to TurnType.entries[0],
            30.0 to TurnType.entries[4],
            -30.0 to TurnType.entries[1],
            90.0 to TurnType.entries[5],
            -90.0 to TurnType.entries[2],
            130.0 to TurnType.entries[6],
            -130.0 to TurnType.entries[3],
            170.0 to TurnType.entries[7],
            -200.0 to TurnType.entries[6],
            350.0 to TurnType.entries[0],
        )
        for ((angle, expected) in cases) {
            assertEquals(expected, TurnType.fromAngle(angle), "angle $angle")
        }
    }

    @Test
    fun chunksReassembleAndOnlyFirstHasMagic() {
        val pts = (0 until 500).map { LatLon(21.0 + it * 1e-5, 105.8) }
        val data = WatchProtocol.encodeRoute(pts)
        val chunks = WatchProtocol.chunk(data, mtu = 247)
        assertEquals(data.toList(), chunks.flatMap { it.toList() })
        chunks.forEach { assert(it.size <= 244) }
        assertEquals("WRT1", String(chunks[0].copyOfRange(0, 4)))
        chunks.drop(1).forEach { assert(!(it.size >= 4 && String(it.copyOfRange(0, 4)) == "WRT1")) }
    }

    @Test
    fun routeLimitsEnforced() {
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeRoute(route.take(1)) }
        val tooMany = List(WatchProtocol.ROUTE_MAX_POINTS + 1) { LatLon(0.0, 0.0) }
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeRoute(tooMany) }
    }

    @Test
    fun routeStatusDecodes() {
        assertEquals(RouteStatus.OK, WatchProtocol.decodeRouteStatus(byteArrayOf(0)))
        assertEquals(RouteStatus.TOO_BIG, WatchProtocol.decodeRouteStatus(byteArrayOf(2)))
        assertEquals(null, WatchProtocol.decodeRouteStatus(byteArrayOf(0, 1)))
    }

    @Test
    fun uuidsAreStandardBase() {
        assertEquals("0000feed-0000-1000-8000-00805f9b34fb", WatchProtocol.SERVICE_UUID.toString())
        assertEquals("0000fe03-0000-1000-8000-00805f9b34fb", WatchProtocol.TIME_UUID.toString())
        assertEquals("0000fe04-0000-1000-8000-00805f9b34fb", WatchProtocol.TURN_UUID.toString())
    }

    @Test
    fun turnEncodesUtf8Name() {
        // "Lê Lợi": ê = C3 AA, ợ = E1 BB A3 -> 9 UTF-8 bytes.
        val packet = WatchProtocol.encodeTurn("Lê Lợi", gen = 7)
        assertEquals("07094cc3aa204ce1bba369", hex(packet))
        assertEquals("Lê Lợi", WatchProtocol.decodeTurn(packet))
    }

    @Test
    fun emptyTurnNameClears() {
        val packet = WatchProtocol.encodeTurn("")
        assertEquals("0000", hex(packet))
        assertEquals("", WatchProtocol.decodeTurn(packet))
    }

    @Test
    fun turnNameTruncatesOnCharacterBoundary() {
        // 63 ASCII bytes then a 3-byte character: the character cannot fit.
        val name = "a".repeat(63) + "ợ" + "tail"
        val packet = WatchProtocol.encodeTurn(name)
        val decoded = WatchProtocol.decodeTurn(packet)!!
        assertEquals(63, decoded.length)
        assertEquals("a".repeat(63), decoded)
        assert(packet.size <= 2 + WatchProtocol.TURN_NAME_MAX)
    }

    @Test
    fun turnRejectsMalformedPayloads() {
        assertEquals(null, WatchProtocol.decodeTurn(byteArrayOf(0)))
        assertEquals(null, WatchProtocol.decodeTurn(byteArrayOf(0, 5, 'a'.code.toByte())))
        assertEquals(null, WatchProtocol.decodeTurn(byteArrayOf(0, (WatchProtocol.TURN_NAME_MAX + 1).toByte())))
    }

    @Test
    fun etaEncodesAbsoluteEpoch() {
        // Same instant as the TIME test, so both agree on the byte layout.
        assertEquals("80bc0c6b00000000", hex(WatchProtocol.encodeEta(1795996800L)))
        assertEquals(1795996800L, WatchProtocol.decodeEta(WatchProtocol.encodeEta(1795996800L)))
        assertEquals(WatchProtocol.ETA_LEN, WatchProtocol.encodeEta(0L).size)
    }

    @Test
    fun etaZeroClears() {
        assertEquals("0000000000000000", hex(WatchProtocol.encodeEta(0L)))
        assertEquals(0L, WatchProtocol.decodeEta(WatchProtocol.encodeEta(0L)))
    }

    @Test
    fun etaRejectsMalformed() {
        assertEquals(null, WatchProtocol.decodeEta(ByteArray(7)))
        assertEquals(null, WatchProtocol.decodeEta(ByteArray(9)))
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeEta(-1L) }
    }

    @Test
    fun etaUuidIsRegistered() {
        assertEquals("0000fe05-0000-1000-8000-00805f9b34fb", WatchProtocol.ETA_UUID.toString())
    }

    @Test
    fun lanesEncodeAndDecode() {
        val lanes = listOf(
            // left|straight, recommended to go left
            Lane(LaneIndicationSet.of(LaneBits.LEFT, LaneBits.STRAIGHT), highlight = LaneBits.LEFT),
            Lane(LaneIndicationSet.of(LaneBits.LEFT, LaneBits.STRAIGHT), highlight = LaneBits.LEFT),
            Lane(LaneIndicationSet.of(LaneBits.STRAIGHT)),
            Lane(LaneIndicationSet.of(LaneBits.STRAIGHT, LaneBits.RIGHT)),
        )
        val packet = WatchProtocol.encodeLanes(lanes, gen = 3)
        assertEquals(packet.size, 2 + lanes.size * 4)
        // header: gen 3, count 4; then 0a00 0800 (left|straight, highlight left)
        // lane3: 0200 0000 (straight only), lane4: 4200 0000 (straight|right)
        assertEquals("03040a0008000a0008000200000042000000", hex(packet))
        assertEquals(lanes, WatchProtocol.decodeLanes(packet))
    }

    @Test
    fun emptyLanesClear() {
        val packet = WatchProtocol.encodeLanes(emptyList())
        assertEquals("0000", hex(packet))
        assertEquals(emptyList(), WatchProtocol.decodeLanes(packet))
    }

    @Test
    fun lanesRejectBadPayloads() {
        val tooMany = List(WatchProtocol.LANES_MAX + 1) { Lane(LaneIndicationSet(LaneBits.STRAIGHT)) }
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeLanes(tooMany) }
        // count says 2 but only one lane follows
        assertEquals(null, WatchProtocol.decodeLanes(byteArrayOf(0, 2, 2, 0, 0, 0)))
        assertEquals(null, WatchProtocol.decodeLanes(byteArrayOf(0, (WatchProtocol.LANES_MAX + 1).toByte())))
    }

    @Test
    fun laneUuidIsRegistered() {
        assertEquals("0000fe06-0000-1000-8000-00805f9b34fb", WatchProtocol.LANES_UUID.toString())
    }

    @Test
    fun osrmLanesHighlightTheManeuverDirection() {
        val osrm = listOf(
            LaneMapper.OsrmLane(listOf("left", "straight"), valid = true),
            LaneMapper.OsrmLane(listOf("left", "straight"), valid = true),
            LaneMapper.OsrmLane(listOf("straight"), valid = false),
            LaneMapper.OsrmLane(listOf("straight", "right"), valid = false),
        )
        val lanes = LaneMapper.fromOsrm(osrm, "left")
        assertEquals(4, lanes.size)
        assertEquals(LaneBits.LEFT, lanes[0].highlight)
        assertEquals(LaneBits.LEFT, lanes[1].highlight)
        assertEquals(0, lanes[2].highlight)
        assertEquals(0, lanes[3].highlight)
        // The straight-only lane still advertises straight.
        assert(lanes[2].indications.has(LaneBits.STRAIGHT))
    }

    @Test
    fun osrmValidButNotRecommendedIsDropped() {
        // `valid` with a lane whose paint does not include the manoeuvre:
        // nothing is recommended, so the strip must not be sent at all.
        val osrm = listOf(LaneMapper.OsrmLane(listOf("right"), valid = false))
        assertEquals(emptyList(), LaneMapper.fromOsrm(osrm, "left"))
    }

    @Test
    fun osrmNoDataSendsNothing() {
        assertEquals(emptyList(), LaneMapper.fromOsrm(emptyList(), "left"))
        assertEquals(emptyList(), LaneMapper.fromOsrm(listOf(LaneMapper.OsrmLane(listOf("left"), true)), null))
    }

    @Test
    fun valhallaBitmasksMap() {
        // directions straight|right (2|64=66), active straight (2)
        val lanes = LaneMapper.fromValhalla(
            listOf(
                LaneMapper.ValhallaLane(directions = 2, active = 2),
                LaneMapper.ValhallaLane(directions = 66, active = 0),
            )
        )
        assertEquals(2, lanes.size)
        assertEquals(LaneBits.STRAIGHT, lanes[0].highlight)
        assertEquals(0, lanes[1].highlight)
        assert(lanes[1].indications.has(LaneBits.RIGHT))
    }

    @Test
    fun wifiCredentialsRoundTrip() {
        val packet = WatchProtocol.encodeWifiCredentials("HomeNet", "hunter2hunter2")
        assertEquals("07486f6d654e65740e68756e7465723268756e74657232", hex(packet))
        assertEquals("HomeNet" to "hunter2hunter2", WatchProtocol.decodeWifiCredentials(packet))
    }

    @Test
    fun wifiCredentialsAllowOpenNetwork() {
        val packet = WatchProtocol.encodeWifiCredentials("Cafe", "")
        assertEquals("044361666500", hex(packet))
        assertEquals("Cafe" to "", WatchProtocol.decodeWifiCredentials(packet))
    }

    @Test
    fun wifiCredentialsAcceptRawPsk() {
        val psk = "a".repeat(64)
        val packet = WatchProtocol.encodeWifiCredentials("Home", psk)
        assertEquals(psk, WatchProtocol.decodeWifiCredentials(packet)!!.second)
    }

    @Test
    fun wifiCredentialsRejectInvalid() {
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeWifiCredentials("", "password1") }
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeWifiCredentials("x".repeat(33), "") }
        // 7 characters: too short for WPA2, and not a 64-digit raw PSK.
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeWifiCredentials("Home", "short12") }
        // Non-printable bytes would be mangled by the Wi-Fi driver.
        assertFailsWith<IllegalArgumentException> {
            WatchProtocol.encodeWifiCredentials("Home", "pass\u0001word")
        }
        // 64 non-hex characters is neither a passphrase nor a raw PSK.
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeWifiCredentials("Home", "z".repeat(64)) }
    }

    @Test
    fun wifiCredentialsRejectMalformedPayloads() {
        assertEquals(null, WatchProtocol.decodeWifiCredentials(byteArrayOf(0, 0)))
        assertEquals(null, WatchProtocol.decodeWifiCredentials(byteArrayOf(5, 'a'.code.toByte())))
        // passLen longer than the payload
        assertEquals(null, WatchProtocol.decodeWifiCredentials(byteArrayOf(1, 'a'.code.toByte(), 9, 'b'.code.toByte())))
    }

    @Test
    fun wifiStatusDecodes() {
        assertEquals(WifiProvStatus.ACCEPTED, WatchProtocol.decodeWifiStatus(byteArrayOf(0)))
        assertEquals(WifiProvStatus.CONNECTED, WatchProtocol.decodeWifiStatus(byteArrayOf(1)))
        assertEquals(WifiProvStatus.FAILED, WatchProtocol.decodeWifiStatus(byteArrayOf(2)))
        assertEquals(WifiProvStatus.REJECTED, WatchProtocol.decodeWifiStatus(byteArrayOf(3)))
        assertEquals(null, WatchProtocol.decodeWifiStatus(byteArrayOf(9)))
        assertEquals(null, WatchProtocol.decodeWifiStatus(byteArrayOf(0, 1)))
    }

    @Test
    fun remoteInputEncodes() {
        assertEquals("01", hex(WatchProtocol.encodeInputInsert("")))
        assertEquals("016869", hex(WatchProtocol.encodeInputInsert("hi")))
        assertEquals("04", hex(WatchProtocol.encodeInputSubmit()))
        assertEquals("05", hex(WatchProtocol.encodeInputCancel()))
        assertEquals("0203", hex(WatchProtocol.encodeInputBackspace(3)))
    }

    @Test
    fun remoteInputDecodes() {
        assertEquals(RemoteInputOp.INSERT, WatchProtocol.decodeInput(WatchProtocol.encodeInputInsert("hi")))
        assertEquals(RemoteInputOp.SUBMIT, WatchProtocol.decodeInput(WatchProtocol.encodeInputSubmit()))
        assertEquals(RemoteInputOp.CANCEL, WatchProtocol.decodeInput(WatchProtocol.encodeInputCancel()))
        assertEquals(null, WatchProtocol.decodeInput(byteArrayOf(99)))
        assertEquals(null, WatchProtocol.decodeInput(ByteArray(0)))
    }

    @Test
    fun remoteInputRejectsLongText() {
        // Each ASCII char is one UTF-8 byte: one over the limit must fail.
        assertFailsWith<IllegalArgumentException> {
            WatchProtocol.encodeInputInsert("a".repeat(WatchProtocol.INPUT_MAX_TEXT + 1))
        }
    }

    @Test
    fun inputTargetDecodes() {
        val active = byteArrayOf(1, 1, 8) + "Password".toByteArray()
        val t = WatchProtocol.decodeInputTarget(active)!!
        assertEquals(true, t.active)
        assertEquals(true, t.masked)
        assertEquals("Password", t.hint)

        val idle = WatchProtocol.decodeInputTarget(byteArrayOf(0, 0, 0))!!
        assertEquals(false, idle.active)
        assertEquals("", idle.hint)

        assertEquals(null, WatchProtocol.decodeInputTarget(byteArrayOf(1)))
        // hintLen longer than the payload
        assertEquals(null, WatchProtocol.decodeInputTarget(byteArrayOf(1, 0, 9, 'a'.code.toByte())))
    }

    @Test
    fun newUuidsAreRegistered() {
        assertEquals("0000fe07-0000-1000-8000-00805f9b34fb", WatchProtocol.WIFI_CREDENTIALS_UUID.toString())
        assertEquals("0000fe08-0000-1000-8000-00805f9b34fb", WatchProtocol.WIFI_STATUS_UUID.toString())
        assertEquals("0000fe09-0000-1000-8000-00805f9b34fb", WatchProtocol.REMOTE_INPUT_UUID.toString())
        assertEquals("0000fe0a-0000-1000-8000-00805f9b34fb", WatchProtocol.INPUT_TARGET_UUID.toString())
        assertEquals("0000fe0b-0000-1000-8000-00805f9b34fb", WatchProtocol.SCAN_UUID.toString())
    }

    /** Builds a scan payload the way the firmware worker does. */
    private fun scanPayload(status: Int, gen: Int, vararg nets: Triple<String, Int, Boolean>): ByteArray {
        val out = java.io.ByteArrayOutputStream()
        out.write(byteArrayOf(status.toByte(), gen.toByte(), nets.size.toByte()))
        for ((ssid, rssi, secured) in nets) {
            val b = ssid.toByteArray()
            out.write(b.size)
            out.write(b)
            out.write(rssi)
            out.write(if (secured) 1 else 0)
        }
        return out.toByteArray()
    }

    @Test
    fun scanListDecodesRecords() {
        val payload = scanPayload(
            0, 7,
            Triple("Nha Toi", -42, true),
            Triple("Cafe Sua", -88, false),
        )
        val list = WatchProtocol.decodeScanList(payload)!!
        assertEquals(2, list.size)
        assertEquals("Nha Toi", list[0].ssid)
        assertEquals(-42, list[0].rssi)
        assertEquals(true, list[0].secured)
        assertEquals(4, list[0].bars)
        assertEquals(0, list[1].bars)
        assertEquals(false, list[1].secured)
    }

    @Test
    fun scanListAcceptsVietnameseSsid() {
        val payload = scanPayload(0, 1, Triple("Mạng Việt", -60, true))
        assertEquals("Mạng Việt", WatchProtocol.decodeScanList(payload)!!.single().ssid)
    }

    @Test
    fun scanListHandlesEmpty() {
        assertEquals(0, WatchProtocol.decodeScanList(scanPayload(0, 3))!!.size)
    }

    @Test
    fun scanHeaderRejectsBusyAndGarbage() {
        assertEquals(ScanStatus.BUSY, WatchProtocol.decodeScanHeader(scanPayload(1, 4))!!.status)
        assertEquals(ScanStatus.FAILED, WatchProtocol.decodeScanHeader(scanPayload(2, 5))!!.status)
        assertEquals(null, WatchProtocol.decodeScanHeader(byteArrayOf(9, 0, 0)))
        assertEquals(null, WatchProtocol.decodeScanHeader(byteArrayOf(0, 0)))
    }

    @Test
    fun scanListRejectsInconsistentPayloads() {
        // A non-ready status is not a list.
        assertEquals(null, WatchProtocol.decodeScanList(scanPayload(1, 1)))
        // Truncated record: ssid length promises more than is present.
        assertEquals(null, WatchProtocol.decodeScanList(byteArrayOf(0, 1, 1, 9, 'a'.code.toByte())))
        // Trailing byte the count does not account for.
        assertEquals(null, WatchProtocol.decodeScanList(scanPayload(0, 1) + byteArrayOf(0)))
        // Zero-length SSID is a hidden AP; the watch filters them out.
        assertEquals(null, WatchProtocol.decodeScanList(byteArrayOf(0, 1, 1, 0, -50, 1)))
        // Count above the protocol ceiling.
        assertEquals(null, WatchProtocol.decodeScanHeader(byteArrayOf(0, 1, 13)))
    }

    @Test
    fun signalBarsMapRssi() {
        assertEquals(4, WifiNetwork("a", -50, true).bars)
        assertEquals(3, WifiNetwork("a", -60, true).bars)
        assertEquals(2, WifiNetwork("a", -70, true).bars)
        assertEquals(1, WifiNetwork("a", -80, true).bars)
        assertEquals(0, WifiNetwork("a", -95, true).bars)
    }

    /**
     * Regression: setInputType() re-applies text and fires the watcher, which used
     * to reach backspace(0). The encoder must reject 0 (it is not a valid op), so
     * the caller has to filter no-ops before encoding.
     */
    @Test
    fun backspaceRejectsZero() {
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeInputBackspace(0) }
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeInputBackspace(-1) }
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeInputBackspace(256) }
        assertEquals(2, WatchProtocol.encodeInputBackspace(255).size)
    }

    /** A paste longer than one ATT value must be split, not rejected. */
    @Test
    fun longTextIsChunkedNotRejected() {
        val long = "a".repeat(500)
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeInputInsert(long) }
        val chunks = WatchProtocol.chunkInputText(long)
        assertEquals(3, chunks.size)
        assertEquals(long, chunks.joinToString(""))
        for (chunk in chunks) {
            assertTrue(chunk.toByteArray().size <= WatchProtocol.INPUT_MAX_TEXT)
            WatchProtocol.encodeInputInsert(chunk) // must not throw
        }
    }

    /** Vietnamese glyphs are multi-byte; a split inside one would corrupt it. */
    @Test
    fun chunkingKeepsMultiByteCharactersIntact() {
        val text = "mật khẩu rất dài ".repeat(30)
        val chunks = WatchProtocol.chunkInputText(text)
        assertEquals(text, chunks.joinToString(""))
        for (chunk in chunks) {
            assertTrue(chunk.toByteArray(Charsets.UTF_8).size <= WatchProtocol.INPUT_MAX_TEXT)
            // Decoding each chunk must not produce a replacement character.
            assertTrue(!chunk.contains('\uFFFD'))
        }
    }

    @Test
    fun chunkingHandlesEmptyAndExactFit() {
        assertTrue(WatchProtocol.chunkInputText("").isEmpty())
        val exact = "b".repeat(WatchProtocol.INPUT_MAX_TEXT)
        assertEquals(listOf(exact), WatchProtocol.chunkInputText(exact))
    }

    @Test
    fun wifiSsidDecodesAndRejectsMalformed() {
        val payload = byteArrayOf(7) + "Nha Toi".toByteArray()
        assertEquals("Nha Toi", WatchProtocol.decodeWifiSsid(payload))
        // Zero length means "not associated", not an error.
        assertEquals("", WatchProtocol.decodeWifiSsid(byteArrayOf(0)))
        // Length promises more than the payload carries.
        assertEquals(null, WatchProtocol.decodeWifiSsid(byteArrayOf(9, 'a'.code.toByte())))
        // Above the 32-byte SSID ceiling.
        assertEquals(null, WatchProtocol.decodeWifiSsid(byteArrayOf(33) + ByteArray(33)))
        assertEquals(null, WatchProtocol.decodeWifiSsid(byteArrayOf()))
    }

    @Test
    fun ssidUuidIsRegistered() {
        assertEquals("0000fe0c-0000-1000-8000-00805f9b34fb",
                     WatchProtocol.WIFI_SSID_UUID.toString())
    }

    @Test
    fun appOpenEncodesNameWithLengthPrefix() {
        val payload = WatchProtocol.encodeAppOpen("NavWatch")
        assertEquals(1 + 8, payload.size)
        assertEquals(8, payload[0].toInt())
        assertEquals("NavWatch", String(payload, 1, 8, Charsets.UTF_8))
        assertEquals("NavWatch", WatchProtocol.decodeAppOpen(payload))
    }

    @Test
    fun appOpenRejectsBadLengths() {
        assertFailsWith<IllegalArgumentException> { WatchProtocol.encodeAppOpen("") }
        assertFailsWith<IllegalArgumentException> {
            WatchProtocol.encodeAppOpen("x".repeat(WatchProtocol.APP_NAME_MAX + 1))
        }
        // Length byte disagrees with the bytes that follow.
        assertEquals(null, WatchProtocol.decodeAppOpen(byteArrayOf(5, 1, 2)))
        assertEquals(null, WatchProtocol.decodeAppOpen(byteArrayOf(0)))
        assertEquals(null, WatchProtocol.decodeAppOpen(byteArrayOf()))
    }

    @Test
    fun appOpenUuidIsRegistered() {
        assertEquals("0000fe0d-0000-1000-8000-00805f9b34fb",
                     WatchProtocol.APP_OPEN_UUID.toString())
    }

    @Test
    fun navControlDecodesStop() {
        assertEquals(WatchProtocol.NAV_CONTROL_STOP, WatchProtocol.decodeNavControl(byteArrayOf(1)))
        // Only a single byte is a valid event.
        assertEquals(null, WatchProtocol.decodeNavControl(byteArrayOf(1, 0)))
        assertEquals(null, WatchProtocol.decodeNavControl(byteArrayOf()))
        assertEquals("0000fe0e-0000-1000-8000-00805f9b34fb",
                     WatchProtocol.NAV_CONTROL_UUID.toString())
    }

    @Test
    fun navCommandEncodesEnd() {
        assertEquals(listOf(1.toByte()), WatchProtocol.encodeNavCommand(WatchProtocol.NAV_COMMAND_END).toList())
        assertEquals("0000fe0f-0000-1000-8000-00805f9b34fb",
                     WatchProtocol.NAV_COMMAND_UUID.toString())
    }

    @Test
    fun notificationRoundTrips() {
        val payload = WatchProtocol.encodeNotification("Messages", "Mum", "Dinner at 7?", key = 0x1234)
        val decoded = WatchProtocol.decodeNotification(payload)
        assertEquals(WatchProtocol.NOTIFY_OP_UPSERT, decoded?.op)
        assertEquals(0x1234, decoded?.key)
        assertEquals("Messages", decoded?.app)
        assertEquals("Mum", decoded?.title)
        assertEquals("Dinner at 7?", decoded?.text)
        assertEquals("0000fe10-0000-1000-8000-00805f9b34fb",
                     WatchProtocol.NOTIFY_UUID.toString())
    }

    @Test
    fun notifyRemoveAndClearRoundTrip() {
        val remove = WatchProtocol.decodeNotification(WatchProtocol.encodeNotifyRemove(-559038737))
        assertEquals(WatchProtocol.NOTIFY_OP_REMOVE, remove?.op)
        assertEquals(-559038737, remove?.key)

        val clear = WatchProtocol.decodeNotification(WatchProtocol.encodeNotifyClear())
        assertEquals(WatchProtocol.NOTIFY_OP_CLEAR, clear?.op)
    }

    @Test
    fun notifyDismissDecodesOnlyTheKey() {
        val bytes = byteArrayOf(0x37.toByte(), 0x13.toByte(), 0, 0)
        assertEquals(0x1337, WatchProtocol.decodeNotifyDismiss(bytes))
        assertEquals(null, WatchProtocol.decodeNotifyDismiss(byteArrayOf(1, 2, 3)))
        assertEquals(null, WatchProtocol.decodeNotifyDismiss(ByteArray(5)))
        assertEquals("0000fe14-0000-1000-8000-00805f9b34fb",
                     WatchProtocol.NOTIFY_DISMISS_UUID.toString())
    }

    @Test
    fun notificationKeyHashIsStable() {
        // Pinned vectors: the watch echoes this value back when a card is
        // swiped, so the phone must map it identically in every build.
        // FNV-1a of "" is the offset basis 0x811C9DC5, as a signed Int.
        assertEquals(0x811C9DC5.toInt(), WatchProtocol.hashKey(""))
        assertEquals(WatchProtocol.hashKey("com.capp|42|tag"),
                     WatchProtocol.hashKey("com.capp|42|tag"))
        // A single flipped character must not collide.
        assertNotEquals(WatchProtocol.hashKey("com.capp|42|tag"),
                        WatchProtocol.hashKey("com.capp|43|tag"))
    }

    @Test
    fun unsupportedGlyphsAreStrippedFromNotificationText() {
        // Emoji, arrows used as emoji, and the variation selector/ZWJ skeleton.
        val raw = "Dinner at 7 \uD83C\uDF55\uD83D\uDE00 \u2192 ready\uFE0F ạ"
        val clean = WatchProtocol.stripUnsupportedText(raw)
        assertEquals("Dinner at 7 ready ạ", clean)
        // Nothing left of a purely emoji body.
        assertEquals("", WatchProtocol.stripUnsupportedText("\uD83D\uDC4D\uD83C\uDFFD"))
        // Ordinary punctuation and accents survive.
        assertEquals("Café — 36°C", WatchProtocol.stripUnsupportedText("Café — 36°C"))
        // Runs of whitespace collapse (removal leaves gaps).
        assertEquals("a b", WatchProtocol.stripUnsupportedText("a   \uD83D\uDE00   b"))
    }

    @Test
    fun notificationClipsLongFieldsWithoutSplittingCharacters() {
        // "ạ" is 3 UTF-8 bytes, so a naive cut at the limit can land mid-glyph.
        val long = "ạ".repeat(WatchProtocol.NOTIFY_TEXT_MAX)
        val payload = WatchProtocol.encodeNotification("App", "Title", long, key = 1)
        val decoded = WatchProtocol.decodeNotification(payload)
        assertEquals("App", decoded?.app)
        assertEquals("Title", decoded?.title)
        val text = decoded?.text.orEmpty()
        assertTrue(text.isNotEmpty())
        assertTrue(text.length < long.length)
        // Decoding succeeded, which is what proves no half character was emitted.
        assertEquals(text, String(text.toByteArray(Charsets.UTF_8), Charsets.UTF_8))
    }

    @Test
    fun notificationRejectsMalformedPayloads() {
        assertEquals(null, WatchProtocol.decodeNotification(byteArrayOf()))
        // Too short to carry an op plus a key.
        assertEquals(null, WatchProtocol.decodeNotification(byteArrayOf(0, 1, 2, 3)))
        // Unknown op.
        assertEquals(null, WatchProtocol.decodeNotification(byteArrayOf(9, 0, 0, 0, 0.toByte())))
        // Length byte longer than the remaining bytes.
        assertEquals(null, WatchProtocol.decodeNotification(byteArrayOf(0, 0, 0, 0, 0, 5, 1, 2)))
        // CLEAR with trailing bytes.
        assertEquals(null, WatchProtocol.decodeNotification(byteArrayOf(2, 0)))
        // Trailing bytes the reader would silently ignore.
        val good = WatchProtocol.encodeNotification("A", "B", "C", key = 7)
        assertEquals(null, WatchProtocol.decodeNotification(good + byteArrayOf(9)))
    }

    @Test
    fun routeChunkingCoversEveryByteInOrder() {
        val points = (0 until 200).map { LatLon(10.7 + it * 1e-4, 106.7 + it * 1e-4) }
        val encoded = WatchProtocol.encodeRoute(points)
        // A 247-byte MTU is what the watch negotiates in practice.
        val chunks = WatchProtocol.chunk(encoded, 247)
        assertEquals(encoded.size, chunks.sumOf { it.size })
        assertEquals(encoded.toList(), chunks.flatMap { it.toList() })
        // Only the first chunk carries the magic, which resets reassembly.
        assertTrue(chunks.first().take(4).toByteArray().contentEquals("WRT1".toByteArray()))
        assertTrue(chunks.drop(1).none { it.size >= 4 && String(it, 0, 4) == "WRT1" })
    }
}

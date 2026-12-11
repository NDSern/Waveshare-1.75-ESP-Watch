package com.capp.protocol

import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.UUID

/**
 * Brookesia watch BLE wire formats. Mirrors WatchNav tools/formats.py and the
 * firmware GATT table (ble_time_svc.cpp): service 0xFEED, ROUTE 0xFE01,
 * STATE 0xFE02, TIME 0xFE03, TURN 0xFE04, ETA 0xFE05. All integers
 * little-endian; coordinates are int32 microdegrees.
 */
object WatchProtocol {
    val SERVICE_UUID: UUID = uuid16(0xFEED)
    val ROUTE_UUID: UUID = uuid16(0xFE01)
    val STATE_UUID: UUID = uuid16(0xFE02)
    val TIME_UUID: UUID = uuid16(0xFE03)

    /** Next-turn street name; Brookesia extension, not in WatchNav formats.py. */
    val TURN_UUID: UUID = uuid16(0xFE04)

    /** Predicted arrival time; Brookesia extension, not in WatchNav formats.py. */
    val ETA_UUID: UUID = uuid16(0xFE05)

    /** Lane guidance for the upcoming manoeuvre; Brookesia extension. */
    val LANES_UUID: UUID = uuid16(0xFE06)

    /** Wi-Fi credentials from the phone; requires an encrypted link. */
    val WIFI_CREDENTIALS_UUID: UUID = uuid16(0xFE07)

    /** Wi-Fi provisioning result notify. */
    val WIFI_STATUS_UUID: UUID = uuid16(0xFE08)

    /** Remote typing ops from the phone. */
    val REMOTE_INPUT_UUID: UUID = uuid16(0xFE09)

    /** Which field the watch has open, so the phone can show its text box. */
    val INPUT_TARGET_UUID: UUID = uuid16(0xFE0A)

    /** Network picker: the watch scans with its own radio; the phone reads it. */
    val SCAN_UUID: UUID = uuid16(0xFE0B)

    /** The SSID the watch is associated with, so the app can name it. */
    val WIFI_SSID_UUID: UUID = uuid16(0xFE0C)

    /**
     * Asks the watch to open an app by name. Write-only, encrypted: starting
     * NavWatch while driving means the phone cannot rely on the user tapping
     * the launcher.
     */
    val APP_OPEN_UUID: UUID = uuid16(0xFE0D)

    /**
     * Watch -> phone control events, notify-only. Byte 1 is "stop navigation",
     * raised by a long press on NavWatch.
     */
    val NAV_CONTROL_UUID: UUID = uuid16(0xFE0E)

    /**
     * Phone -> watch navigation command, write-only. Byte 1 ends navigation
     * and returns the watch to its clock face.
     */
    val NAV_COMMAND_UUID: UUID = uuid16(0xFE0F)

    /**
     * Phone notification mirror, write-only. Encrypted: notification text is
     * private, and this is the same trust boundary as the Wi-Fi password.
     */
    val NOTIFY_UUID: UUID = uuid16(0xFE10)

    /**
     * NOTIFY_ICON: 72-byte 1-bit mask (24 x 24, row-major, MSB leftmost), written
     * immediately before the NOTIFY it belongs to. Requests are queued, so the
     * order is preserved even when the text is retried.
     *
     * A mask rather than a bitmap: notification icons are monochrome
     * silhouettes, and 72 bytes fits one ATT write at the default MTU.
     */
    val NOTIFY_ICON_UUID: UUID = uuid16(0xFE11)

    /** Side of the notification icon mask, in pixels. */
    const val NOTIFY_ICON_PX = 24

    /** Bytes in one NOTIFY_ICON mask: 24 rows x 3 bytes. */
    const val NOTIFY_ICON_BYTES = 72

    /**
     * AUDIO_UPLOAD: recorded WAV, notified by the watch. Frames are
     * `"WAU1" + u32 totalBytes` on the first frame, then raw PCM after it.
     *
     * A file transfer, not a stream: 24 kHz stereo is 96 KB/s, far above what
     * this battery-oriented link sustains. The watch converts to mono 16 kHz,
     * which cuts it to a third, and the phone plays the completed file.
     */
    val AUDIO_UPLOAD_UUID: UUID = uuid16(0xFE12)

    /**
     * AUDIO_CTL: one byte, written by the phone. 1 starts a transfer, 0 aborts
     * one. The watch switches to fast connection parameters on start and back
     * to its battery profile when the transfer ends, so this must be written
     * for every outcome.
     */
    val AUDIO_CTL_UUID: UUID = uuid16(0xFE13)

    /**
     * NOTIFY_DISMISS: notified by the watch when a notification card is swiped
     * away. Payload is the u32 key the phone sent with the notification, which
     * the phone maps back to the full StatusBarNotification key so it can call
     * cancelNotification(). Watch -> phone, notify-only.
     */
    val NOTIFY_DISMISS_UUID: UUID = uuid16(0xFE14)

    /** Magic that opens the first AUDIO_UPLOAD frame. */
    val AUDIO_MAGIC: ByteArray = byteArrayOf('W'.code.toByte(), 'A'.code.toByte(),
                                            'U'.code.toByte(), '1'.code.toByte())
    /** Magic plus the u32 length, in bytes. */
    const val AUDIO_HEADER_LEN = 8
    /** Sample rate the watch converts to before sending. */
    const val AUDIO_SAMPLE_RATE = 16000
    /** Hard cap mirroring BLE_TIME_SVC_AUDIO_MAX_BYTES on the watch. */
    const val AUDIO_MAX_BYTES = 3 * 1024 * 1024

    /** AUDIO_CTL commands. */
    const val AUDIO_CMD_STOP = 0
    const val AUDIO_CMD_START = 1

    const val ROUTE_MAX_POINTS = 8192
    const val STATE_LEN = 17
    /** Largest single ATT value the firmware accepts per write. */
    const val MAX_CHUNK = 512
    /** Longest street name the watch stores, in UTF-8 bytes. */
    const val TURN_NAME_MAX = 64
    const val ETA_LEN = 8
    /** One lane is 2+2 bytes, plus the 2-byte header. */
    const val LANES_MAX = 8

    const val WIFI_MAX_SSID = 32
    const val WIFI_MAX_PASS = 64
    const val INPUT_MAX_TEXT = 200
    const val INPUT_MAX_HINT = 64
    /** Longest app name the watch will match against its installed apps. */
    const val APP_NAME_MAX = 31

    /** Notification mirror limits; the watch clips to the same widths. */
    const val NOTIFY_APP_MAX = 24
    const val NOTIFY_TITLE_MAX = 48
    const val NOTIFY_TEXT_MAX = 120

    /**
     * Cards the watch keeps. Mirrors NOTIF_MAX in the face app: a full sync
     * sends at most this many, newest first, so the watch never has to evict
     * in the middle of a sync.
     */
    const val NOTIFY_MAX = 8

    /**
     * NOTIFY operations. The watch keeps one card per phone notification, so an
     * update replaces its card instead of stacking a second one, and a dismissal
     * on the phone removes exactly the right card.
     */
    const val NOTIFY_OP_UPSERT = 0
    const val NOTIFY_OP_REMOVE = 1
    const val NOTIFY_OP_CLEAR = 2

    /**
     * Stable, compact id for a notification. FNV-1a over the phone's
     * StatusBarNotification key: the full key does not fit a watch card and is
     * not needed there, but the phone must be able to turn the id back into the
     * key for cancelNotification(), which it does with its own map.
     */
    fun hashKey(key: String): Int {
        var hash = -0x7ee3623b // 0x811C9DC5 as a signed Int
        for (b in key.toByteArray(Charsets.UTF_8)) {
            hash = hash xor (b.toInt() and 0xFF)
            hash *= 0x01000193
        }
        return hash
    }

    /** Scan payload limits; the watch never sends more than this. */
    const val SCAN_MAX_NETWORKS = 12
    const val SCAN_HEADER_LEN = 3

    const val FLAG_OFFROUTE = 0x01
    const val FLAG_STALE = 0x02

    private val ROUTE_MAGIC = byteArrayOf('W'.code.toByte(), 'R'.code.toByte(), 'T'.code.toByte(), '1'.code.toByte())

    private fun uuid16(short: Int): UUID =
        UUID.fromString(String.format("0000%04x-0000-1000-8000-00805f9b34fb", short))

    private fun le(size: Int): ByteBuffer = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN)

    /** deg -> int32 microdegrees. Math.rint matches Python's round-half-even. */
    fun microdeg(deg: Double): Int {
        val v = Math.rint(deg * 1e6)
        require(v >= Int.MIN_VALUE && v <= Int.MAX_VALUE) { "coordinate out of int32 microdegree range: $deg" }
        return v.toInt()
    }

    /** WRT1: magic | u32 count | count x (i32 lat, i32 lon). */
    fun encodeRoute(points: List<LatLon>): ByteArray {
        require(points.size >= 2) { "route needs at least 2 points" }
        require(points.size <= ROUTE_MAX_POINTS) { "route too long: ${points.size} > $ROUTE_MAX_POINTS" }
        val buf = le(8 + points.size * 8)
        buf.put(ROUTE_MAGIC)
        buf.putInt(points.size)
        for (p in points) {
            buf.putInt(microdeg(p.lat))
            buf.putInt(microdeg(p.lon))
        }
        return buf.array()
    }

    /**
     * Splits an encoded route into writes of at most (mtu - 3) bytes, capped at
     * [MAX_CHUNK]. Only the first chunk starts with the magic, which is what
     * resets the watch's reassembly buffer.
     */
    fun chunk(data: ByteArray, mtu: Int): List<ByteArray> {
        val size = minOf(mtu - 3, MAX_CHUNK)
        require(size >= 8) { "MTU too small: $mtu" }
        return (data.indices step size).map { data.copyOfRange(it, minOf(it + size, data.size)) }
    }

    /** STATE: i32 lat | i32 lon | u16 heading cdeg | u16 speed km/h x10 | u8 turn | u16 dist | u8 flags | u8 seq. */
    fun encodeState(
        lat: Double,
        lon: Double,
        headingDeg: Double,
        speedKmh: Double,
        turn: TurnType = TurnType.NONE,
        turnDistM: Int = 0xFFFF,
        flags: Int = 0,
        seq: Int = 0,
    ): ByteArray {
        val buf = le(STATE_LEN)
        buf.putInt(microdeg(lat))
        buf.putInt(microdeg(lon))
        buf.putShort(Math.floorMod(Math.rint(headingDeg * 100).toInt(), 36000).toShort())
        buf.putShort(Math.rint(speedKmh * 10).toInt().coerceIn(0, 0xFFFF).toShort())
        buf.put(turn.code.toByte())
        buf.putShort(turnDistM.coerceIn(0, 0xFFFF).toShort())
        buf.put(flags.toByte())
        buf.put((seq and 0xFF).toByte())
        return buf.array()
    }

    /** TIME: i64 UTC epoch seconds, optionally + i16 timezone offset in minutes. */
    fun encodeTime(epochSeconds: Long, tzOffsetMinutes: Int? = null): ByteArray {
        if (tzOffsetMinutes == null) {
            return le(8).putLong(epochSeconds).array()
        }
        require(tzOffsetMinutes in Short.MIN_VALUE..Short.MAX_VALUE)
        return le(10).putLong(epochSeconds).putShort(tzOffsetMinutes.toShort()).array()
    }

    /**
     * TURN: u8 gen | u8 length | length x UTF-8 name.
     *
     * Sent whenever the upcoming manoeuvre changes; the watch replaces its
     * stored name, so `gen` is only a change marker. An empty name clears it.
     * Names are truncated to [TURN_NAME_MAX] bytes on a character boundary so
     * the watch never renders half of a code point.
     */
    fun encodeTurn(name: String, gen: Int = 0): ByteArray {
        val utf8 = name.toByteArray(Charsets.UTF_8)
        val clipped = if (utf8.size <= TURN_NAME_MAX) {
            utf8
        } else {
            // Trim to the longest prefix that ends on a character boundary.
            var end = TURN_NAME_MAX
            while (end > 0 && (utf8[end].toInt() and 0xC0) == 0x80) end--
            utf8.copyOf(end)
        }
        val buf = le(2 + clipped.size)
        buf.put((gen and 0xFF).toByte())
        buf.put(clipped.size.toByte())
        buf.put(clipped)
        return buf.array()
    }

    /** TURN payload -> street name (empty string when the watch cleared it). */
    fun decodeTurn(value: ByteArray): String? {
        if (value.size < 2) return null
        val len = value[1].toInt() and 0xFF
        if (len > TURN_NAME_MAX || value.size < 2 + len) return null
        return String(value, 2, len, Charsets.UTF_8)
    }

    /**
     * ETA: i64 LE UTC arrival epoch seconds. 0 clears the estimate.
     *
     * An absolute time, not "seconds remaining", so the watch needs no clock
     * arithmetic and an ageing packet cannot drift.
     */
    fun encodeEta(arrivalEpochSeconds: Long): ByteArray {
        require(arrivalEpochSeconds >= 0) { "arrival epoch must not be negative: $arrivalEpochSeconds" }
        return le(ETA_LEN).putLong(arrivalEpochSeconds).array()
    }

    /** ETA payload -> arrival epoch seconds, or null when malformed. */
    fun decodeEta(value: ByteArray): Long? =
        if (value.size == ETA_LEN) {
            ByteBuffer.wrap(value).order(ByteOrder.LITTLE_ENDIAN).long
        } else {
            null
        }

    /**
     * LANES: u8 gen | u8 count | count x (u16 indications, u16 highlight).
     *
     * [highlight] is the single direction this lane takes for the manoeuvre, or
     * 0 when the lane is not recommended. Lanes that are merely "valid but you
     * would then need another lane change" are never sent: showing them would
     * wrongly imply the other lanes are illegal. An empty list clears the strip.
     */
    fun encodeLanes(lanes: List<Lane>, gen: Int = 0): ByteArray {
        require(lanes.size <= LANES_MAX) { "too many lanes: ${lanes.size} > $LANES_MAX" }
        val buf = le(2 + lanes.size * 4)
        buf.put((gen and 0xFF).toByte())
        buf.put(lanes.size.toByte())
        for (lane in lanes) {
            buf.putShort(lane.indications.bits.toShort())
            buf.putShort(lane.highlight.toShort())
        }
        return buf.array()
    }

    /** LANES payload -> lanes, or null when malformed. */
    fun decodeLanes(value: ByteArray): List<Lane>? {
        if (value.size < 2) return null
        val count = value[1].toInt() and 0xFF
        if (count > LANES_MAX || value.size != 2 + count * 4) return null
        val buf = ByteBuffer.wrap(value).order(ByteOrder.LITTLE_ENDIAN)
        buf.position(2)
        return (0 until count).map {
            val ind = buf.short.toInt() and 0xFFFF
            val hi = buf.short.toInt() and 0xFFFF
            Lane(LaneIndicationSet(ind), hi)
        }
    }

    /**
     * WIFI_CREDENTIALS: u8 ssidLen | ssid | u8 passLen | pass.
     *
     * The watch applies the same rules and rejects anything else, so validation
     * here is about giving the user a clear error rather than trusting it.
     */
    fun encodeWifiCredentials(ssid: String, password: String): ByteArray {
        val ssidBytes = ssid.toByteArray(Charsets.UTF_8)
        val passBytes = password.toByteArray(Charsets.UTF_8)
        require(ssidBytes.size in 1..WIFI_MAX_SSID) { "SSID must be 1-$WIFI_MAX_SSID bytes" }
        require(passBytes.size <= WIFI_MAX_PASS) { "password too long" }
        if (passBytes.isNotEmpty()) {
            val rawPsk = passBytes.size == 64 && passBytes.all { b ->
                val c = b.toInt().toChar()
                c in '0'..'9' || c in 'a'..'f' || c in 'A'..'F'
            }
            if (!rawPsk) {
                require(passBytes.size in 8..63) { "password must be 8-63 characters" }
                require(passBytes.all { it >= 0x20 && it <= 0x7E }) {
                    "password must be printable ASCII"
                }
            }
        }
        val buf = le(2 + ssidBytes.size + passBytes.size)
        buf.put(ssidBytes.size.toByte())
        buf.put(ssidBytes)
        buf.put(passBytes.size.toByte())
        buf.put(passBytes)
        return buf.array()
    }

    /** WIFI_CREDENTIALS payload -> (ssid, password), or null when malformed. */
    fun decodeWifiCredentials(value: ByteArray): Pair<String, String>? {
        if (value.size < 3) return null
        val ssidLen = value[0].toInt() and 0xFF
        if (ssidLen !in 1..WIFI_MAX_SSID || value.size < 1 + ssidLen + 1) return null
        val passLen = value[1 + ssidLen].toInt() and 0xFF
        if (passLen > WIFI_MAX_PASS) return null
        if (value.size != 1 + ssidLen + 1 + passLen) return null
        val ssid = String(value, 1, ssidLen, Charsets.UTF_8)
        val pass = String(value, 2 + ssidLen, passLen, Charsets.UTF_8)
        return ssid to pass
    }

    /** WIFI_STATUS notify byte. */
    fun decodeWifiStatus(value: ByteArray): WifiProvStatus? {
        val code = value.singleOrNull() ?: return null
        return WifiProvStatus.fromCode(code.toInt() and 0xFF)
    }

    /**
     * WIFI_SSID: u8 length | SSID. Zero length means "not associated"; anything
     * longer than the field or than the payload is rejected.
     */
    fun decodeWifiSsid(value: ByteArray): String? {
        if (value.isEmpty()) return null
        val len = value[0].toInt() and 0xFF
        if (len > WIFI_MAX_SSID || value.size < 1 + len) return null
        return String(value, 1, len, Charsets.UTF_8)
    }

    /**
     * APP_OPEN: u8 length | UTF-8 app name. The watch matches it exactly
     * against its installed apps and ignores anything unknown, so a stale app
     * name from a newer phone build is a no-op rather than an error.
     */
    fun encodeAppOpen(name: String): ByteArray {
        val bytes = name.toByteArray(Charsets.UTF_8)
        require(bytes.size in 1..APP_NAME_MAX) {
            "app name must be 1-$APP_NAME_MAX bytes: ${bytes.size}"
        }
        val buf = le(1 + bytes.size)
        buf.put(bytes.size.toByte())
        buf.put(bytes)
        return buf.array()
    }

    /** APP_OPEN payload -> app name, or null when malformed. */
    fun decodeAppOpen(value: ByteArray): String? {
        if (value.isEmpty()) return null
        val len = value[0].toInt() and 0xFF
        if (len !in 1..APP_NAME_MAX || value.size < 1 + len) return null
        return String(value, 1, len, Charsets.UTF_8)
    }

    /** NAV_CONTROL event codes. */
    const val NAV_CONTROL_STOP = 1

    /** NAV_COMMAND codes. */
    const val NAV_COMMAND_END = 1

    /** NAV_COMMAND payload: a single command byte. */
    fun encodeNavCommand(command: Int): ByteArray {
        require(command in 0..0xFF) { "command out of range: $command" }
        return byteArrayOf(command.toByte())
    }

    /** NAV_CONTROL payload -> event code, or null when malformed. */
    fun decodeNavControl(value: ByteArray): Int? {
        if (value.size != 1) return null
        return value[0].toInt() and 0xFF
    }

    /**
     * NOTIFY: u8 op | fields.
     *
     * UPSERT: `0 | u32 key | u8 appLen | app | u8 titleLen | title | u8 textLen | text`
     * REMOVE: `1 | u32 key`
     * CLEAR:  `2`
     *
     * UTF-8, each field clipped on a character boundary to its maximum, so a
     * long message is shortened rather than rejected. The watch renders it as a
     * card and drops anything it cannot parse.
     */
    fun encodeNotification(app: String, title: String, text: String, key: Int): ByteArray {
        val appBytes = clipUtf8(app, NOTIFY_APP_MAX)
        val titleBytes = clipUtf8(title, NOTIFY_TITLE_MAX)
        val textBytes = clipUtf8(text, NOTIFY_TEXT_MAX)
        val buf = le(1 + 4 + 3 + appBytes.size + titleBytes.size + textBytes.size)
        buf.put(NOTIFY_OP_UPSERT.toByte())
        buf.putInt(key)
        buf.put(appBytes.size.toByte())
        buf.put(appBytes)
        buf.put(titleBytes.size.toByte())
        buf.put(titleBytes)
        buf.put(textBytes.size.toByte())
        buf.put(textBytes)
        return buf.array()
    }

    /** REMOVE: `1 | u32 key`. */
    fun encodeNotifyRemove(key: Int): ByteArray {
        val buf = le(1 + 4)
        buf.put(NOTIFY_OP_REMOVE.toByte())
        buf.putInt(key)
        return buf.array()
    }

    /** CLEAR: `2`. Sent before a full sync so the watch starts from the truth. */
    fun encodeNotifyClear(): ByteArray = byteArrayOf(NOTIFY_OP_CLEAR.toByte())

    /** A decoded NOTIFY payload. */
    data class NotificationOp(
        val op: Int,
        val key: Int,
        val app: String,
        val title: String,
        val text: String,
    )

    /** NOTIFY payload -> operation, or null when malformed. */
    fun decodeNotification(value: ByteArray): NotificationOp? {
        if (value.isEmpty()) return null
        val op = value[0].toInt() and 0xFF
        if (op == NOTIFY_OP_CLEAR) {
            return if (value.size == 1) NotificationOp(op, 0, "", "", "") else null
        }
        if (value.size < 5) return null
        var at = 1
        val key = (value[at].toInt() and 0xFF) or
            ((value[at + 1].toInt() and 0xFF) shl 8) or
            ((value[at + 2].toInt() and 0xFF) shl 16) or
            ((value[at + 3].toInt() and 0xFF) shl 24)
        at += 4
        if (op == NOTIFY_OP_REMOVE) {
            return if (at == value.size) NotificationOp(op, key, "", "", "") else null
        }
        if (op != NOTIFY_OP_UPSERT) return null
        fun take(max: Int): String? {
            if (at >= value.size) return null
            val len = value[at].toInt() and 0xFF
            if (len > max || at + 1 + len > value.size) return null
            val out = String(value, at + 1, len, Charsets.UTF_8)
            at += 1 + len
            return out
        }
        val app = take(NOTIFY_APP_MAX) ?: return null
        val title = take(NOTIFY_TITLE_MAX) ?: return null
        val text = take(NOTIFY_TEXT_MAX) ?: return null
        // Trailing bytes mean the writer and reader disagree.
        if (at != value.size) return null
        return NotificationOp(op, key, app, title, text)
    }

    /** NOTIFY_DISMISS payload -> key, or null when malformed. */
    fun decodeNotifyDismiss(value: ByteArray): Int? {
        if (value.size != 4) return null
        return (value[0].toInt() and 0xFF) or
            ((value[1].toInt() and 0xFF) shl 8) or
            ((value[2].toInt() and 0xFF) shl 16) or
            ((value[3].toInt() and 0xFF) shl 24)
    }

    /**
     * Removes characters the watch cannot draw.
     *
     * The notification fonts cover ASCII, Latin-1, Vietnamese and a small set of
     * punctuation; LVGL's placeholder draws a hollow box for anything else. Emoji
     * are the common case in real messages, and a row of boxes is worse than not
     * showing them, so they are stripped here rather than at the display.
     */
    fun stripUnsupportedText(text: String): String {
        if (text.isEmpty()) return text
        val out = StringBuilder(text.length)
        var i = 0
        while (i < text.length) {
            val cp = text.codePointAt(i)
            val dropped = cp >= 0x1F000 ||
                cp in 0x2190..0x21FF ||   // arrows used as emoji
                cp in 0x2300..0x23FF ||   // misc technical
                cp in 0x2600..0x27BF ||   // misc symbols and dingbats
                cp in 0x2B00..0x2BFF ||   // misc symbols and arrows
                cp == 0x20E3 || cp == 0x200B || cp == 0x200D ||
                cp == 0xFE0E || cp == 0xFE0F ||
                cp in 0xE0020..0xE007F
            if (!dropped) out.appendCodePoint(cp)
            i += Character.charCount(cp)
        }
        return out.toString().replace(Regex("\\s+"), " ").trim()
    }

    /** Truncates to [max] bytes without cutting a UTF-8 character in half. */
    private fun clipUtf8(text: String, max: Int): ByteArray {
        val bytes = text.toByteArray(Charsets.UTF_8)
        if (bytes.size <= max) return bytes
        var end = max
        while (end > 0 && (bytes[end].toInt() and 0xC0) == 0x80) end--
        return bytes.copyOf(end)
    }

    /** REMOTE_INPUT: u8 op | args. */
    fun encodeInputInsert(text: String): ByteArray = encodeInputText(RemoteInputOp.INSERT, text)
    fun encodeInputReplace(text: String): ByteArray = encodeInputText(RemoteInputOp.REPLACE, text)

    private fun encodeInputText(op: RemoteInputOp, text: String): ByteArray {
        val bytes = text.toByteArray(Charsets.UTF_8)
        require(bytes.size <= INPUT_MAX_TEXT) { "text too long: ${bytes.size} > $INPUT_MAX_TEXT" }
        val buf = le(1 + bytes.size)
        buf.put(op.code.toByte())
        buf.put(bytes)
        return buf.array()
    }

    fun encodeInputBackspace(count: Int = 1): ByteArray {
        require(count in 1..255) { "count out of range: $count" }
        return byteArrayOf(RemoteInputOp.BACKSPACE.code.toByte(), count.toByte())
    }

    fun encodeInputSubmit(): ByteArray = byteArrayOf(RemoteInputOp.SUBMIT.code.toByte())
    fun encodeInputCancel(): ByteArray = byteArrayOf(RemoteInputOp.CANCEL.code.toByte())

    /**
     * Splits text so each piece fits [limit] UTF-8 bytes, for callers that must
     * feed [encodeInputInsert] more than [INPUT_MAX_TEXT] bytes at once (a paste).
     *
     * Splits land on character boundaries, never inside a multi-byte glyph, so a
     * Vietnamese password survives chunking. Concatenating the result returns the
     * original text, except for a character that cannot fit alone (impossible for
     * any real UTF-8 character at 200 bytes, so this is only a safety net).
     */
    fun chunkInputText(text: String, limit: Int = INPUT_MAX_TEXT): List<String> {
        require(limit > 0) { "limit must be positive: $limit" }
        val out = ArrayList<String>()
        val builder = StringBuilder()
        var bytes = 0
        for (ch in text) {
            val size = ch.toString().toByteArray(Charsets.UTF_8).size
            if (size > limit) continue
            if (bytes + size > limit) {
                out.add(builder.toString())
                builder.setLength(0)
                bytes = 0
            }
            builder.append(ch)
            bytes += size
        }
        if (builder.isNotEmpty()) out.add(builder.toString())
        return out
    }

    /** REMOTE_INPUT payload -> op, or null when malformed. */
    fun decodeInput(value: ByteArray): RemoteInputOp? {
        if (value.isEmpty()) return null
        return RemoteInputOp.fromCode(value[0].toInt() and 0xFF)
    }

    /** INPUT_TARGET: u8 active | u8 masked | u8 hintLen | hint. */
    fun decodeInputTarget(value: ByteArray): InputTarget? {
        if (value.size < 3) return null
        val active = (value[0].toInt() and 0xFF) != 0
        val masked = (value[1].toInt() and 0xFF) != 0
        val hintLen = value[2].toInt() and 0xFF
        if (hintLen > INPUT_MAX_HINT || value.size < 3 + hintLen) return null
        return InputTarget(active, masked, String(value, 3, hintLen, Charsets.UTF_8))
    }

    /** ROUTE notify byte -> result. */
    fun decodeRouteStatus(value: ByteArray): RouteStatus? =
        value.singleOrNull()?.let { RouteStatus.fromCode(it.toInt() and 0xFF) }

    /** WIFI_SCAN header: u8 status | u8 generation | u8 count. */
    fun decodeScanHeader(value: ByteArray): ScanHeader? {
        if (value.size < SCAN_HEADER_LEN) return null
        val status = ScanStatus.fromCode(value[0].toInt() and 0xFF) ?: return null
        val count = value[2].toInt() and 0xFF
        if (count > SCAN_MAX_NETWORKS) return null
        return ScanHeader(status, value[1].toInt() and 0xFF, count)
    }

    /**
     * WIFI_SCAN payload: u8 status | u8 generation | u8 count, then per network
     * u8 ssidLen | ssid | i8 rssi | u8 secured.
     *
     * Returns null on any inconsistency rather than skipping bad records, so a
     * truncated read shows as an error instead of a half-drawn list.
     */
    fun decodeScanList(value: ByteArray): List<WifiNetwork>? {
        val header = decodeScanHeader(value) ?: return null
        if (header.status != ScanStatus.READY) return null
        var at = SCAN_HEADER_LEN
        val out = ArrayList<WifiNetwork>(header.count)
        for (i in 0 until header.count) {
            if (at >= value.size) return null
            val ssidLen = value[at].toInt() and 0xFF
            if (ssidLen !in 1..WIFI_MAX_SSID) return null
            if (at + 1 + ssidLen + 2 > value.size) return null
            val ssid = String(value, at + 1, ssidLen, Charsets.UTF_8)
            val rssi = value[at + 1 + ssidLen].toInt()
            val secured = (value[at + 1 + ssidLen + 1].toInt() and 0xFF) != 0
            out.add(WifiNetwork(ssid, rssi, secured))
            at += 1 + ssidLen + 2
        }
        // Trailing bytes mean the read and the header disagree.
        if (at != value.size) return null
        return out
    }
}

/** Header status of a scan reply. */
enum class ScanStatus(val code: Int) {
    READY(0),
    BUSY(1),
    FAILED(2);

    companion object {
        fun fromCode(code: Int): ScanStatus? = entries.firstOrNull { it.code == code }
    }
}

data class ScanHeader(val status: ScanStatus, val generation: Int, val count: Int)

/** One network the watch's radio can see. */
data class WifiNetwork(val ssid: String, val rssi: Int, val secured: Boolean) {
    /** 0 (worst) to 4 (best), matching the usual phone signal bars. */
    val bars: Int
        get() = when {
            rssi >= -55 -> 4
            rssi >= -65 -> 3
            rssi >= -75 -> 2
            rssi >= -85 -> 1
            else -> 0
        }
}

data class LatLon(val lat: Double, val lon: Double)

/**
 * Lane indication bits as they go over the wire. These match Valhalla's
 * turn-lane bitmask and OSRM's indication strings one-for-one, so a mapper only
 * has to translate names, not shapes.
 */
object LaneBits {
    const val NONE = 1
    const val STRAIGHT = 2
    const val SLIGHT_LEFT = 4
    const val LEFT = 8
    const val SHARP_LEFT = 16
    const val SLIGHT_RIGHT = 32
    const val RIGHT = 64
    const val SHARP_RIGHT = 128
    const val UTURN = 256
}

@JvmInline
value class LaneIndicationSet(val bits: Int) {
    fun has(bit: Int): Boolean = (bits and bit) != 0
    companion object {
        fun of(vararg bits: Int): LaneIndicationSet = LaneIndicationSet(bits.fold(0) { acc, b -> acc or b })
    }
}

/** One physical lane: which directions it allows, and which the route takes. */
data class Lane(
    val indications: LaneIndicationSet,
    /** Single indication this lane takes for the manoeuvre, or 0 if not recommended. */
    val highlight: Int = 0,
)

/** Wi-Fi provisioning outcome, as notified on WIFI_STATUS (0xFE08). */
enum class WifiProvStatus(val code: Int) {
    ACCEPTED(0),
    CONNECTED(1),
    FAILED(2),
    REJECTED(3);

    companion object {
        fun fromCode(code: Int): WifiProvStatus? = entries.firstOrNull { it.code == code }
    }
}

/** REMOTE_INPUT ops. */
enum class RemoteInputOp(val code: Int) {
    INSERT(1),
    BACKSPACE(2),
    REPLACE(3),
    SUBMIT(4),
    CANCEL(5);

    companion object {
        fun fromCode(code: Int): RemoteInputOp? = entries.firstOrNull { it.code == code }
    }
}

/** What the watch currently wants typed into it. */
data class InputTarget(
    val active: Boolean,
    val masked: Boolean,
    val hint: String,
)

enum class TurnType(val code: Int) {
    NONE(0),
    SLIGHT_LEFT(1),
    LEFT(2),
    SHARP_LEFT(3),
    SLIGHT_RIGHT(4),
    RIGHT(5),
    SHARP_RIGHT(6),
    UTURN(7),
    ROUNDABOUT(8),
    ARRIVE(9);

    companion object {
        /** Signed turn angle (positive = right) -> turn. Same bands as formats.py. */
        fun fromAngle(angleDeg: Double): TurnType {
            // Python's (a + 180) % 360 - 180: result in [-180, 180).
            val a = ((angleDeg + 180.0) % 360.0 + 360.0) % 360.0 - 180.0
            val mag = kotlin.math.abs(a)
            return when {
                mag < 25.0 -> NONE
                mag > 160.0 -> UTURN
                mag > 120.0 -> if (a > 0) SHARP_RIGHT else SHARP_LEFT
                mag > 55.0 -> if (a > 0) RIGHT else LEFT
                else -> if (a > 0) SLIGHT_RIGHT else SLIGHT_LEFT
            }
        }
    }
}

enum class RouteStatus(val code: Int) {
    OK(0),
    MALFORMED(1),
    TOO_BIG(2);

    companion object {
        fun fromCode(code: Int): RouteStatus? = entries.firstOrNull { it.code == code }
    }
}

package com.capp

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.ParcelUuid
import com.capp.protocol.InputTarget
import com.capp.protocol.Lane
import com.capp.protocol.LatLon
import com.capp.protocol.ScanStatus
import com.capp.protocol.WifiNetwork
import com.capp.protocol.WifiProvStatus
import com.capp.protocol.WatchProtocol
import java.io.File
import java.util.ArrayDeque
import java.util.TimeZone

/**
 * BLE link to the watch. Finds it by service 0xFEED (not by name), raises the
 * MTU, syncs the clock on every connect, and reconnects with backoff.
 *
 * Android GATT allows one operation in flight, so writes go through a queue
 * that advances on onCharacteristicWrite. All callbacks are posted to the
 * main thread; callers must hold BLUETOOTH_SCAN/CONNECT before start().
 */
@SuppressLint("MissingPermission")
class WatchLink(
    private val context: Context,
    private val adapter: BluetoothAdapter,
    private val listener: (Status, String) -> Unit,
) {
    enum class Status { IDLE, SCANNING, CONNECTING, CONNECTED, RECONNECT_WAIT }

    private class Write(
        val uuid: java.util.UUID,
        val value: ByteArray,
        val withResponse: Boolean,
        var attempt: Int = 0,
    )
    /** A long read shares the queue so it cannot interleave with a write. */
    private class Read(val uuid: java.util.UUID, val attempt: Int = 0)
    /**
     * Turning on notifications for one characteristic (a CCCD write). Queued like
     * a write: Android runs one GATT operation at a time, and the old
     * fire-and-forget loop issued six descriptor writes back to back, so all but
     * the first were refused and NOTIFY_DISMISS, the last one, never subscribed.
     */
    private class Subscribe(val uuid: java.util.UUID)
    private val main = Handler(Looper.getMainLooper())
    private val queue = ArrayDeque<Any>()
    private var busy = false
    private var gatt: BluetoothGatt? = null
    private var device: BluetoothDevice? = null
    private var wanted = false
    private var backoffMs = INITIAL_BACKOFF_MS
    private var status = Status.IDLE
    private var turnGen = 0
    private var lanesGen = 0
    private var stateSeq = 0
    private var pendingAfterBond: Write? = null
    /**
     * The write currently on the air. Replayed after pairing when the watch
     * rejected it as unauthenticated: on API 33+ writeCharacteristic(c, value, type)
     * never sets c.value, so reading the value back from the characteristic
     * replayed an empty or stale payload.
     */
    private var inFlight: Write? = null
    /** Bond results for this watch, registered while the link is wanted. */
    private var bondReceiverRegistered = false
    private val bondReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context, intent: Intent) {
            val dev: BluetoothDevice? = if (Build.VERSION.SDK_INT >= 33) {
                intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE, BluetoothDevice::class.java)
            } else {
                @Suppress("DEPRECATION")
                intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE)
            }
            // Another accessory pairing must not replay or drop the watch's write.
            if (dev == null || dev.address != device?.address) return
            when (intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.ERROR)) {
                BluetoothDevice.BOND_BONDED -> onBonded()
                BluetoothDevice.BOND_NONE -> onBondFailed()
                else -> Unit
            }
        }
    }
    /** One cache refresh per connection attempt, so a watch without FE0B cannot loop. */
    private var cacheRefreshed = false
    private var pendingScanAttempt = 0
    /** Set when a cache refresh interrupted a scan, so it resumes after discovery. */
    private var scanAfterRefresh = false
    /** Reassembles recorded audio sent by the watch over AUDIO_UPLOAD. */
    private val audioReceiver = AudioReceiver(context.cacheDir)
    /** Called on the main thread when a complete WAV has been received. */
    var onAudioReceived: ((File) -> Unit)? = null
    /** Called when a transfer fails or is interrupted. */
    var onAudioFailed: ((String) -> Unit)? = null

    fun start() {
        wanted = true
        registerBondReceiver()
        // The service and the Activity can both ask to connect, and start() used
        // to close and reopen a healthy link, which showed up as a connect /
        // disconnect loop in the Bluetooth log. Only a stopped link needs work;
        // a pending retry is already scheduled.
        if (status != Status.IDLE) {
            wanted = true
            return
        }
        backoffMs = INITIAL_BACKOFF_MS
        if (device != null) connect() else scan()
    }

    fun stop() {
        wanted = false
        unregisterBondReceiver()
        main.removeCallbacksAndMessages(null)
        stopScan()
        gatt?.close()
        gatt = null
        clearQueue()
        set(Status.IDLE, "stopped")
    }

    /** Writes the phone's clock and timezone (10-byte form) to TIME. */
    fun syncTime() {
        val nowMs = System.currentTimeMillis()
        val tzMin = TimeZone.getDefault().getOffset(nowMs) / 60_000
        enqueue(Write(WatchProtocol.TIME_UUID, WatchProtocol.encodeTime(nowMs / 1000, tzMin), true))
    }

    /**
     * Sends the street name of the upcoming manoeuvre to TURN (0xFE04). Call
     * once per manoeuvre change; an empty name clears the watch's banner.
     */
    fun sendTurnName(name: String) {
        turnGen = (turnGen + 1) and 0xFF
        enqueue(Write(WatchProtocol.TURN_UUID, WatchProtocol.encodeTurn(name, turnGen), true))
    }    /**
     * Sends the predicted arrival time to ETA (0xFE05). Pass 0 to clear it.
     * The watch only shows it when shaken, so this is not on a hot path.
     */
    fun sendEta(arrivalEpochSeconds: Long) {
        enqueue(Write(WatchProtocol.ETA_UUID, WatchProtocol.encodeEta(arrivalEpochSeconds), true))
    }

    /**
     * Sends lane guidance for the approaching manoeuvre to LANES (0xFE06).
     * Pass an empty list to clear the strip. Call when the manoeuvre changes or
     * lane data becomes available, not every second.
     */
    fun sendLanes(lanes: List<Lane>) {
        lanesGen = (lanesGen + 1) and 0xFF
        enqueue(Write(WatchProtocol.LANES_UUID, WatchProtocol.encodeLanes(lanes, lanesGen), true))
    }

    /**
     * Sends Wi-Fi credentials to WIFI_CREDENTIALS (0xFE07). The link must be
     * encrypted; the first attempt on an unpaired watch triggers pairing and the
     * write is retried once the bond completes.
     */
    fun sendWifiCredentials(ssid: String, password: String) {
        enqueue(Write(WatchProtocol.WIFI_CREDENTIALS_UUID,
                      WatchProtocol.encodeWifiCredentials(ssid, password), true))
    }

    /**
     * Uploads a route to ROUTE (0xFE01), chunked at the negotiated MTU.
     *
     * The watch reassembles by the length in the header and only publishes the
     * route once the count agrees, so an interrupted upload is discarded rather
     * than half-drawn. Chunks go out with a response because losing one would
     * corrupt every later byte of the route.
     */
    fun sendRoute(points: List<LatLon>) {
        val encoded = WatchProtocol.encodeRoute(points)
        for (chunk in WatchProtocol.chunk(encoded, mtuValue)) {
            enqueue(Write(WatchProtocol.ROUTE_UUID, chunk, true))
        }
    }

    /**
     * Pushes the current position to STATE (0xFE02). Heartbeat-rate data, but
     * written with a response: the write queue advances on the write callback,
     * and a no-response write is not guaranteed to produce one, which would
     * stall every later write once the first state went out.
     */
    fun sendState(
        lat: Double,
        lon: Double,
        headingDeg: Double,
        speedKmh: Double,
        turn: com.capp.protocol.TurnType = com.capp.protocol.TurnType.NONE,
        turnDistM: Int = 0xFFFF,
        flags: Int = 0,
    ) {
        stateSeq = (stateSeq + 1) and 0xFF
        enqueue(Write(WatchProtocol.STATE_UUID,
                      WatchProtocol.encodeState(lat, lon, headingDeg, speedKmh,
                                                turn, turnDistM, flags, stateSeq),
                      true))
    }

    /**
     * Asks the watch to bring an app to the front (APP_OPEN, 0xFE0D).
     *
     * Used when navigation starts, so the map is already up when the phone goes
     * back in the pocket. The watch ignores a name it does not have installed.
     */
    fun openApp(name: String) {
        enqueue(Write(WatchProtocol.APP_OPEN_UUID, WatchProtocol.encodeAppOpen(name), true))
    }

    /**
     * Ends navigation on the watch: clears the banner and returns it to the
     * clock face (NAV_COMMAND, 0xFE0F). Left on a blank map it looks stuck.
     */
    fun endNavigation() {
        enqueue(Write(WatchProtocol.NAV_COMMAND_UUID,
                      WatchProtocol.encodeNavCommand(WatchProtocol.NAV_COMMAND_END), true))
    }

    /**
     * Mirrors a phone notification to the watch as a card (NOTIFY, 0xFE10).
     * Fields are clipped by the protocol, so a long message is shortened rather
     * than dropped. [key] identifies the notification so a later update replaces
     * this card and a dismissal removes it.
     */
    fun sendNotification(app: String, title: String, text: String, icon: ByteArray?, key: Int) {
        // The icon must land first: the watch attaches it to the FE10 that
        // follows. Both go through the same queue, so this order is preserved.
        if (icon != null && icon.size == WatchProtocol.NOTIFY_ICON_BYTES) {
            enqueue(Write(WatchProtocol.NOTIFY_ICON_UUID, icon, true))
        }
        enqueue(Write(WatchProtocol.NOTIFY_UUID,
                      WatchProtocol.encodeNotification(app, title, text, key), true))
    }

    /** Removes one card from the watch (NOTIFY, 0xFE10, REMOVE op). */
    fun sendNotifyRemove(key: Int) {
        enqueue(Write(WatchProtocol.NOTIFY_UUID, WatchProtocol.encodeNotifyRemove(key), true))
    }

    /** Empties the watch's card list (NOTIFY, 0xFE10, CLEAR op). */
    fun sendNotifyClear() {
        enqueue(Write(WatchProtocol.NOTIFY_UUID, WatchProtocol.encodeNotifyClear(), true))
    }

    /**
     * Tells the watch to abandon the upload in progress (AUDIO_CTL, 0xFE13).
     *
     * Starting is watch-initiated — the "Send to phone" button — so the watch
     * only needs this channel to be told to stop. It also restores the watch's
     * battery-oriented link parameters, which the transfer temporarily raises.
     */
    fun abortAudioTransfer() {
        audioReceiver.reset()
        enqueue(Write(WatchProtocol.AUDIO_CTL_UUID,
                      byteArrayOf(WatchProtocol.AUDIO_CMD_STOP.toByte()), true))
    }

    /**
     * Types into the field the watch has open (REMOTE_INPUT, 0xFE09).
     *
     * The wire format caps one insert at 200 bytes, so longer text (a paste) is
     * split into several writes. Splits happen on UTF-8 character boundaries, or
     * a multi-byte glyph such as "ạ" would be mangled.
     */
    fun typeText(text: String) {
        if (text.isEmpty()) return
        for (chunk in WatchProtocol.chunkInputText(text)) {
            enqueue(Write(WatchProtocol.REMOTE_INPUT_UUID, WatchProtocol.encodeInputInsert(chunk), true))
        }
    }

    fun backspace(count: Int = 1) {
        // A no-op must never reach the encoder: it requires 1..255 and throws.
        var remaining = count
        while (remaining > 0) {
            val step = minOf(remaining, 255)
            enqueue(Write(WatchProtocol.REMOTE_INPUT_UUID,
                          WatchProtocol.encodeInputBackspace(step), true))
            remaining -= step
        }
    }

    fun submitRemoteInput() {
        enqueue(Write(WatchProtocol.REMOTE_INPUT_UUID, WatchProtocol.encodeInputSubmit(), true))
    }

    fun cancelRemoteInput() {
        enqueue(Write(WatchProtocol.REMOTE_INPUT_UUID, WatchProtocol.encodeInputCancel(), true))
    }

    /**
     * Asks the watch to scan for networks. The reply arrives as a notify, which
     * triggers a read of the full list; see [onScanResult]. Only valid once the
     * link is ready, because the characteristic needs an encrypted link.
     */
    fun requestScan() {
        val g = gatt ?: return
        val service = g.getService(WatchProtocol.SERVICE_UUID) ?: return
        if (service.getCharacteristic(WatchProtocol.SCAN_UUID) == null) {
            onScanUnsupported?.invoke()
            return
        }
        enqueue(Write(WatchProtocol.SCAN_UUID, byteArrayOf(1), true))
    }

    /** Network list from the watch, or an empty list when it found nothing. */
    var onScanResult: ((List<WifiNetwork>) -> Unit)? = null

    /** The connected watch predates FE0B and needs a firmware update. */
    var onScanUnsupported: (() -> Unit)? = null

    /** A scan finished on the watch but could not be read. */
    var onScanFailed: ((String) -> Unit)? = null

    /** Wi-Fi provisioning outcome from the watch. */
    var onWifiStatus: ((WifiProvStatus) -> Unit)? = null

    /** Same value, but fetched on connect so the UI can show a state before any
     * new provisioning event. Not logged, to keep the activity feed honest. */
    var onWifiState: ((WifiProvStatus) -> Unit)? = null

    /** SSID the watch is associated with; empty when it has no network. */
    var onWifiSsid: ((String) -> Unit)? = null

    /** The field the watch is asking to be typed into, or inactive. */
    var onInputTarget: ((InputTarget) -> Unit)? = null

    /** Route upload progress: the watch only reports OK/MALFORMED/TOO_BIG. */
    var onRouteStatus: ((com.capp.protocol.RouteStatus) -> Unit)? = null

    /** Watch-side control events, e.g. a long press asking to stop navigation. */
    var onNavControl: ((Int) -> Unit)? = null

    /** The watch swiped a notification card away; dismiss it on the phone. */
    var onNotifyDismiss: ((Int) -> Unit)? = null

    /**
     * Fired once the link is usable (characteristics resolved, notifications
     * subscribed). Used to push the whole current notification shade, so
     * anything posted before the link came up still reaches the watch.
     */
    var onReady: (() -> Unit)? = null

    private fun handleNotification(uuid: java.util.UUID, value: ByteArray) {
        main.post {
            when (uuid) {
                WatchProtocol.WIFI_STATUS_UUID -> WatchProtocol.decodeWifiStatus(value)
                    ?.let { onWifiStatus?.invoke(it) }
                WatchProtocol.INPUT_TARGET_UUID -> WatchProtocol.decodeInputTarget(value)
                    ?.let {
                        set(Status.CONNECTED, if (it.active) "watch field: ${it.hint}" else "watch field closed")
                        onInputTarget?.invoke(it)
                    }
                WatchProtocol.SCAN_UUID -> {
                    // The header says whether a list is worth fetching; the
                    // records themselves always come from a read.
                    val header = WatchProtocol.decodeScanHeader(value)
                    when (header?.status) {
                        ScanStatus.READY -> requestScanRead()
                        ScanStatus.BUSY ->
                            onScanFailed?.invoke("Watch is busy connecting; try again")
                        ScanStatus.FAILED ->
                            onScanFailed?.invoke("Watch could not scan for networks")
                        null -> Unit
                    }
                }
                WatchProtocol.ROUTE_UUID -> WatchProtocol.decodeRouteStatus(value)
                    ?.let { onRouteStatus?.invoke(it) }
                WatchProtocol.NAV_CONTROL_UUID -> WatchProtocol.decodeNavControl(value)
                    ?.let { onNavControl?.invoke(it) }
                WatchProtocol.NOTIFY_DISMISS_UUID -> WatchProtocol.decodeNotifyDismiss(value)
                    ?.let { onNotifyDismiss?.invoke(it) }
                WatchProtocol.AUDIO_UPLOAD_UUID -> {
                    // Reassembly is pure buffer work; it still runs here so
                    // ordering with the final frame is guaranteed.
                    val done = audioReceiver.onFrame(value)
                    if (done != null) {
                        onAudioReceived?.invoke(done.file)
                    }
                }
                else -> Unit
            }
        }
    }

    /** Queues the full scan payload read; the result lands in [handleRead]. */
    private fun requestScanRead(attempt: Int = 0) {
        val g = gatt ?: return
        if (g.getService(WatchProtocol.SERVICE_UUID)
                ?.getCharacteristic(WatchProtocol.SCAN_UUID) == null
        ) {
            onScanUnsupported?.invoke()
            return
        }
        /* The three CCCD subscriptions issued at connect are still in flight
         * right after the scan notify arrives, and Android allows one GATT
         * operation at a time: an immediate read is refused. Let them drain. */
        main.postDelayed({
            if (queue.any { it is Read && it.uuid == WatchProtocol.SCAN_UUID }) return@postDelayed
            queue.add(Read(WatchProtocol.SCAN_UUID, attempt))
            drain()
        }, if (attempt == 0) SCAN_READ_DELAY_MS else SCAN_READ_RETRY_MS)
    }

    private fun handleRead(uuid: java.util.UUID, value: ByteArray, status: Int) {
        main.post {
            busy = false
            if (uuid == WatchProtocol.WIFI_STATUS_UUID) {
                if (status == BluetoothGatt.GATT_SUCCESS) {
                    WatchProtocol.decodeWifiStatus(value)?.let { onWifiState?.invoke(it) }
                }
            } else if (uuid == WatchProtocol.WIFI_SSID_UUID) {
                if (status == BluetoothGatt.GATT_SUCCESS) {
                    WatchProtocol.decodeWifiSsid(value)?.let { onWifiSsid?.invoke(it) }
                }
            } else if (uuid == WatchProtocol.SCAN_UUID) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    retryOrFailScanRead(pendingScanAttempt)
                } else {
                    val list = WatchProtocol.decodeScanList(value)
                    if (list == null) {
                        val header = value.take(WatchProtocol.SCAN_HEADER_LEN)
                            .joinToString(",") { (it.toInt() and 0xFF).toString() }
                        onScanFailed?.invoke(
                            "Malformed network list (${value.size} bytes, header $header)"
                        )
                    } else {
                        onScanResult?.invoke(list)
                    }
                }
            }
            drain()
        }
    }

    /** Seeds the Wi-Fi indicator from the watch's last provisioning result. */
    private fun requestWifiState() {
        main.postDelayed({
            if (gatt == null) return@postDelayed
            if (queue.any { it is Read && it.uuid == WatchProtocol.WIFI_STATUS_UUID }) {
                return@postDelayed
            }
            queue.add(Read(WatchProtocol.WIFI_STATUS_UUID))
            drain()
        }, WIFI_STATE_DELAY_MS)
    }

    /** Asks which network the watch is on, after the status read has drained. */
    private fun requestWifiSsid() {
        main.postDelayed({
            if (gatt == null) return@postDelayed
            if (queue.any { it is Read && it.uuid == WatchProtocol.WIFI_SSID_UUID }) {
                return@postDelayed
            }
            queue.add(Read(WatchProtocol.WIFI_SSID_UUID))
            drain()
        }, WIFI_STATE_DELAY_MS + 200)
    }

    /** The GATT client can still be busy; a few spaced retries cover that. */
    private fun retryOrFailScanRead(attempt: Int) {
        if (attempt < SCAN_READ_MAX_ATTEMPTS) {
            requestScanRead(attempt + 1)
        } else {
            onScanFailed?.invoke("Could not read the network list; tap Scan to retry")
        }
    }

    // ---- scanning ----

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            main.post {
                if (status != Status.SCANNING) return@post
                stopScan()
                device = result.device
                set(Status.CONNECTING, "found ${result.device.address} (${result.rssi} dBm)")
                connect()
            }
        }

        override fun onScanFailed(errorCode: Int) {
            main.post { scheduleRetry("scan failed: $errorCode") }
        }
    }

    private fun scan() {
        val scanner = adapter.bluetoothLeScanner ?: return scheduleRetry("Bluetooth off")
        val filter = ScanFilter.Builder().setServiceUuid(ParcelUuid(WatchProtocol.SERVICE_UUID)).build()
        val settings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
        set(Status.SCANNING, "scanning for service 0xFEED")
        scanner.startScan(listOf(filter), settings, scanCallback)
        main.postDelayed({ if (status == Status.SCANNING) { stopScan(); scheduleRetry("watch not found") } }, SCAN_TIMEOUT_MS)
    }

    private fun stopScan() {
        if (status == Status.SCANNING) {
            adapter.bluetoothLeScanner?.stopScan(scanCallback)
        }
    }

    // ---- connection ----

    private fun connect() {
        val dev = device ?: return scan()
        set(Status.CONNECTING, "connecting to ${dev.address}")
        gatt?.close()
        // A fresh connection may still hit the cached table, so allow one retry.
        cacheRefreshed = false
        gatt = dev.connectGatt(context, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
    }

    private fun scheduleRetry(reason: String) {
        if (!wanted) return set(Status.IDLE, reason)
        set(Status.RECONNECT_WAIT, "$reason; retry in ${backoffMs / 1000} s")
        main.postDelayed({ if (wanted) { if (device != null) connect() else scan() } }, backoffMs)
        backoffMs = (backoffMs * 2).coerceAtMost(MAX_BACKOFF_MS)
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            main.post {
                if (g != gatt) return@post
                if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                    set(Status.CONNECTING, "connected; requesting MTU")
                    if (!g.requestMtu(REQUESTED_MTU)) g.discoverServices()
                } else {
                    g.close()
                    gatt = null
                    clearQueue()
                    // A half-received recording is worthless and would be
                    // reported as a corrupt file if it were kept.
                    if (audioReceiver.inProgress) {
                        audioReceiver.reset()
                        onAudioFailed?.invoke("disconnected during transfer")
                    }
                    scheduleRetry("disconnected (status $status)")
                }
            }
        }

        override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) {
            main.post {
                mtuValue = if (status == BluetoothGatt.GATT_SUCCESS) mtu else 23
                g.discoverServices()
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            main.post {
                val service = g.getService(WatchProtocol.SERVICE_UUID)
                if (service == null) {
                    g.disconnect()
                    return@post
                }
                /* Android caches a bonded device's attribute table and keeps serving the old
                 * one after the watch's firmware changes: a newly added
                 * characteristic is invisible, and an existing one keeps its old
                 * properties. Clear the cache once whenever any characteristic
                 * this app writes is missing, then rediscover.
                 *
                 * Checking only FE0B was the bug that made auto-open fail with
                 * "missing characteristic 0000fe0d-...": FE0B was in the cached
                 * table, so no refresh happened, and FE0D — added to the firmware
                 * later — was never there at all. */
                val required = listOf(
                    WatchProtocol.SCAN_UUID,
                    WatchProtocol.WIFI_SSID_UUID,
                    WatchProtocol.APP_OPEN_UUID,
                    WatchProtocol.NAV_CONTROL_UUID,
                    WatchProtocol.NAV_COMMAND_UUID,
                    WatchProtocol.NOTIFY_UUID,
                    WatchProtocol.NOTIFY_ICON_UUID,
                    WatchProtocol.AUDIO_UPLOAD_UUID,
                    WatchProtocol.AUDIO_CTL_UUID,
                    WatchProtocol.NOTIFY_DISMISS_UUID,
                )
                val missing = required.filter { service.getCharacteristic(it) == null }
                val scanChar = service.getCharacteristic(WatchProtocol.SCAN_UUID)
                val scanUnreadable = scanChar != null &&
                    (scanChar.properties and BluetoothGattCharacteristic.PROPERTY_READ) == 0
                if ((missing.isNotEmpty() || scanUnreadable) && !cacheRefreshed) {
                    cacheRefreshed = true
                    if (refreshGattCache(g)) {
                        scanAfterRefresh = true
                        set(Status.CONNECTING, "refreshing the watch's service cache (missing $missing)")
                        return@post
                    }
                    // Refresh unavailable: say so, because every later write to
                    // the missing characteristics will be dropped.
                    listener(this@WatchLink.status, "cache refresh unavailable; missing $missing")
                } else if (missing.isNotEmpty()) {
                    // The refresh already ran this connection and the phone still
                    // serves the old table: every NAV_CONTROL notify and every
                    // APP_OPEN write will silently do nothing until it is cleared.
                    listener(this@WatchLink.status, "GATT table still missing $missing")
                }
                backoffMs = INITIAL_BACKOFF_MS
                set(Status.CONNECTED, "ready (MTU $mtuValue)")
                // Queued first, ahead of the clock sync and the reads below, so
                // each CCCD write finishes before the next operation starts.
                for (uuid in listOf(
                    WatchProtocol.WIFI_STATUS_UUID,
                    WatchProtocol.INPUT_TARGET_UUID,
                    WatchProtocol.SCAN_UUID,
                    WatchProtocol.NAV_CONTROL_UUID,
                    WatchProtocol.AUDIO_UPLOAD_UUID,
                    WatchProtocol.NOTIFY_DISMISS_UUID,
                )) {
                    queue.add(Subscribe(uuid))
                }
                drain()
                syncTime()
                requestWifiState()
                requestWifiSsid()
                // After the CCCD writes above have drained: a full shade sync
                // must not be dropped for "too many operations in flight".
                main.postDelayed({ onReady?.invoke() }, SHADE_SYNC_DELAY_MS)
                // The user asked for a list before the cache was cleared.
                if (scanAfterRefresh) {
                    scanAfterRefresh = false
                    requestScan()
                }
            }
        }

        override fun onDescriptorWrite(
            g: BluetoothGatt,
            descriptor: BluetoothGattDescriptor,
            status: Int,
        ) {
            main.post {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    listener(
                        this@WatchLink.status,
                        "subscribe ${descriptor.characteristic.uuid} failed ($status)",
                    )
                }
                busy = false
                drain()
            }
        }

        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            c: BluetoothGattCharacteristic,
            value: ByteArray,
        ) {
            handleNotification(c.uuid, value)
        }

        @Deprecated("Deprecated in API 33")
        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
            @Suppress("DEPRECATION")
            val value = c.value ?: return
            handleNotification(c.uuid, value)
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
            main.post {
                val name = when (c.uuid) {
                    WatchProtocol.TIME_UUID -> "time sync"
                    WatchProtocol.ROUTE_UUID -> "route chunk"
                    WatchProtocol.STATE_UUID -> "position"
                    WatchProtocol.TURN_UUID -> "turn name"
                    WatchProtocol.ETA_UUID -> "eta"
                    WatchProtocol.LANES_UUID -> "lanes"
                    WatchProtocol.WIFI_CREDENTIALS_UUID -> "wifi credentials"
                    WatchProtocol.REMOTE_INPUT_UUID -> "remote input"
                    WatchProtocol.SCAN_UUID -> "network scan"
                    WatchProtocol.APP_OPEN_UUID -> "open app"
                    WatchProtocol.NAV_COMMAND_UUID -> "nav command"
                    WatchProtocol.NOTIFY_UUID -> "notification"
                    else -> c.uuid.toString()
                }

                // A secured characteristic rejects a write on an unpaired link;
                // that is what starts pairing. Retry once the bond completes,
                // otherwise the user's first attempt would silently vanish.
                if (status == BluetoothGatt.GATT_INSUFFICIENT_AUTHENTICATION ||
                    status == BluetoothGatt.GATT_INSUFFICIENT_ENCRYPTION
                ) {
                    listener(this@WatchLink.status, "$name needs pairing; waiting for the bond")
                    // Android holds the value on the descriptor write, but a
                    // characteristic write is lost, so keep it and replay.
                    busy = false
                    val rejected = inFlight?.takeIf { it.uuid == c.uuid }
                    inFlight = null
                    if (rejected != null) {
                        pendingAfterBond = Write(rejected.uuid, rejected.value, rejected.withResponse)
                    }
                    device?.createBond()
                    return@post
                }

                // Position and route chunks are bulk data: a line per packet
                // would bury every other event in the activity log. Only
                // failures are worth a line.
                val quiet = c.uuid == WatchProtocol.STATE_UUID ||
                    (c.uuid == WatchProtocol.ROUTE_UUID && status == BluetoothGatt.GATT_SUCCESS)
                if (!quiet) {
                    listener(this@WatchLink.status, if (status == BluetoothGatt.GATT_SUCCESS) "$name ok" else "$name failed ($status)")
                }
                inFlight = null
                busy = false
                drain()
            }
        }

        override fun onCharacteristicRead(
            g: BluetoothGatt,
            c: BluetoothGattCharacteristic,
            value: ByteArray,
            status: Int,
        ) {
            handleRead(c.uuid, value, status)
        }

        @Deprecated("Deprecated in API 33")
        override fun onCharacteristicRead(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
            @Suppress("DEPRECATION")
            val value = c.value ?: ByteArray(0)
            handleRead(c.uuid, value, status)
        }

    }

    /**
     * Called by the Activity when a bond completes (the GATT callback has no
     * bond event). Replays the write that was rejected while unpaired.
     */
    fun onBonded() {
        main.post {
            val pending = pendingAfterBond
            pendingAfterBond = null
            if (pending != null) {
                listener(status, "paired; replaying the secured write")
                queue.addFirst(pending)
            }
            busy = false
            drain()
        }
    }

    /** Called when bonding failed or was cancelled. */
    fun onBondFailed() {
        main.post {
            if (pendingAfterBond != null) {
                listener(status, "pairing failed; secured write dropped")
                pendingAfterBond = null
            }
            // The queue paused for the bond; let the rest of it go out.
            busy = false
            drain()
        }
    }

    private fun registerBondReceiver() {
        if (bondReceiverRegistered) return
        val filter = IntentFilter(BluetoothDevice.ACTION_BOND_STATE_CHANGED)
        if (Build.VERSION.SDK_INT >= 33) {
            context.registerReceiver(bondReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            context.registerReceiver(bondReceiver, filter)
        }
        bondReceiverRegistered = true
    }

    private fun unregisterBondReceiver() {
        if (!bondReceiverRegistered) return
        try {
            context.unregisterReceiver(bondReceiver)
        } catch (e: IllegalArgumentException) {
            // Already gone; nothing to undo.
        }
        bondReceiverRegistered = false
    }

    /** Negotiated MTU, for route chunking in M2. */
    var mtuValue = 23
        private set

    // ---- write queue ----

    /**
     * Clears Android's cached attribute table for a bonded device.
     *
     * `refresh()` is hidden but still callable; if a future platform blocks it we
     * simply fall back to the old table, which is what we had before. Discovery
     * has to be re-run afterwards, hence the delayed call.
     */
    private fun refreshGattCache(g: BluetoothGatt): Boolean {
        val ok = try {
            val method = g.javaClass.getMethod("refresh")
            (method.invoke(g) as? Boolean) ?: false
        } catch (t: Throwable) {
            listener(status, "service cache refresh unavailable (${t.javaClass.simpleName})")
            false
        }
        if (ok) {
            main.postDelayed({ if (gatt === g) g.discoverServices() }, CACHE_REFRESH_DELAY_MS)
        }
        return ok
    }

    private fun enqueue(w: Write) {
        // A live guidance stream plus the user tapping Test floods the queue.
        // Only the newest position matters, so a queued STATE is replaced rather
        // than piled up; and asking twice for the same app to open is a no-op.
        if (w.uuid == WatchProtocol.STATE_UUID) {
            queue.removeAll { it is Write && it.uuid == WatchProtocol.STATE_UUID }
        }
        if (w.uuid == WatchProtocol.APP_OPEN_UUID) {
            val duplicate = queue.any { it is Write && it.uuid == WatchProtocol.APP_OPEN_UUID }
            if (duplicate) return
        }
        queue.add(w)
        drain()
    }

    /**
     * Clears `busy` if a write or read callback never arrives.
     *
     * The queue advances only on a callback. A stack that silently drops one
     * (seen with some no-response writes) would otherwise wedge every later
     * write forever, which looks exactly like "the watch shows nothing".
     */
    private fun armOperationWatchdog() {
        main.removeCallbacks(operationWatchdog)
        main.postDelayed(operationWatchdog, OPERATION_TIMEOUT_MS)
    }

    private val operationWatchdog = Runnable {
        if (busy) {
            listener(status, "operation timed out; unblocking the queue")
            busy = false
            drain()
        }
    }

    private fun clearQueue() {
        queue.clear()
        inFlight = null
        busy = false
    }

    private fun drain() {
        if (busy || status != Status.CONNECTED) return
        val g = gatt ?: return
        val item = queue.poll() ?: return
        val uuid = when (item) {
            is Write -> item.uuid
            is Read -> item.uuid
            is Subscribe -> item.uuid
            else -> return drain()
        }
        val c = g.getService(WatchProtocol.SERVICE_UUID)?.getCharacteristic(uuid)
        if (c == null) {
            listener(status, "missing characteristic $uuid")
            return drain()
        }
        busy = true
        armOperationWatchdog()
        if (item is Subscribe) {
            g.setCharacteristicNotification(c, true)
            val cccd = c.getDescriptor(CCCD_UUID)
            val started = cccd != null && if (Build.VERSION.SDK_INT >= 33) {
                g.writeDescriptor(cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE) ==
                    BluetoothGatt.GATT_SUCCESS
            } else {
                @Suppress("DEPRECATION")
                run {
                    cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                    g.writeDescriptor(cccd)
                }
            }
            if (!started) {
                busy = false
                listener(status, "subscribe $uuid could not start")
                drain()
            }
            return
        }
        if (item is Read) {
            if (item.uuid == WatchProtocol.SCAN_UUID) pendingScanAttempt = item.attempt
            if (!g.readCharacteristic(c)) {
                busy = false
                if (item.uuid == WatchProtocol.SCAN_UUID) {
                    listener(status, "scan read refused (props=${c.properties}, attempt ${item.attempt})")
                    retryOrFailScanRead(item.attempt)
                } else {
                    listener(status, "read $uuid rejected by the stack")
                }
            }
            return
        }
        val w = item as Write
        inFlight = w
        val type = if (w.withResponse) BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
        else BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE
        val started = if (Build.VERSION.SDK_INT >= 33) {
            g.writeCharacteristic(c, w.value, type) == BluetoothGatt.GATT_SUCCESS
        } else {
            @Suppress("DEPRECATION")
            run {
                c.writeType = type
                c.value = w.value
                g.writeCharacteristic(c)
            }
        }
        if (!started) {
            inFlight = null
            // The stack still had an operation in flight (the watchdog fired
            // while a callback was missing). Requeue once after a pause instead
            // of dropping the packet, which is how the turn silently vanished.
            busy = false
            if (w.attempt == 0) {
                val retry = Write(w.uuid, w.value, w.withResponse, attempt = 1)
                main.postDelayed({
                    queue.addFirst(retry)
                    drain()
                }, OPERATION_RETRY_DELAY_MS)
            } else {
                listener(status, "write ${w.uuid} rejected by the stack")
            }
        }
    }

    private fun set(s: Status, detail: String) {
        status = s
        // Also on logcat: the UI log is unreadable with the screen locked, and
        // that is exactly when a background link problem shows up.
        android.util.Log.i("CAppLink", "$s $detail")
        listener(s, detail)
    }

    private companion object {
        val CCCD_UUID: java.util.UUID = java.util.UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")
        const val REQUESTED_MTU = 247
        const val SCAN_TIMEOUT_MS = 15_000L
        const val CACHE_REFRESH_DELAY_MS = 600L
        const val SCAN_READ_DELAY_MS = 400L
        const val SCAN_READ_RETRY_MS = 500L
        const val SCAN_READ_MAX_ATTEMPTS = 4
        const val WIFI_STATE_DELAY_MS = 700L
        /**
         * The shade sync writes the whole card list. Firing it with the Wi-Fi
         * reads still in flight put it behind them, and the CCCD writes were
         * still draining; a moment's pause keeps the sync first in the queue so
         * the cards appear as one set, not interleaved with other work.
         */
        const val SHADE_SYNC_DELAY_MS = 700L
        const val INITIAL_BACKOFF_MS = 2_000L
        const val MAX_BACKOFF_MS = 30_000L
        /** Every queued operation normally completes in well under this. */
        const val OPERATION_TIMEOUT_MS = 4_000L
        /** Give the stack time to finish the abandoned operation before retrying. */
        const val OPERATION_RETRY_DELAY_MS = 250L
    }
}

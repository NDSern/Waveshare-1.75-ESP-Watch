package com.capp

import android.bluetooth.BluetoothAdapter
import android.content.Context
import com.capp.protocol.InputTarget
import com.capp.protocol.RouteStatus
import com.capp.protocol.WifiNetwork
import com.capp.protocol.WifiProvStatus
import java.util.concurrent.CopyOnWriteArrayList

/**
 * Process-scoped owner of the BLE link.
 *
 * The link used to belong to MainActivity, so leaving the app or turning the
 * screen off dropped navigation guidance and the watch's clock sync. It now
 * lives here and [WatchService] keeps the process alive, while the Activity
 * attaches and detaches its UI callbacks around onStart/onStop.
 *
 * Every callback is cleared on detach: they close over Views, and a stale one
 * would write to a destroyed window.
 */
object WatchLinkHolder {
    @Volatile
    private var linkRef: WatchLink? = null

    /** UI subscribers for the status pill; safe to modify while notifying. */
    private val statusListeners = CopyOnWriteArrayList<(WatchLink.Status, String) -> Unit>()

    @Volatile
    var status: WatchLink.Status = WatchLink.Status.IDLE
        private set

    /** The live link, or null until [obtain] ran with Bluetooth available. */
    val link: WatchLink?
        get() = linkRef

    /**
     * Returns the existing link or creates one. Idempotent: the service and the
     * Activity may both call it during startup.
     */
    @Synchronized
    fun obtain(context: Context, adapter: BluetoothAdapter): WatchLink {
        linkRef?.let { return it }
        val created = WatchLink(context.applicationContext, adapter) { s, detail ->
            status = s
            for (listener in statusListeners) listener(s, detail)
        }
        linkRef = created
        return created
    }

    fun connect(context: Context, adapter: BluetoothAdapter) {
        obtain(context, adapter).start()
    }

    fun disconnect() {
        linkRef?.stop()
    }

    fun addStatusListener(listener: (WatchLink.Status, String) -> Unit) {
        statusListeners.add(listener)
        // Seed the new subscriber so the pill is right before any event.
        listener(status, "")
    }

    fun removeStatusListener(listener: (WatchLink.Status, String) -> Unit) {
        statusListeners.remove(listener)
    }

    /** Drops callbacks that point at a destroyed Activity's Views. */
    fun detachUiCallbacks() {
        linkRef?.let {
            it.onScanResult = null
            it.onScanUnsupported = null
            it.onScanFailed = null
            it.onWifiStatus = null
            it.onWifiState = null
            it.onWifiSsid = null
            it.onInputTarget = null
            it.onRouteStatus = null
        }
    }

    /** One place for the Activity to install its callbacks. */
    fun attachUiCallbacks(
        onScanResult: (List<WifiNetwork>) -> Unit,
        onScanUnsupported: () -> Unit,
        onScanFailed: (String) -> Unit,
        onWifiStatus: (WifiProvStatus) -> Unit,
        onWifiState: (WifiProvStatus) -> Unit,
        onWifiSsid: (String) -> Unit,
        onInputTarget: (InputTarget) -> Unit,
        onRouteStatus: (RouteStatus) -> Unit,
    ) {
        linkRef?.let {
            it.onScanResult = onScanResult
            it.onScanUnsupported = onScanUnsupported
            it.onScanFailed = onScanFailed
            it.onWifiStatus = onWifiStatus
            it.onWifiState = onWifiState
            it.onWifiSsid = onWifiSsid
            it.onInputTarget = onInputTarget
            it.onRouteStatus = onRouteStatus
        }
    }
}

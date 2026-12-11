package com.capp

import android.Manifest
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.bluetooth.BluetoothManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.location.Location
import android.location.LocationListener
import android.location.LocationManager
import android.media.AudioAttributes
import android.media.MediaPlayer
import android.os.Build
import android.os.IBinder
import android.os.Looper
import com.capp.protocol.TurnType
import com.capp.protocol.WatchProtocol
import java.io.File

/**
 * Keeps CApp alive in the background so the watch stays linked.
 *
 * Two things need this. Navigation guidance is only useful when the phone is in
 * a pocket with its screen off, and an Activity process is killed the moment it
 * leaves the foreground. And reading Google Maps' navigation notification needs
 * a NotificationListenerService, which may be killed alongside its app.
 *
 * It also drives the guidance stream: once a second it writes a STATE packet
 * built from [NavSession], because the watch's turn arrow and distance come
 * from STATE and nowhere else. Without a position the map has nothing to centre
 * on, so it also listens for the phone's own location when the user allowed it.
 */
class WatchService : Service(), LocationListener {

    private var locationManager: LocationManager? = null
    private var lastFix: Location? = null
    /** Heading is derived from a pair of fixes; a single fix has none. */
    private var previousFix: Location? = null
    /** Plays the recording the watch uploaded, if one is playing. */
    private var audioPlayer: MediaPlayer? = null

    private val ticker = object : Runnable {
        override fun run() {
            pushGuidance()
            handler.postDelayed(this, TICK_MS)
        }
    }

    private val handler = android.os.Handler(Looper.getMainLooper())

    override fun onCreate() {
        super.onCreate()
        createChannel()
        running = true
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        startForegroundCompat()
        connectIfPossible()
        startLocation()
        handler.removeCallbacks(ticker)
        handler.post(ticker)
        // Restart after a kill: the user asked for the watch to stay linked.
        return START_STICKY
    }

    override fun onDestroy() {
        running = false
        handler.removeCallbacks(ticker)
        stopLocation()
        audioPlayer?.release()
        audioPlayer = null
        WatchLinkHolder.disconnect()
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    // ---- guidance ----

    /**
     * Streams the current cue to the watch.
     *
     * Sent every tick while a trip is live, and exactly once after it ends so
     * the arrow is cleared instead of frozen on screen pointing at a turn that
     * has already happened.
     */
    private fun pushGuidance() {
        val link = WatchLinkHolder.link ?: return
        if (WatchLinkHolder.status != WatchLink.Status.CONNECTED) return

        val session = NavSession.active
        if (session == null) {
            if (!announcedSession) return
            // One last packet: no turn, no distance, empty name.
            announcedSession = false
            lastTurnName = ""
            lastEta = 0L
            link.sendState(0.0, 0.0, 0.0, 0.0, TurnType.NONE, NO_DISTANCE)
            link.sendTurnName("")
            link.sendEta(0)
            return
        }
        announcedSession = true

        val fix = lastFix
        // Without a fix there is no position to centre on, but the turn still has
        // to reach the watch: the arrow comes from STATE, not from the street
        // name, so skipping the packet would silently drop the guidance. The
        // coordinate is left at 0 rather than invented.
        val lat = fix?.latitude ?: 0.0
        val lon = fix?.longitude ?: 0.0
        val speedKmh = fix?.let { locationSpeedKmh(it) } ?: 0.0
        val headingDeg = fix?.let { headingOf(it) } ?: 0.0

        link.sendState(lat, lon, headingDeg, speedKmh, session.turn, session.distanceM ?: NO_DISTANCE)
        // Rate-limited: the ticker runs every second, which would drown logcat.
        val now = System.currentTimeMillis()
        if (now - lastGuidanceLogMs > 5000) {
            lastGuidanceLogMs = now
            android.util.Log.i(
                "CAppNav",
                "state -> turn=${session.turn} dist=${session.distanceM} " +
                    "fix=${fix != null} lat=$lat lon=$lon",
            )
        }

        // The street name is a separate characteristic and only changes on a
        // new manoeuvre, so it is written when it does.
        val name = session.streetName
        if (name != lastTurnName) {
            lastTurnName = name
            link.sendTurnName(name)
        }
        // Arrival time likewise: rewriting the same epoch every second is noise.
        val eta = session.etaEpochSeconds ?: 0L
        if (eta != lastEta) {
            lastEta = eta
            link.sendEta(eta)
        }
    }

    /** True while the watch has been told a trip is running. */
    private var announcedSession = false
    private var lastTurnName: String? = null
    private var lastEta = 0L
    private var lastGuidanceLogMs = 0L

    private fun locationSpeedKmh(location: Location): Double =
        if (location.hasSpeed()) (location.speed * 3.6) else 0.0

    /**
     * Heading in degrees clockwise from north. Uses the fix's own bearing when
     * the provider supplies one, else the direction between the last two fixes;
     * a stationary phone has no meaningful heading, which is fine because the
     * camera falls back to the route direction.
     */
    private fun headingOf(location: Location): Double {
        if (location.hasBearing()) return location.bearing.toDouble()
        val prev = previousFix ?: return 0.0
        return if (prev.distanceTo(location) >= 3f) {
            val results = FloatArray(2)
            Location.distanceBetween(
                prev.latitude, prev.longitude, location.latitude, location.longitude, results,
            )
            // distanceBetween gives the initial bearing in results[1].
            results[1].toDouble()
        } else {
            0.0
        }
    }

    // ---- location ----

    /**
     * Coarse location is enough to centre a map and draw a speed; it is also the
     * only one that can be granted without the precise-location dialog. When it
     * is not granted the watch still gets the turn and distance, just no map.
     */
    private fun startLocation() {
        val granted = checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) ==
            PackageManager.PERMISSION_GRANTED ||
            checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) ==
            PackageManager.PERMISSION_GRANTED
        if (!granted) return
        val manager = getSystemService(LocationManager::class.java) ?: return
        // onStartCommand runs again whenever start() is called, e.g. after the
        // user grants location; re-registering the same listener throws.
        if (locationManager != null) {
            lastFix = lastFix ?: bestLastKnown(manager)
            return
        }
        locationManager = manager
        lastFix = bestLastKnown(manager)
        // Network first: indoors a GPS fix may never arrive, and a rough position
        // is far better than the map centred on the Gulf of Guinea.
        for (provider in listOf(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER)) {
            if (!manager.isProviderEnabled(provider)) continue
            try {
                manager.requestLocationUpdates(provider, LOCATION_INTERVAL_MS, 0f, this, Looper.getMainLooper())
            } catch (e: SecurityException) {
                // Permission was revoked between the check and the call.
                break
            } catch (e: IllegalArgumentException) {
                // Provider disappeared; try the next one.
            }
        }
    }

    private fun bestLastKnown(manager: LocationManager): Location? {
        var best: Location? = null
        for (provider in listOf(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER)) {
            val candidate = try {
                manager.getLastKnownLocation(provider)
            } catch (e: SecurityException) {
                null
            } ?: continue
            if (best == null || candidate.time > best.time) best = candidate
        }
        return best
    }

    private fun stopLocation() {
        try {
            locationManager?.removeUpdates(this)
        } catch (e: IllegalArgumentException) {
            // Already unregistered.
        }
        locationManager = null
    }

    override fun onLocationChanged(location: Location) {
        previousFix = lastFix
        lastFix = location
        NavSession.updatePosition(location.latitude, location.longitude)
    }

    @Deprecated("Required by LocationListener on older platforms")
    override fun onStatusChanged(provider: String?, status: Int, extras: android.os.Bundle?) = Unit

    override fun onProviderEnabled(provider: String) = Unit

    override fun onProviderDisabled(provider: String) = Unit

    // ---- lifecycle ----

    private fun connectIfPossible() {
        val adapter = getSystemService(BluetoothManager::class.java)?.adapter ?: return
        if (!adapter.isEnabled) return
        WatchLinkHolder.connect(this, adapter)
        // A long press on the watch ends the trip here, not just on the display.
        WatchLinkHolder.link?.onNavControl = { event ->
            if (event == WatchProtocol.NAV_CONTROL_STOP) {
                android.util.Log.i("CAppNav", "watch requested stop")
                stopNavigation()
            }
        }
        // A recording the watch has finished uploading plays here, on the phone.
        // The foreground service is already running, so playback survives the
        // screen going off without another permission or service.
        WatchLinkHolder.link?.onAudioReceived = { file ->
            playRecording(file)
        }
        WatchLinkHolder.link?.onAudioFailed = { reason ->
            android.util.Log.w("CAppAudio", "transfer failed: $reason")
        }
        // The link is up: push the current shade so anything that arrived while
        // it was down (or before the notification grant) is not lost.
        WatchLinkHolder.link?.onReady = {
            NavNotificationListener.instance?.syncActive()
        }
        // A card swiped on the watch must leave the phone's shade too.
        WatchLinkHolder.link?.onNotifyDismiss = { key ->
            NavNotificationListener.instance?.cancelByKey(key)
        }
    }

    /**
     * Plays a WAV the watch just sent.
     *
     * MediaPlayer is used rather than a streaming API because the file is
     * complete and small, and it needs no decoder work of our own: the watch
     * converts to 16 kHz mono PCM precisely so Android can play this natively.
     */
    private fun playRecording(file: File) {
        try {
            audioPlayer?.release()
            val player = MediaPlayer()
            player.setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                    .build()
            )
            player.setOnCompletionListener {
                it.release()
                if (audioPlayer === it) audioPlayer = null
            }
            player.setOnErrorListener { mp, what, extra ->
                android.util.Log.e("CAppAudio", "playback failed ($what/$extra)")
                mp.release()
                if (audioPlayer === mp) audioPlayer = null
                true
            }
            player.setDataSource(file.absolutePath)
            player.prepare()
            player.start()
            audioPlayer = player
            android.util.Log.i("CAppAudio", "playing ${file.name} (${file.length()} bytes)")
        } catch (e: Exception) {
            android.util.Log.e("CAppAudio", "cannot play recording", e)
            audioPlayer?.release()
            audioPlayer = null
        }
    }

    /**
     * Ends guidance from either side. The actual BLE writes live in
     * [requestStopNavigation] so the Activity button cannot drift from this one.
     */
    private fun stopNavigation() {
        // The ticker must not re-send a cue for a session that just ended.
        announcedSession = false
        lastTurnName = ""
        lastEta = 0L
        requestStopNavigation()
    }    private fun startForegroundCompat() {
        val notification = buildNotification(WatchLinkHolder.status)
        if (Build.VERSION.SDK_INT >= 29) {
            // connectedDevice covers the BLE link; without it the OS may refuse a
            // foreground service started from the background on Android 14+.
            startForeground(
                NOTIFICATION_ID,
                notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE,
            )
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
    }

    private fun buildNotification(status: WatchLink.Status): Notification {
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val text = when (status) {
            WatchLink.Status.CONNECTED -> "Linked to the watch"
            WatchLink.Status.CONNECTING -> "Connecting to the watch"
            WatchLink.Status.SCANNING -> "Looking for the watch"
            WatchLink.Status.RECONNECT_WAIT -> "Waiting to reconnect"
            WatchLink.Status.IDLE -> "Not linked"
        }
        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("CApp")
            .setContentText(text)
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .setContentIntent(open)
            .setOngoing(true)
            .build()
    }

    private fun createChannel() {
        val manager = getSystemService(NotificationManager::class.java)
        val channel = NotificationChannel(
            CHANNEL_ID,
            "Watch link",
            NotificationManager.IMPORTANCE_LOW,
        ).apply {
            description = "Keeps the connection and navigation guidance running"
            setShowBadge(false)
        }
        manager.createNotificationChannel(channel)
    }

    companion object {
        private const val CHANNEL_ID = "watch_link"
        private const val NOTIFICATION_ID = 1

        /**
         * Stops navigation at the user's request, wherever it came from. Lives
         * here so the Activity button and the watch gesture share one path.
         */
        fun requestStopNavigation() {
            NavSession.stop()
            val link = WatchLinkHolder.link ?: return
            if (WatchLinkHolder.status != WatchLink.Status.CONNECTED) return
            link.sendTurnName("")
            link.sendLanes(emptyList())
            link.sendEta(0)
            link.sendState(0.0, 0.0, 0.0, 0.0, TurnType.NONE, NO_DISTANCE)
            // Ask the watch to leave the map for the clock face.
            link.endNavigation()
        }
        /** The watch dims its own banner when states stop; 1 Hz matches its UI. */
        private const val TICK_MS = 1000L
        private const val LOCATION_INTERVAL_MS = 2000L
        private const val NO_DISTANCE = 0xFFFF

        @Volatile
        var running = false
            private set

        fun start(context: Context) {
            val intent = Intent(context, WatchService::class.java)
            if (Build.VERSION.SDK_INT >= 26) {
                context.startForegroundService(intent)
            } else {
                context.startService(intent)
            }
        }

        fun stop(context: Context) {
            context.stopService(Intent(context, WatchService::class.java))
        }
    }
}

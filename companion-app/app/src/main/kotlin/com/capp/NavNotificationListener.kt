package com.capp

import android.app.Notification
import android.content.pm.ApplicationInfo
import android.graphics.Bitmap
import android.graphics.Canvas
import android.service.notification.NotificationListenerService
import android.service.notification.NotificationListenerService.RankingMap
import android.service.notification.StatusBarNotification
import com.capp.guidance.MapsNoticeParser
import com.capp.protocol.WatchProtocol

/**
 * Notification listener with two jobs:
 *
 * 1. Mirror Google Maps' navigation cue to NavWatch (the phone-side clone).
 * 2. Forward ordinary phone notifications to the watch's banner.
 *
 * Both run through the same system grant, so there is only one permission to
 * give. Everything except Maps' navigation is forwarded as-is; CApp's own
 * notifications are skipped so the foreground-service notice never echoes onto
 * the watch.
 */
class NavNotificationListener : NotificationListenerService() {

    /** Last cue accepted, so an unchanged notification is not reprocessed. */
    private var lastKey: String? = null

    /**
     * Every notification currently mirrored to the watch: the FNV hash the watch
     * knows it by, mapped to the full StatusBarNotification key the system needs
     * for cancelNotification(), plus a content fingerprint so a re-post with the
     * same text is not re-sent.
     *
     * This map is the source of truth for the mirror: an update replaces its
     * card, a dismissal removes exactly one, and a full sync rebuilds it from
     * getActiveNotifications().
     */
    private class Tracked(val fullKey: String, var fingerprint: String)

    private val tracked = HashMap<Int, Tracked>()

    override fun onListenerConnected() {
        super.onListenerConnected()
        active = true
        instance = this
        // Anything posted while the link was down, or before the grant, is
        // already in the shade; push the current state instead of waiting for
        // the next event.
        syncActive()
    }

    override fun onListenerDisconnected() {
        active = false
        if (instance === this) instance = null
        super.onListenerDisconnected()
    }

    override fun onNotificationPosted(sbn: StatusBarNotification) {
        if (sbn.packageName != MAPS_PACKAGE) {
            forwardToWatch(sbn)
            return
        }
        android.util.Log.i(
            "CAppNav",
            "maps notification: channel=${sbn.notification?.channelId} " +
                "ongoing=${sbn.notification?.let { (it.flags and Notification.FLAG_ONGOING_EVENT) != 0 }} " +
                "title=${sbn.notification?.extras?.getCharSequence(Notification.EXTRA_TITLE)} " +
                "text=${sbn.notification?.extras?.getCharSequence(Notification.EXTRA_TEXT)}",
        )
        if (!isNavigation(sbn)) {
            // Maps also posts promotions and timeline notices; those are ordinary
            // notifications as far as the watch is concerned.
            forwardToWatch(sbn)
            return
        }
        // The user stopped guidance on the phone or watch. Maps keeps posting
        // while it still navigates, so ignore updates until its notification is
        // actually removed — otherwise "stop" is undone a second later.
        if (NavSession.dismissed) return
        val cue = cueOf(sbn) ?: return
        val key = "${cue.turn}|${cue.streetName}|${cue.distanceM}|${cue.etaEpochSeconds}"
        if (key == lastKey) return
        val newSession = lastKey == null
        lastKey = key

        NavSession.update(cue)
        android.util.Log.i("CAppNav", "cue turn=${cue.turn} dist=${cue.distanceM} name='${cue.streetName}'")
        // A trip just started: put the map on the wrist before the user looks
        // at it. The watch ignores this if NavWatch is already the open app.
        if (newSession) {
            val link = WatchLinkHolder.link
            android.util.Log.i("CAppNav", "new trip: link=${link != null} status=${WatchLinkHolder.status}")
            link?.takeIf { WatchLinkHolder.status == WatchLink.Status.CONNECTED }
                ?.openApp(NAVWATCH_APP)
        }
    }

    /**
     * Pushes the whole current shade to the watch.
     *
     * Called when the link or the listener becomes ready, so a notification that
     * arrived before either was up still appears. The watch is told to clear
     * first: its cards are then exactly what the phone shows, with no stale
     * leftovers from a previous connection.
     */
    fun syncActive() {
        val link = WatchLinkHolder.link ?: return
        if (WatchLinkHolder.status != WatchLink.Status.CONNECTED) return
        val active = try {
            activeNotifications?.toList().orEmpty()
        } catch (e: Exception) {
            emptyList()
        }
        val showable = filterShowable(active)
            .sortedByDescending { it.postTime }
            .take(WatchProtocol.NOTIFY_MAX)
        tracked.clear()
        link.sendNotifyClear()
        for (sbn in showable) {
            sendUpsert(link, sbn, force = true)
        }
        android.util.Log.i("CAppNav", "shade sync: ${showable.size} shown of ${active.size} active")
    }

    /**
     * Dismisses a notification on the phone because its card was swiped away on
     * the watch. The removal echoes back through onNotificationRemoved(), which
     * is idempotent with the local drop this already did.
     */
    fun cancelByKey(hash: Int) {
        val full = tracked[hash]?.fullKey ?: return
        try {
            cancelNotification(full)
        } catch (e: Exception) {
            android.util.Log.w("CAppNav", "cancelNotification failed for $full", e)
        }
        tracked.remove(hash)
    }

    /**
     * Decides what belongs on the watch.
     *
     * Skipped: CApp itself (the foreground-service notice), ongoing
     * notifications (music, timers, the Maps trip itself), and posts with
     * neither a title nor a text.
     *
     * Groups follow what the shade renders:
     * - no summary: every child is its own card;
     * - exactly one child: the shade shows the child, not the summary (this is
     *   how Google's weather notice arrives - an empty summary plus one child);
     * - several children and a summary with content: the summary stands in;
     * - several children and an empty summary (system auto-groups do this):
     *   the children, since the summary has nothing to show;
     * - a summary with no children: the summary, if it has content.
     */
    private fun filterShowable(all: List<StatusBarNotification>): List<StatusBarNotification> {
        val candidates = all.filter { sbn ->
            val n = sbn.notification ?: return@filter false
            sbn.packageName != packageName &&
                (n.flags and Notification.FLAG_ONGOING_EVENT) == 0
        }
        val out = ArrayList<StatusBarNotification>()
        for ((_, members) in candidates.groupBy { it.groupKey ?: it.key }) {
            val summary = members.firstOrNull { isSummary(it) }
            val children = members.filter { !isSummary(it) && hasContent(it) }
            when {
                summary == null -> out += children
                children.size == 1 -> out += children
                children.isEmpty() -> if (hasContent(summary)) out += summary
                hasContent(summary) -> out += summary
                else -> out += children
            }
        }
        return out
    }

    private fun isSummary(sbn: StatusBarNotification): Boolean =
        ((sbn.notification?.flags ?: 0) and Notification.FLAG_GROUP_SUMMARY) != 0

    private fun hasContent(sbn: StatusBarNotification): Boolean {
        val extras = sbn.notification?.extras ?: return false
        val title = extras.getCharSequence(Notification.EXTRA_TITLE)?.toString()?.trim().orEmpty()
        val text = (extras.getCharSequence(Notification.EXTRA_TEXT)
            ?: extras.getCharSequence(Notification.EXTRA_BIG_TEXT))?.toString()?.trim().orEmpty()
        return title.isNotEmpty() || text.isNotEmpty()
    }

    /**
     * Sends an ordinary notification to the watch as a card.
     *
     * The key is hashed rather than sent whole: the watch needs a stable id to
     * replace or remove the right card, and the full system key is long. The map
     * keeps the reverse mapping for cancelNotification().
     */
    private fun forwardToWatch(sbn: StatusBarNotification) {
        if (sbn.packageName == packageName) return
        reconcile()
    }

    /**
     * Brings the watch's cards in line with the shade without clearing it.
     *
     * A single post or removal can change more than its own card: a second
     * child arriving turns a lone-child group into its summary, and removing a
     * child can turn it back. Recomputing the showable set from the active
     * notifications and diffing it against what the watch holds gets every one
     * of those transitions right. Unchanged cards are not re-sent.
     */
    private fun reconcile() {
        val link = WatchLinkHolder.link ?: return
        if (WatchLinkHolder.status != WatchLink.Status.CONNECTED) return
        val active = try { activeNotifications?.toList().orEmpty() } catch (e: Exception) { emptyList() }
        val showable = filterShowable(active)
            .sortedByDescending { it.postTime }
            .take(WatchProtocol.NOTIFY_MAX)
        val wanted = showable.mapTo(HashSet()) { WatchProtocol.hashKey(it.key) }
        android.util.Log.i("CAppNav", "reconcile: ${showable.size} shown of ${active.size} active (watch had ${tracked.size})")
        if (wanted.isEmpty()) {
            // Clear-all (or the last card leaving): one CLEAR, not N removes.
            if (tracked.isNotEmpty()) {
                tracked.clear()
                link.sendNotifyClear()
            }
            return
        }
        for (hash in tracked.keys.filter { it !in wanted }) {
            tracked.remove(hash)
            link.sendNotifyRemove(hash)
        }
        // Oldest first, so a newly shown card lands on top as it would on post.
        for (sbn in showable.asReversed()) sendUpsert(link, sbn, force = false)
    }

    private fun sendUpsert(link: WatchLink, sbn: StatusBarNotification, force: Boolean) {
        val n = sbn.notification ?: return
        val extras = n.extras ?: return
        val title = WatchProtocol.stripUnsupportedText(
            extras.getCharSequence(Notification.EXTRA_TITLE)?.toString()?.trim().orEmpty()
        )
        val text = WatchProtocol.stripUnsupportedText(
            (extras.getCharSequence(Notification.EXTRA_TEXT)
                ?: extras.getCharSequence(Notification.EXTRA_BIG_TEXT))?.toString()?.trim().orEmpty()
        )
        if (title.isEmpty() && text.isEmpty()) return

        val hash = WatchProtocol.hashKey(sbn.key)
        // Posting twice with identical content is how some apps "update"; the
        // watch should not repaint for one message.
        val fingerprint = "$title\u0000$text"
        if (!force && tracked[hash]?.fingerprint == fingerprint) return
        tracked[hash] = Tracked(sbn.key, fingerprint)

        val app = appLabel(sbn)
        link.sendNotification(app, title, text, iconMask(n), hash)
    }

    /**
     * The notification's small icon as a 24 x 24 1-bit mask, or null.
     *
     * The small icon is a monochrome silhouette on a transparent background, so
     * its alpha channel is the shape. Drawing it into a bitmap and thresholding
     * alpha gives a mask the watch can tint any colour, and 72 bytes travels in
     * one BLE write. Anything unexpected (no icon, a draw failure) yields null and
     * the watch simply renders the card without an icon.
     */
    private fun iconMask(n: Notification): ByteArray? {
        // n.smallIcon is an Icon, which must be resolved to a Drawable first.
        val drawable = n.smallIcon?.loadDrawable(this) ?: return null
        return try {
            val size = WatchProtocol.NOTIFY_ICON_PX
            val bmp = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888)
            val canvas = Canvas(bmp)
            drawable.setBounds(0, 0, size, size)
            drawable.draw(canvas)

            val pixels = IntArray(size * size)
            bmp.getPixels(pixels, 0, size, 0, 0, size, size)

            val stride = (size + 7) / 8
            val out = ByteArray(stride * size)
            for (y in 0 until size) {
                for (x in 0 until size) {
                    // Half alpha keeps thin strokes: a higher threshold erases
                    // the 1 px details most icons rely on at this size.
                    val on = (pixels[y * size + x] ushr 24) >= 0x80
                    if (on) {
                        out[y * stride + (x / 8)] =
                            (out[y * stride + (x / 8)].toInt() or (0x80 ushr (x % 8))).toByte()
                    }
                }
            }
            bmp.recycle()
            out
        } catch (e: Exception) {
            // An icon is decoration; never let it stop the notification.
            null
        }
    }

    /**
     * The app name as the shade shows it.
     *
     * Order: the substitute name a system app may set (android.substName); the
     * ApplicationInfo the system attaches to every notification, which resolves
     * even when package visibility hides the poster from CApp (the Google app
     * was showing up as "googlequicksearchbox" because of this); a normal
     * lookup; and only then the package's last segment.
     */
    private fun appLabel(sbn: StatusBarNotification): String {
        val extras = sbn.notification?.extras
        extras?.getString(EXTRA_SUBST_NAME)?.takeIf { it.isNotBlank() }?.let { return it }
        val attached: ApplicationInfo? = try {
            if (android.os.Build.VERSION.SDK_INT >= 33) {
                extras?.getParcelable(EXTRA_APP_INFO, ApplicationInfo::class.java)
            } else {
                @Suppress("DEPRECATION")
                extras?.getParcelable<ApplicationInfo>(EXTRA_APP_INFO)
            }
        } catch (e: Exception) {
            null
        }
        val info = attached ?: try {
            packageManager.getApplicationInfo(sbn.packageName, 0)
        } catch (e: Exception) {
            null
        }
        if (info != null) {
            try {
                val label = packageManager.getApplicationLabel(info).toString()
                if (label.isNotBlank()) return label
            } catch (e: Exception) {
                // Fall through to the package name.
            }
        }
        return sbn.packageName.substringAfterLast('.')
    }

    override fun onNotificationRemoved(
        sbn: StatusBarNotification,
        rankingMap: RankingMap?,
        reason: Int,
    ) {
        if (isNavigation(sbn)) {
            // Navigation ended. Stop the ticker and clear the banner; a stale
            // arrow pointing at a turn that never comes is worse than nothing.
            lastKey = null
            NavSession.clear()
            return
        }
        // One path for single dismissals, clear-all and group reshapes.
        // Clear-all keeps non-clearable cards (a blanket CLEAR would drop
        // them) and still collapses to a single CLEAR once nothing is left.
        reconcile()
    }

    private fun isNavigation(sbn: StatusBarNotification): Boolean {
        if (sbn.packageName != MAPS_PACKAGE) return false
        val n = sbn.notification ?: return false
        // The navigation channel is what makes this a live trip; Maps also posts
        // promotions and timeline notices on other channels, and those must not
        // start a navigation session on the watch.
        if (android.os.Build.VERSION.SDK_INT >= 26 && n.channelId != NAV_CHANNEL) return false
        return (n.flags and Notification.FLAG_ONGOING_EVENT) != 0
    }

    private fun cueOf(sbn: StatusBarNotification): MapsNoticeParser.Cue? {
        val extras = sbn.notification?.extras ?: return null
        val title = extras.getCharSequence(Notification.EXTRA_TITLE)?.toString().orEmpty()
        val text = extras.getCharSequence(Notification.EXTRA_TEXT)?.toString().orEmpty()
        val big = extras.getCharSequence(Notification.EXTRA_BIG_TEXT)?.toString().orEmpty()
        val now = System.currentTimeMillis() / 1000
        // Some Maps versions put the whole instruction in the big text and leave
        // the title as a summary, so try both shapes.
        val fromTitle = MapsNoticeParser.parse(title, text, now)
        if (fromTitle != null && fromTitle.isUseful) return fromTitle
        return MapsNoticeParser.parse(big, text, now) ?: fromTitle
    }

    companion object {
        private const val MAPS_PACKAGE = "com.google.android.apps.maps"
        private const val NAV_CHANNEL = "1_foreground_1"
        private const val NAVWATCH_APP = "NavWatch"

        /** Notification.EXTRA_BUILDER_APPLICATION_INFO (hidden in the SDK). */
        private const val EXTRA_APP_INFO = "android.appInfo"

        /** Notification.EXTRA_SUBSTITUTE_APP_NAME (hidden in the SDK). */
        private const val EXTRA_SUBST_NAME = "android.substName"

        /** True while the OS has this listener bound. Read by the Activity UI. */
        @Volatile
        var active = false
            private set

        /**
         * The bound listener, so WatchService can drive a full shade sync when
         * the link comes up and cancel a notification when a card is swiped on
         * the watch. Cleared on disconnect: calling into a dead service is not
         * meaningful.
         */
        @Volatile
        var instance: NavNotificationListener? = null
            private set
    }
}

package com.capp

import android.Manifest
import android.animation.LayoutTransition
import android.app.Activity
import android.bluetooth.BluetoothManager
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.text.TextUtils
import android.text.Editable
import android.text.InputType
import android.text.TextWatcher
import android.view.Gravity
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import com.capp.protocol.WifiNetwork
import com.capp.protocol.WifiProvStatus
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Connect / disconnect / sync time, Wi-Fi provisioning, and typing into the
 * watch's open field, plus a status line and log.
 *
 * Layout is one scrolling page of cards: nothing can fall off a small screen,
 * and the keyboard resize shrinks the page instead of hiding the fields.
 */
class MainActivity : Activity() {
    private lateinit var page: ScrollView
    private lateinit var toggle: Button
    private lateinit var syncButton: Button
    private lateinit var dot: View
    private lateinit var pillText: TextView
    private lateinit var logView: TextView
    private lateinit var logScroll: ScrollView
    private lateinit var logSummary: TextView
    private lateinit var logToggle: TextView
    private var logExpanded = false
    private lateinit var networkList: LinearLayout
    private lateinit var selectedView: TextView
    private lateinit var wifiStatusView: TextView
    private lateinit var scanButton: Button
    private lateinit var changeButton: Button
    private lateinit var networkScroll: ScrollView
    private lateinit var sendButton: Button
    private lateinit var passwordView: EditText
    private var selectedSsid = ""
    private var selectedSecured = true
    private var connectedSsid = ""
    private var wifiConnected = false
    private var wifiCollapsed = false
    private lateinit var typeView: EditText
    private lateinit var targetView: TextView
    private lateinit var typingCard: LinearLayout
    private lateinit var enterButton: Button
    private lateinit var cancelButton: Button
    private lateinit var navStatusView: TextView
    private lateinit var grantNotificationButton: Button
    private lateinit var testNavButton: Button
    private lateinit var stopNavButton: Button
    private var link: WatchLink? = null
    private var autoConnectAttempted = false
    private var connected = false

    /** The link lives in the holder; this adapter is what we unregister on stop. */
    private val statusListener: (WatchLink.Status, String) -> Unit = { status, detail ->
        val wasConnected = connected
        connected = status == WatchLink.Status.CONNECTED
        updateStatus(status)
        if (detail.isNotEmpty()) log(detail)
        // Pull a fresh list as soon as the watch is reachable, so the card is
        // populated without the user hunting for Scan.
        if (connected && !wasConnected) {
            selectedView.text = "Scanning the watch's radio…"
            link?.requestScan()
        }
    }

    /** Guards the text watcher while the app edits the field itself. */
    private var writingField = false
    private val clock = SimpleDateFormat("HH:mm:ss", Locale.US)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        setContentView(ScrollView(this).apply {
            page = this
            isFillViewport = true
            setBackgroundColor(color(R.color.bg))
            val content = LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(20), dp(18), dp(20), dp(18))
                // Cards that grow or shrink (Wi-Fi list, typing, the log) slide
                // the cards below them instead of making them jump.
                layoutTransition = smoothLayout()
                addView(buildHeader())
                addView(buildLinkCard())
                addView(buildNavCard())
                addView(buildWifiCard())
                addView(buildTypingCard())
                addView(buildLogCard())
            }
            addView(content)
            // targetSdk 37 draws edge to edge; without insets the title sits under
            // the status bar and the log under the nav bar.
            setOnApplyWindowInsetsListener { _, insets ->
                val top: Int
                val bottom: Int
                val left: Int
                val right: Int
                if (Build.VERSION.SDK_INT >= 30) {
                    val bars = insets.getInsets(
                        android.view.WindowInsets.Type.systemBars() or
                            android.view.WindowInsets.Type.displayCutout()
                    )
                    top = bars.top; bottom = bars.bottom; left = bars.left; right = bars.right
                } else {
                    @Suppress("DEPRECATION")
                    top = insets.systemWindowInsetTop
                    @Suppress("DEPRECATION")
                    bottom = insets.systemWindowInsetBottom
                    @Suppress("DEPRECATION")
                    left = insets.systemWindowInsetLeft
                    @Suppress("DEPRECATION")
                    right = insets.systemWindowInsetRight
                }
                content.setPadding(dp(20) + left, dp(18) + top, dp(20) + right, dp(18) + bottom)
                insets
            }
        })

        updateStatus(WatchLink.Status.IDLE)
        showNetworkMessage("Connect to the watch first")
    }

    override fun onStart() {
        super.onStart()
        // Bond results are handled inside WatchLink, so pairing finishes even
        // when this screen is not open.
        WatchLinkHolder.addStatusListener(statusListener)
        // The watch now asks the phone to type its Wi-Fi password (there is no
        // on-watch keyboard), so the link has to come up without a manual tap.
        if (!autoConnectAttempted) {
            autoConnectAttempted = true
            startLink()
        } else {
            // Returning to the app: reattach the callbacks the last detach dropped.
            attachLinkCallbacks()
        }
        refreshNavCard()
        requestOptionalPermissions()
        // A stop can arrive from the watch, so the card follows the session
        // rather than only this screen's own actions.
        NavSession.onChange = { runOnUiThread { refreshNavCard() } }
    }

    override fun onResume() {
        super.onResume()
        // Notification access is granted in system settings, outside this app, so
        // the card is re-read on return instead of only after our own request.
        refreshNavCard()
    }

    override fun onStop() {
        WatchLinkHolder.removeStatusListener(statusListener)
        // The Activity is going away; the service keeps the session, so drop the
        // UI-bound listener rather than letting it write to dead Views.
        NavSession.onChange = null
        // These close over Views: leaving them installed while the Activity is
        // backgrounded writes into a window that no longer exists.
        WatchLinkHolder.detachUiCallbacks()
        super.onStop()
    }

    override fun onDestroy() {
        // The service owns the link now; leaving it running is the point. Only a
        // link that exists without the service is ours to stop.
        if (!WatchService.running) {
            WatchLinkHolder.disconnect()
        }
        super.onDestroy()
    }

    // ---- layout ----

    private fun buildHeader(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(4), 0, 0, dp(16))
        addView(LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f)
            addView(TextView(this@MainActivity).apply {
                text = "CApp"
                textSize = 30f
                typeface = Typeface.create("sans-serif", Typeface.BOLD)
                letterSpacing = -0.03f
                setTextColor(color(R.color.text))
            })
            addView(TextView(this@MainActivity).apply {
                text = "Watch companion"
                textSize = 13f
                setTextColor(color(R.color.text_secondary))
                setPadding(0, dp(3), 0, 0)
            })
        })
        // Status lives in the header as a pill: one glance answers "is it linked?".
        addView(LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = getDrawable(R.drawable.bg_pill)
            setPadding(dp(12), dp(8), dp(14), dp(8))
            dot = View(this@MainActivity).apply {
                background = getDrawable(R.drawable.dot_status)
                layoutParams = LinearLayout.LayoutParams(dp(8), dp(8)).apply { rightMargin = dp(8) }
            }
            addView(dot)
            pillText = TextView(this@MainActivity).apply {
                textSize = 13f
                typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
                setTextColor(color(R.color.text))
            }
            addView(pillText)
        })
    }

    private fun buildLinkCard(): LinearLayout = card().apply {
        addView(sectionLabel("CONNECTION"))
        addView(LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            toggle = primaryButton("Connect").apply {
                layoutParams = LinearLayout.LayoutParams(0, dp(48), 1f).apply { rightMargin = dp(10) }
                setOnClickListener { if (connected) link?.stop() else startLink() }
            }
            addView(toggle)
            syncButton = secondaryButton("Sync time").apply {
                layoutParams = LinearLayout.LayoutParams(0, dp(48), 1f)
                setOnClickListener { link?.syncTime() }
            }
            addView(syncButton)
        })
    }

    /**
     * Navigation card. The watch cannot read Google Maps, so the phone does it
     * through a notification listener; this is where that access is granted and
     * where the live cue is shown, so the state is visible without the watch.
     */
    private fun buildNavCard(): LinearLayout = card().apply {
        addView(sectionLabel("NAVIGATION"))
        navStatusView = TextView(this@MainActivity).apply {
            textSize = 14f
            setTextColor(color(R.color.text_secondary))
            setPadding(dp(4), 0, dp(4), dp(10))
            text = "Reading Google Maps…"
        }
        addView(navStatusView)
        grantNotificationButton = primaryButton("Allow reading Maps").apply {
            layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, dp(48))
            setTextColor(color(R.color.on_accent))
            background = getDrawable(R.drawable.bg_btn_primary)
            setOnClickListener {
                startActivity(Intent(ACTION_NOTIFICATION_LISTENER_SETTINGS))
            }
        }
        addView(grantNotificationButton)
        // Only useful while a trip is live; shown by refreshNavCard once one is.
        stopNavButton = secondaryButton("Stop navigation").apply {
            layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, dp(44)).apply {
                topMargin = dp(8)
            }
            visibility = View.GONE
            setOnClickListener {
                // One shared path with the watch-side gesture, so both clear the
                // banner and return the watch to its clock face.
                WatchService.requestStopNavigation()
                log("Navigation stopped")
            }
        }
        addView(stopNavButton)
        // Proves the whole chain (BLE write -> state -> watch draws the cue)
        // without waiting for a trip or depending on Maps notifications, which
        // are a user-level setting CApp cannot change.
        testNavButton = secondaryButton("Test on watch").apply {
            layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, dp(44)).apply {
                topMargin = dp(8)
            }
            setOnClickListener {
                val l = link
                if (l == null || !connected) {
                    log("Connect to the watch first")
                    return@setOnClickListener
                }
                l.openApp("NavWatch")
                // A synthetic right turn in 180 m, held for a few seconds by the
                // service ticker, so the arrow and banner must appear if the
                // watch side works.
                NavSession.update(
                    com.capp.guidance.MapsNoticeParser.Cue(
                        turn = com.capp.protocol.TurnType.RIGHT,
                        distanceM = 180,
                        streetName = "Test Avenue",
                        etaEpochSeconds = System.currentTimeMillis() / 1000 + 300,
                        source = "CApp test button",
                    )
                )
                refreshNavCard()
                log("Test cue sent: turn right in 180 m")
            }
        }
        addView(testNavButton)
    }

    private fun buildWifiCard(): LinearLayout = card().apply {        addView(LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(sectionLabel("WI-FI").apply {
                layoutParams = LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f)
            })
            scanButton = secondaryButton("Scan").apply {
                textSize = 13f
                layoutParams = LinearLayout.LayoutParams(dp(88), dp(34))
                setPadding(0, 0, 0, 0)
                setOnClickListener {
                    selectedView.text = "Scanning the watch's radio…"
                    link?.requestScan()
                }
            }
            addView(scanButton)
            // Shown instead of Scan once the watch is on a network: expanding is
            // the only reason to look at the list again.
            changeButton = secondaryButton("Change").apply {
                textSize = 13f
                layoutParams = LinearLayout.LayoutParams(dp(88), dp(34))
                setPadding(0, 0, 0, 0)
                visibility = View.GONE
                setOnClickListener {
                    setWifiCollapsed(false)
                    selectedView.text = "Scanning the watch's radio…"
                    link?.requestScan()
                }
            }
            addView(changeButton)
        })
        selectedView = TextView(this@MainActivity).apply {
            textSize = 14f
            setTextColor(color(R.color.text_secondary))
            setPadding(dp(4), 0, dp(4), dp(10))
            text = "Connect to the watch first"
        }
        addView(selectedView)
        // The watch's Wi-Fi state is otherwise only visible in the log, and the
        // watch itself is usually on a wrist, not in view.
        wifiStatusView = TextView(this@MainActivity).apply {
            textSize = 13f
            setTextColor(color(R.color.text_secondary))
            setPadding(dp(4), 0, dp(4), dp(8))
            text = "Watch Wi-Fi: unknown"
        }
        addView(wifiStatusView)
        // The list is scanned by the watch, so every row is a network the
        // ESP32-S3 can actually join. Fixed height keeps the page on-screen.
        networkList = LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.VERTICAL
            background = getDrawable(R.drawable.bg_field)
            setPadding(dp(6), dp(6), dp(6), dp(6))
        }
        networkScroll = ScrollView(this@MainActivity).apply {
            layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, dp(132))
            isFillViewport = true
            addView(networkList)
        }
        addView(networkScroll)
        selectedSsid = ""
        passwordView = field("Wi-Fi password", masked = true).apply {
            visibility = View.GONE
        }
        addView(passwordView)
        sendButton = primaryButton("Send to watch").apply {
            layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, dp(48))
            visibility = View.GONE
            setOnClickListener { sendWifi() }
        }
        addView(sendButton)
    }


    private fun buildTypingCard(): LinearLayout = card().also { card ->
        typingCard = card
        card.addView(sectionLabel("TYPE ON WATCH"))
        targetView = TextView(this).apply {
            textSize = 14f
            setTextColor(color(R.color.text_secondary))
            setPadding(dp(4), 0, dp(4), dp(8))
            text = "No field open on the watch"
        }
        card.addView(targetView)
        typeView = field("Type here to type on the watch")
        card.addView(typeView)
        // Each edit is sent as an insert or backspace so the watch field mirrors
        // this one; the phone keyboard already has autocorrect and prediction.
        typeView.addTextChangedListener(object : TextWatcher {
            private var previous = ""
            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) = Unit
            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) = Unit
            override fun afterTextChanged(s: Editable?) {
                val current = s?.toString() ?: ""
                // setInputType() re-applies the text and fires this watcher even
                // though nothing was typed. Treating that as a mid-string edit
                // used to call backspace(0), which the protocol rejects with
                // require(count in 1..255) and killed the process.
                if (current == previous) return
                if (!writingField) {
                    if (current.length > previous.length && current.startsWith(previous)) {
                        link?.typeText(current.substring(previous.length))
                    } else if (current.length < previous.length) {
                        link?.backspace(previous.length - current.length)
                    } else {
                        // Mid-string edit: replace wholesale rather than guess.
                        link?.let { l ->
                            l.backspace(previous.length)
                            l.typeText(current)
                        }
                    }
                }
                previous = current
            }
        })
        card.addView(LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            enterButton = primaryButton("Enter on watch").apply {
                layoutParams = LinearLayout.LayoutParams(0, dp(48), 1f).apply { rightMargin = dp(10) }
                setOnClickListener { link?.submitRemoteInput() }
            }
            addView(enterButton)
            cancelButton = secondaryButton("Cancel").apply {
                layoutParams = LinearLayout.LayoutParams(0, dp(48), 1f)
                setOnClickListener {
                    link?.cancelRemoteInput()
                    clearField()
                }
            }
            addView(cancelButton)
        })
        setTypingActive(false, "", false)
        card
    }

    private fun buildLogCard(): LinearLayout = card().apply {
        // The log is for troubleshooting, so it stays folded to its newest line
        // until asked for, and the page stays about the watch.
        addView(LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(sectionLabel("ACTIVITY").apply {
                layoutParams = LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f)
            })
            logToggle = TextView(this@MainActivity).apply {
                textSize = 13f
                typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
                setTextColor(color(R.color.accent))
                setPadding(dp(12), 0, dp(4), dp(10))
                setOnClickListener { setLogExpanded(!logExpanded) }
            }
            addView(logToggle)
            setOnClickListener { setLogExpanded(!logExpanded) }
        })
        logSummary = TextView(this@MainActivity).apply {
            textSize = 12f
            typeface = Typeface.MONOSPACE
            setTextColor(color(R.color.text_secondary))
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.END
            setPadding(dp(4), 0, dp(4), 0)
            text = "Nothing yet"
        }
        addView(logSummary)
        logView = TextView(this@MainActivity).apply {
            textSize = 11.5f
            typeface = Typeface.MONOSPACE
            setTextColor(color(R.color.text_secondary))
            setLineSpacing(dp(2).toFloat(), 1f)
            setTextIsSelectable(true)
        }
        // A fixed window keeps the log from swallowing the page; it scrolls itself.
        logScroll = ScrollView(this@MainActivity).apply {
            background = getDrawable(R.drawable.bg_field)
            setPadding(dp(12), dp(10), dp(12), dp(10))
            layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, dp(112))
            addView(logView)
        }
        addView(logScroll)
        setLogExpanded(false)
    }

    private fun setLogExpanded(expanded: Boolean) {
        logExpanded = expanded
        logToggle.text = if (expanded) "Hide" else "Show"
        logSummary.visibility = if (expanded) View.GONE else View.VISIBLE
        logScroll.visibility = if (expanded) View.VISIBLE else View.GONE
        if (expanded) logScroll.post { logScroll.fullScroll(View.FOCUS_DOWN) }
    }

    /** Short fades and slides when a card's children appear, hide or resize. */
    private fun smoothLayout(): LayoutTransition = LayoutTransition().apply {
        enableTransitionType(LayoutTransition.CHANGING)
        setDuration(180L)
    }

    private fun card(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        background = getDrawable(R.drawable.bg_card)
        setPadding(dp(18), dp(14), dp(18), dp(16))
        layoutTransition = smoothLayout()
        layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { bottomMargin = dp(10) }
    }

    private fun sectionLabel(text: String): TextView = TextView(this).apply {
        this.text = text
        textSize = 11f
        letterSpacing = 0.12f
        typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
        setTextColor(color(R.color.text_secondary))
        setPadding(dp(4), 0, 0, dp(10))
    }

    private fun field(hintText: String, masked: Boolean = false): EditText = EditText(this).apply {
        hint = hintText
        textSize = 16f
        setTextColor(color(R.color.text))
        setHintTextColor(color(R.color.text_hint))
        background = getDrawable(R.drawable.bg_field)
        setPadding(dp(14), dp(10), dp(14), dp(10))
        inputType = if (masked) {
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
        } else {
            InputType.TYPE_CLASS_TEXT
        }
        isSingleLine = true
        layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { bottomMargin = dp(10) }
    }

    private fun primaryButton(text: String): Button = Button(this).apply {
        this.text = text
        textSize = 15f
        isAllCaps = false
        typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
        setTextColor(color(R.color.on_accent))
        background = getDrawable(R.drawable.bg_btn_primary)
        stateListAnimator = null
        minHeight = dp(48)
        minWidth = 0
        setPadding(dp(16), 0, dp(16), 0)
    }

    private fun secondaryButton(text: String): Button = Button(this).apply {
        this.text = text
        textSize = 15f
        isAllCaps = false
        typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
        setTextColor(color(R.color.text))
        background = getDrawable(R.drawable.bg_btn_secondary)
        stateListAnimator = null
        minHeight = dp(48)
        minWidth = 0
        setPadding(dp(16), 0, dp(16), 0)
    }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    private fun color(id: Int): Int = getColor(id)

    // ---- state ----

    private fun updateStatus(status: WatchLink.Status) {
        val tint = when (status) {
            WatchLink.Status.CONNECTED -> R.color.accent
            WatchLink.Status.SCANNING, WatchLink.Status.CONNECTING -> R.color.warn
            WatchLink.Status.RECONNECT_WAIT -> R.color.error
            WatchLink.Status.IDLE -> R.color.text_secondary
        }
        dot.backgroundTintList = ColorStateList.valueOf(color(tint))
        pillText.text = when (status) {
            WatchLink.Status.CONNECTED -> "Connected"
            WatchLink.Status.SCANNING -> "Scanning"
            WatchLink.Status.CONNECTING -> "Connecting"
            WatchLink.Status.RECONNECT_WAIT -> "Retrying"
            WatchLink.Status.IDLE -> "Idle"
        }
        toggle.text = if (connected) "Disconnect" else "Connect"
        syncButton.isEnabled = connected
        syncButton.alpha = if (connected) 1f else 0.45f
    }

    /** Dims the typing card until the watch actually opens a field. */
    private fun setTypingActive(active: Boolean, hint: String, masked: Boolean) {
        targetView.text = if (active) {
            hint.ifBlank { "Field open on the watch" }
        } else {
            "No field open on the watch"
        }
        typingCard.alpha = if (active) 1f else 0.55f
        typeView.isEnabled = active
        enterButton.isEnabled = active
        cancelButton.isEnabled = active
        val controlAlpha = if (active) 1f else 0.45f
        enterButton.alpha = controlAlpha
        cancelButton.alpha = controlAlpha
        if (active) {
            typeView.inputType = if (masked) {
                InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
            } else {
                InputType.TYPE_CLASS_TEXT
            }
            // The keyboard is about to cover the lower half, so bring the field up.
            page.post { page.smoothScrollTo(0, typingCard.top) }
        } else {
            clearField()
        }
    }

    /** Empties the mirror field without echoing backspaces to the watch. */
    private fun clearField() {
        writingField = true
        typeView.setText("")
        writingField = false
    }

    // ---- network picker ----

    /** Replaces the list with a single explanatory line (empty state). */
    private fun showNetworkMessage(text: String) {
        networkList.removeAllViews()
        networkList.addView(TextView(this).apply {
            this.text = text
            textSize = 13f
            setTextColor(color(R.color.text_hint))
            setPadding(dp(10), dp(10), dp(10), dp(10))
        })
    }

    private fun showNetworks(networks: List<WifiNetwork>) {
        networkList.removeAllViews()
        if (networks.isEmpty()) {
            showNetworkMessage("No networks found. Move closer to the router and tap Scan.")
            return
        }
        // The card header still says "Scanning…" otherwise, which reads as stuck.
        if (selectedSsid.isEmpty()) {
            selectedView.text = "${networks.size} networks found — tap one"
        }
        for (network in networks) {
            networkList.addView(networkRow(network))
        }
        // Keep the previous pick if it survived the rescan.
        if (selectedSsid.isNotEmpty()) {
            val match = networks.firstOrNull { it.ssid == selectedSsid }
            if (match == null) clearSelection() else applySelection(match)
        }
    }

    private fun networkRow(network: WifiNetwork): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        background = getDrawable(R.drawable.bg_row)
        setPadding(dp(10), dp(9), dp(10), dp(9))
        layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply {
            bottomMargin = dp(3)
        }
        isClickable = true
        isFocusable = true
        addView(TextView(this@MainActivity).apply {
            text = network.ssid
            textSize = 15f
            setTextColor(color(R.color.text))
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            layoutParams = LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f)
        })
        addView(TextView(this@MainActivity).apply {
            // Lock glyph next to the bars: the password field only matters when
            // the network actually needs one.
            text = (if (network.secured) "🔒 " else "") + signalBars(network.bars)
            textSize = 12f
            setTextColor(
                if (network.bars >= 3) color(R.color.accent) else color(R.color.text_secondary)
            )
            setPadding(dp(8), 0, dp(2), 0)
        })
        setOnClickListener {
            applySelection(network)
            log("Selected ${network.ssid}")
        }
    }

    private fun signalBars(bars: Int): String = buildString {
        for (i in 1..4) append(if (i <= bars) "▮" else "▯")
    }

    /** Highlights the chosen row and reveals the password field if needed. */
    private fun applySelection(network: WifiNetwork) {
        selectedSsid = network.ssid
        selectedSecured = network.secured
        selectedView.text = "Selected: ${network.ssid}"
        val needsPassword = network.secured
        passwordView.visibility = if (needsPassword) View.VISIBLE else View.GONE
        if (!needsPassword) passwordView.setText("")
        // Open networks still need the button; there is nothing to type.
        sendButton.visibility = View.VISIBLE
        for (i in 0 until networkList.childCount) {
            val row = networkList.getChildAt(i) as? LinearLayout ?: continue
            val label = row.getChildAt(0) as? TextView ?: continue
            row.setBackgroundResource(
                if (label.text.toString() == selectedSsid) R.drawable.bg_row_selected
                else R.drawable.bg_row
            )
        }
        if (needsPassword) {
            // requestRectangleOnScreen walks up to the scrolling parent, so the
            // field lands above the keyboard regardless of nesting depth.
            passwordView.post {
                passwordView.requestRectangleOnScreen(
                    android.graphics.Rect(0, 0, passwordView.width, passwordView.height + dp(96)),
                    true,
                )
            }
        }
    }

    private fun clearSelection() {
        selectedSsid = ""
        selectedView.text = "Pick a network from the watch's scan"
        passwordView.setText("")
        passwordView.visibility = View.GONE
        sendButton.visibility = View.GONE
    }

    private fun sendWifi() {
        val ssid = selectedSsid
        val password = passwordView.text.toString()
        if (ssid.isEmpty()) {
            log("Pick a network from the list first")
            return
        }
        // Report the truth: a null link used to log "Sent" while nothing went out.
        val l = link
        if (l == null) {
            log("Not connected; tap Connect first")
            return
        }
        try {
            l.sendWifiCredentials(ssid, password)
            log("Queued Wi-Fi for $ssid")
        } catch (e: IllegalArgumentException) {
            log("Wi-Fi credentials rejected: ${e.message}")
        }
    }

    // ---- link ----

    private fun requiredPermissions(): Array<String> =
        if (Build.VERSION.SDK_INT >= 31) {
            arrayOf(Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            arrayOf(Manifest.permission.ACCESS_FINE_LOCATION)
        }

    /**
     * Asks for the permissions that make guidance richer, separately from the
     * Bluetooth ones: a user who refuses location must still get a working link.
     *
     * Coarse location centres the watch's map. It is requested once and never
     * insisted on; without it the turn arrow and street name still arrive.
     */
    private fun requestOptionalPermissions() {
        val wanted = mutableListOf<String>()
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            wanted += Manifest.permission.POST_NOTIFICATIONS
        }
        if (Build.VERSION.SDK_INT >= 31 &&
            checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) != PackageManager.PERMISSION_GRANTED
        ) {
            wanted += Manifest.permission.ACCESS_COARSE_LOCATION
        }
        if (wanted.isNotEmpty()) {
            requestPermissions(wanted.toTypedArray(), REQ_OPTIONAL_PERMS)
        }
    }

    private fun startLink() {
        val missing = requiredPermissions().filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) {
            requestPermissions(missing.toTypedArray(), REQ_PERMS)
            return
        }
        val adapter = getSystemService(BluetoothManager::class.java)?.adapter
        if (adapter == null || !adapter.isEnabled) {
            log("Bluetooth is off")
            return
        }
        // The foreground service keeps the link alive once the screen goes off,
        // and starts the 1 Hz guidance ticker that writes STATE to the watch.
        WatchService.start(this)
        link = WatchLinkHolder.obtain(this, adapter)
        attachLinkCallbacks()
        if (connected) {
            log("Already connected")
            return
        }
        WatchLinkHolder.connect(this, adapter)
    }

    /** Installs the UI callbacks on the shared link; paired with detach in onStop. */
    private fun attachLinkCallbacks() {
        link = WatchLinkHolder.link
        WatchLinkHolder.attachUiCallbacks(
            onScanResult = { list ->
                showNetworks(list)
                if (list.isEmpty()) log("Scan found no networks")
                else log("Scan found ${list.size} network(s)")
            },
            onScanUnsupported = {
                showNetworkMessage("Update the watch firmware to scan for networks")
                log("The watch has no scan characteristic (FE0B)")
            },
            onScanFailed = { why ->
                showNetworkMessage(why)
                log(why)
            },
            onWifiStatus = { s ->
                renderWifiUi(s)
                log("Wi-Fi: ${wifiStatusText(s)}")
            },
            onWifiState = { s -> renderWifiPresence(s == WifiProvStatus.CONNECTED) },
            onWifiSsid = { ssid ->
                connectedSsid = ssid
                // The status read may land before the SSID; repaint once it does.
                if (wifiConnected) renderWifiPresence(true)
            },
            onInputTarget = { t -> setTypingActive(t.active, t.hint, t.masked) },
            onRouteStatus = { status ->
                if (status != com.capp.protocol.RouteStatus.OK) log("Route upload failed: $status")
            },
        )
    }

    private fun wifiStatusText(s: WifiProvStatus): String = when (s) {
        WifiProvStatus.ACCEPTED -> "credentials accepted"
        WifiProvStatus.CONNECTED -> "connected"
        WifiProvStatus.FAILED -> "could not connect"
        WifiProvStatus.REJECTED -> "rejected (bad SSID or password)"
    }

    /**
     * The nav card has two jobs: tell the user whether CApp may read Maps, and
     * show the cue that is currently being sent so a silent watch is debuggable
     * from the phone.
     */
    private fun refreshNavCard() {
        if (!::navStatusView.isInitialized) return
        val session = NavSession.active
        val notificationsBlocked = !mapsNotificationsEnabled()
        // Only a live trip can be stopped.
        stopNavButton.visibility = if (session != null) View.VISIBLE else View.GONE
        when {
            notificationsBlocked -> {
                // The listener is bound and looks healthy while Maps is
                // blocked, so without this line the failure is invisible.
                navStatusView.text = "Turn on Google Maps notifications — CApp cannot see the trip without them"
                navStatusView.setTextColor(color(R.color.error))
                grantNotificationButton.visibility = View.GONE
            }
            session != null -> {
                val distance = session.distanceM?.let { "${it} m" } ?: "now"
                val name = session.streetName.ifEmpty { "current road" }
                navStatusView.text = "${turnLabel(session.turn)} in $distance · $name"
                navStatusView.setTextColor(color(R.color.accent))
                grantNotificationButton.visibility = View.GONE
            }
            NavNotificationListener.active -> {
                navStatusView.text = "Ready — start navigation in Google Maps"
                navStatusView.setTextColor(color(R.color.text_secondary))
                grantNotificationButton.visibility = View.GONE
            }
            else -> {
                navStatusView.text = "CApp cannot read Google Maps yet"
                navStatusView.setTextColor(color(R.color.warn))
                grantNotificationButton.visibility = View.VISIBLE
            }
        }
    }

    /**
     * False when the user turned Maps' notifications off. A blocked app never
     * reaches a notification listener, and the failure is otherwise
     * indistinguishable from "not navigating yet".
     *
     * Post-notification is an appop, so this is readable for another package
     * without system permissions. Unknown states (older Android, an error) are
     * reported as enabled: a false warning would be worse than none.
     */
    private fun mapsNotificationsEnabled(): Boolean {
        val ops = getSystemService(android.app.AppOpsManager::class.java) ?: return true
        val uid = try {
            packageManager.getPackageUid(MAPS_PACKAGE, 0)
        } catch (e: PackageManager.NameNotFoundException) {
            return true
        }
        return if (Build.VERSION.SDK_INT >= 33) {
            try {
                ops.unsafeCheckOpNoThrow(
                    "android:post_notification", uid, MAPS_PACKAGE,
                ) != android.app.AppOpsManager.MODE_IGNORED
            } catch (e: SecurityException) {
                true
            }
        } else {
            // Before the POST_NOTIFICATION appop existed, Maps could not be
            // silenced per-app in the same way; assume it can post.
            true
        }
    }

    private fun turnLabel(turn: com.capp.protocol.TurnType): String = when (turn) {
        com.capp.protocol.TurnType.NONE -> "Go straight"
        com.capp.protocol.TurnType.SLIGHT_LEFT -> "Keep left"
        com.capp.protocol.TurnType.LEFT -> "Turn left"
        com.capp.protocol.TurnType.SHARP_LEFT -> "Sharp left"
        com.capp.protocol.TurnType.SLIGHT_RIGHT -> "Keep right"
        com.capp.protocol.TurnType.RIGHT -> "Turn right"
        com.capp.protocol.TurnType.SHARP_RIGHT -> "Sharp right"
        com.capp.protocol.TurnType.UTURN -> "Make a U-turn"
        com.capp.protocol.TurnType.ROUNDABOUT -> "Roundabout"
        com.capp.protocol.TurnType.ARRIVE -> "Arrive"
    }

    /**
     * Collapses the picker to a one-line summary once the watch is online. The
     * list, password field and Send button are only useful while choosing.
     */
    private fun setWifiCollapsed(collapsed: Boolean) {
        wifiCollapsed = collapsed
        scanButton.visibility = if (collapsed) View.GONE else View.VISIBLE
        changeButton.visibility = if (collapsed) View.VISIBLE else View.GONE
        selectedView.visibility = if (collapsed) View.GONE else View.VISIBLE
        networkScroll.visibility = if (collapsed) View.GONE else View.VISIBLE
        val hasSelection = selectedSsid.isNotEmpty()
        passwordView.visibility =
            if (!collapsed && hasSelection && selectedSecured) View.VISIBLE else View.GONE
        sendButton.visibility =
            if (!collapsed && hasSelection) View.VISIBLE else View.GONE
    }

    /** One place that turns "is the watch online" into the card. */
    private fun renderWifiPresence(connected: Boolean) {
        wifiConnected = connected
        if (connected) {
            wifiStatusView.text = if (connectedSsid.isNotEmpty()) {
                "Connected to $connectedSsid"
            } else {
                "Watch Wi-Fi: connected"
            }
            wifiStatusView.setTextColor(color(R.color.accent))
            setWifiCollapsed(true)
        } else {
            wifiStatusView.text = "Watch Wi-Fi: not connected"
            wifiStatusView.setTextColor(color(R.color.text_secondary))
            setWifiCollapsed(false)
        }
    }

    /** Notification states, where the codes describe the provisioning attempt. */
    private fun renderWifiUi(status: WifiProvStatus) {
        when (status) {
            WifiProvStatus.CONNECTED -> renderWifiPresence(true)
            WifiProvStatus.ACCEPTED -> {
                wifiConnected = false
                wifiStatusView.text = "Connecting…"
                wifiStatusView.setTextColor(color(R.color.warn))
                setWifiCollapsed(false)
            }
            WifiProvStatus.FAILED -> {
                wifiConnected = false
                wifiStatusView.text = "Watch Wi-Fi: could not connect"
                wifiStatusView.setTextColor(color(R.color.error))
                setWifiCollapsed(false)
            }
            WifiProvStatus.REJECTED -> {
                wifiConnected = false
                wifiStatusView.text = "Watch Wi-Fi: password rejected"
                wifiStatusView.setTextColor(color(R.color.error))
                setWifiCollapsed(false)
            }
        }
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQ_OPTIONAL_PERMS) {
            // Refusing these degrades the map, never the link.
            val granted = permissions.indices.count {
                grantResults.size > it && grantResults[it] == PackageManager.PERMISSION_GRANTED
            }
            log("Optional permissions granted: $granted/${permissions.size}")
            if (WatchService.running) {
                // The service read the permission set at startup, so restart it to
                // pick up a location grant given just now.
                WatchService.start(this)
            }
            return
        }
        if (requestCode == REQ_PERMS && grantResults.isNotEmpty() &&
            grantResults.all { it == PackageManager.PERMISSION_GRANTED }
        ) {
            startLink()
        } else if (requestCode == REQ_PERMS) {
            log("Bluetooth permission denied")
        }
    }

    private fun log(line: String) {
        logView.append("${clock.format(Date())}  $line\n")
        logSummary.text = line
        if (logExpanded) logScroll.post { logScroll.fullScroll(View.FOCUS_DOWN) }
    }

    private companion object {
        const val REQ_PERMS = 1
        const val REQ_OPTIONAL_PERMS = 2
        const val MAPS_PACKAGE = "com.google.android.apps.maps"
        const val ACTION_NOTIFICATION_LISTENER_SETTINGS =
            "android.settings.ACTION_NOTIFICATION_LISTENER_SETTINGS"
    }
}

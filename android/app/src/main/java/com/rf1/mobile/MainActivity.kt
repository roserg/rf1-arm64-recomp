package com.rf1.mobile

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.provider.DocumentsContract
import android.provider.Settings
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.PointerIcon
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import java.io.File
import kotlin.math.abs
import kotlin.math.round
import kotlin.math.sqrt

class MainActivity : Activity(), SurfaceHolder.Callback, SensorEventListener {

    companion object {
        private const val REQ_PICK_FOLDER = 1001
        private const val REQ_STORAGE_PERM = 1002
        private const val REQ_ALL_FILES = 1003

        private const val GYRO_OFF = 0
        private const val GYRO_ON = 1
        private const val GYRO_ADS = 2
    }

    private lateinit var rootLayout: FrameLayout
    private lateinit var surfaceView: SurfaceView
    private lateinit var setupOverlay: LinearLayout
    private lateinit var setupErrorText: TextView
    private lateinit var topPillsRow: LinearLayout
    private lateinit var gyroPillBtn: Button
    private lateinit var padToggleBtn: Button
    private lateinit var hudPillBtn: Button
    private lateinit var hudDrawerScroll: ScrollView
    private lateinit var hudDrawer: LinearLayout
    private lateinit var stickView: VirtualStickView
    private val touchOverlayViews = mutableListOf<View>()

    // HUD dynamic labels/containers
    private lateinit var hudFpsGpuText: TextView
    private lateinit var hudStatusText: TextView
    private lateinit var hudPadText: TextView
    private lateinit var hudMouseSensText: TextView
    private lateinit var hudLookSensText: TextView
    private lateinit var hudGyroSensText: TextView
    private lateinit var gyroOffBtn: Button
    private lateinit var gyroOnBtn: Button
    private lateinit var gyroAdsBtn: Button
    private lateinit var gyroInvYBtn: Button
    private lateinit var hudNoticeText: TextView
    private lateinit var hudDirLanText: TextView
    private lateinit var resRow: LinearLayout
    private lateinit var modRow: LinearLayout
    private lateinit var mapRow: LinearLayout

    private val handler = Handler(Looper.getMainLooper())
    private var hudRunnable: Runnable? = null

    private var started = false
    private var showControls = false
    private var showGamepad = false
    private var padUserOverride = false
    private var isCrouching = false
    private var cursorLocked = false
    private var inGameplay = false
    private var mouseActive = false
    private var mouseSens = 1.0f
    private var lookSens = 1.0f
    private var gyroMode = GYRO_OFF
    private var gyroSens = 1.0f
    private var gyroInvertY = false
    private var sensorManager: SensorManager? = null
    private var gyroSensor: Sensor? = null
    private var gravSensor: Sensor? = null
    private var gyroRegistered = false
    private var gyroLastTsNs = 0L
    private var gravX = 0f
    private var gravY = 9.81f
    private var gravZ = 0f
    private var hasGravity = false
    private var touchMouseMask = 0
    private var lastMouseButtons = 0
    // Captured touchpad (SOURCE_TOUCHPAD) per-pointer absolute -> relative delta tracking
    private val tpPrevPos = HashMap<Int, Pair<Float, Float>>()
    private var tpScrollAccum = 0f
    private var gameFolder = ""
    private var activeMod = ""
    private var queuedLevel = ""
    private var currentRes = "1280x800"
    private var deviceNativeW = 1920
    private var deviceNativeH = 1080
    private var deviceHalfW = 960
    private var deviceHalfH = 540

    // Physical BT/USB gamepad state
    private var physPadDetected = false
    private var physPadButtons = 0
    private var physLx = 0f
    private var physLy = 0f
    private var physRx = 0f
    private var physRy = 0f

    private fun dp(v: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    private fun roundedBg(color: Int, radiusDp: Int = 8, strokeColor: Int = 0, strokeDp: Int = 0): GradientDrawable =
        GradientDrawable().apply {
            setColor(color)
            cornerRadius = dp(radiusDp).toFloat()
            if (strokeDp > 0) setStroke(dp(strokeDp), strokeColor)
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        initGyroSensors()
        loadGyroConfig()
        updateDeviceMetrics()
        buildUi()
        updateGyroUi()
        applyImmersiveMode()
        tryAutoBootOrShowSetup()
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        updateDeviceMetrics()
        if (::resRow.isInitialized) {
            rebuildResolutionButtons()
        }
    }

    private fun updateDeviceMetrics() {
        val rawW: Int
        val rawH: Int
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val b = windowManager.maximumWindowMetrics.bounds
            rawW = b.width()
            rawH = b.height()
        } else {
            val dm = resources.displayMetrics
            rawW = dm.widthPixels
            rawH = dm.heightPixels
        }
        val lw = maxOf(rawW, rawH).coerceIn(640, 4096)
        val lh = minOf(rawW, rawH).coerceIn(480, 4096)
        deviceNativeW = lw
        deviceNativeH = lh
        deviceHalfW = ((lw / 2) and 1.inv()).coerceAtLeast(640)
        deviceHalfH = ((lh / 2) and 1.inv()).coerceAtLeast(480)
    }

    override fun onResume() {
        super.onResume()
        applyImmersiveMode()
        RfNative.setFocus(true)
        syncGyroRegistration(resumed = true)
        if (!started) {
            tryAutoBootOrShowSetup()
        }
    }

    override fun onPause() {
        super.onPause()
        syncGyroRegistration(resumed = false)
        releasePointerCaptureSafe()
        RfNative.setFocus(false)
    }

    override fun onDestroy() {
        super.onDestroy()
        syncGyroRegistration(resumed = false)
        hudRunnable?.let { handler.removeCallbacks(it) }
        hudRunnable = null
        releasePointerCaptureSafe()
        RfNative.stop()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            applyImmersiveMode()
            RfNative.setFocus(true)
        } else {
            releasePointerCaptureSafe()
            RfNative.setFocus(false)
        }
    }

    private fun applyImmersiveMode() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { c ->
                c.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                c.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    or View.SYSTEM_UI_FLAG_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                )
        }
    }

    private fun buildUi() {
        rootLayout = FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
            isMotionEventSplittingEnabled = true
        }

        surfaceView = SurfaceView(this).apply {
            isFocusable = true
            isFocusableInTouchMode = true
            holder.addCallback(this@MainActivity)
            setOnTouchListener { v, ev -> handleSurfaceTouch(v, ev) }
            setOnHoverListener { v, ev -> handleSurfaceHover(v, ev) }
            setOnGenericMotionListener { v, ev -> handleGenericMotion(v, ev) }
            setOnCapturedPointerListener { _, ev -> handleCapturedPointer(ev) }
        }
        rootLayout.addView(
            surfaceView,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)
        )

        buildTouchControlsOverlay()
        buildTopPills()
        buildHudDrawer()
        buildSetupOverlay()

        setContentView(rootLayout)
        surfaceView.requestFocus()
    }

    private fun buildSetupOverlay() {
        setupOverlay = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            setPadding(dp(28), dp(24), dp(28), dp(24))
            setBackgroundColor(Color.argb(235, 10, 12, 16))
            visibility = View.GONE
        }

        setupOverlay.addView(TextView(this).apply {
            text = "RED FACTION"
            setTextColor(Color.parseColor("#E52421"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 28f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
        })

        setupOverlay.addView(TextView(this).apply {
            text = "Android ARM64 Static Recompilation (GLES 3.0)"
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            gravity = Gravity.CENTER
            setPadding(0, dp(6), 0, dp(10))
        })

        val appExtPath = getExternalFilesDir(null)?.absolutePath ?: "/sdcard/Android/data/$packageName/files"
        setupOverlay.addView(TextView(this).apply {
            text = "Place RF.exe, *.vpp packs, and savegame/ in:\n" +
                "• /sdcard/Documents/Red Faction\n" +
                "• or $appExtPath"
            setTextColor(Color.parseColor("#A8B3C2"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            gravity = Gravity.CENTER
            setPadding(0, 0, 0, dp(14))
        })

        setupErrorText = TextView(this).apply {
            setTextColor(Color.parseColor("#FF6A5C"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            gravity = Gravity.CENTER
            visibility = View.GONE
            setPadding(0, 0, 0, dp(12))
        }
        setupOverlay.addView(setupErrorText)

        val btnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            btnRow.addView(makeActionButton("Grant All Files Access", Color.parseColor("#B8231D")) {
                requestAllFilesAccess()
            }.apply {
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT, dp(42)
                ).apply { rightMargin = dp(10) }
            })
        }

        btnRow.addView(makeActionButton("Select Game Folder", Color.parseColor("#B8231D")) {
            launchFolderPicker()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, dp(42)
            ).apply { rightMargin = dp(10) }
        })

        btnRow.addView(makeActionButton("Retry Auto-Detect", Color.parseColor("#2B3340")) {
            tryAutoBootOrShowSetup(showErrorIfMissing = true)
        }.apply {
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, dp(42)
            )
        })

        setupOverlay.addView(btnRow)
        rootLayout.addView(
            setupOverlay,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)
        )
    }

    private fun buildTopPills() {
        topPillsRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            visibility = View.GONE
        }

        gyroPillBtn = makePillButton("Gyro") {
            if (gyroSensor == null) {
                showNotice("No gyroscope sensor available on this device")
                return@makePillButton
            }
            gyroMode = (gyroMode + 1) % 3
            saveGyroConfig()
            updateGyroUi()
            syncGyroRegistration(resumed = true)
        }
        padToggleBtn = makePillButton("Pad") {
            padUserOverride = true
            setGamepadVisible(!showGamepad)
        }
        hudPillBtn = makePillButton("HUD | 0 FPS | 1280x800") {
            releasePointerCaptureSafe()
            refreshModsAndNet()
            setHudVisible(true)
        }

        if (gyroSensor != null) {
            topPillsRow.addView(gyroPillBtn, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, dp(30)
            ).apply { rightMargin = dp(8) })
        }
        topPillsRow.addView(padToggleBtn, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, dp(30)
        ).apply { rightMargin = dp(8) })
        topPillsRow.addView(hudPillBtn, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, dp(30)
        ))

        rootLayout.addView(
            topPillsRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END
            ).apply {
                topMargin = dp(10)
                rightMargin = dp(12)
            }
        )
    }

    private fun buildHudDrawer() {
        hudDrawerScroll = ScrollView(this).apply {
            visibility = View.GONE
            background = roundedBg(Color.argb(225, 16, 20, 28), 10, Color.argb(90, 255, 106, 61), 1)
        }

        hudDrawer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), dp(10), dp(12), dp(10))
        }

        hudDrawer.addView(TextView(this).apply {
            text = "Red Faction — Android ARM64 Static Recomp"
            setTextColor(Color.parseColor("#FF6A3D"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
            typeface = Typeface.DEFAULT_BOLD
        })

        hudFpsGpuText = TextView(this).apply {
            setTextColor(Color.parseColor("#E6EDF3"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            setPadding(0, dp(3), 0, 0)
        }
        hudDrawer.addView(hudFpsGpuText)

        hudStatusText = TextView(this).apply {
            setTextColor(Color.parseColor("#B8C4D0"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
        }
        hudDrawer.addView(hudStatusText)

        hudPadText = TextView(this).apply {
            setTextColor(Color.parseColor("#A0B0C0"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
        }
        hudDrawer.addView(hudPadText)

        hudDrawer.addView(TextView(this).apply {
            text = "KBM: Click to capture mouse (Alt / F1 releases) • Wheel switches weapon • ` opens console"
            setTextColor(Color.parseColor("#8B98A8"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
            setPadding(0, dp(2), 0, dp(6))
        })

        // Resolutions row
        resRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val resScroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            addView(resRow)
        }
        hudDrawer.addView(resScroll, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(6) })
        rebuildResolutionButtons()

        // Sensitivity row
        val sensRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        sensRow.addView(makeSmallLabel("Mouse: "))
        sensRow.addView(makeSmallBtn("-") {
            mouseSens = (round((mouseSens - 0.2f) * 10f) / 10f).coerceAtLeast(0.2f)
            RfNative.setSens(mouseSens, lookSens)
            updateSensLabels()
        })
        hudMouseSensText = makeSmallLabel(" 1.0x ", Color.parseColor("#FFB86C"))
        sensRow.addView(hudMouseSensText)
        sensRow.addView(makeSmallBtn("+") {
            mouseSens = (round((mouseSens + 0.2f) * 10f) / 10f).coerceAtMost(3.0f)
            RfNative.setSens(mouseSens, lookSens)
            updateSensLabels()
        })
        sensRow.addView(makeSmallLabel("   Stick/Touch: "))
        sensRow.addView(makeSmallBtn("-") {
            lookSens = (round((lookSens - 0.2f) * 10f) / 10f).coerceAtLeast(0.2f)
            RfNative.setSens(mouseSens, lookSens)
            updateSensLabels()
        })
        hudLookSensText = makeSmallLabel(" 1.0x ", Color.parseColor("#FFB86C"))
        sensRow.addView(hudLookSensText)
        sensRow.addView(makeSmallBtn("+") {
            lookSens = (round((lookSens + 0.2f) * 10f) / 10f).coerceAtMost(3.0f)
            RfNative.setSens(mouseSens, lookSens)
            updateSensLabels()
        })
        hudDrawer.addView(sensRow, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(4) })

        // Gyro aim row (Player-Space world yaw + pitch, works with touch & gamepad)
        val gyroRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        gyroRow.addView(makeSmallLabel("Gyro: "))
        gyroOffBtn = makeSmallBtn("OFF") {
            gyroMode = GYRO_OFF
            saveGyroConfig()
            updateGyroUi()
            syncGyroRegistration(resumed = true)
        }
        gyroOnBtn = makeSmallBtn("ON") {
            if (gyroSensor == null) {
                showNotice("No gyroscope sensor available on this device")
                return@makeSmallBtn
            }
            gyroMode = GYRO_ON
            saveGyroConfig()
            updateGyroUi()
            syncGyroRegistration(resumed = true)
        }
        gyroAdsBtn = makeSmallBtn("ADS/Fire") {
            if (gyroSensor == null) {
                showNotice("No gyroscope sensor available on this device")
                return@makeSmallBtn
            }
            gyroMode = GYRO_ADS
            saveGyroConfig()
            updateGyroUi()
            syncGyroRegistration(resumed = true)
        }
        gyroRow.addView(gyroOffBtn)
        gyroRow.addView(gyroOnBtn)
        gyroRow.addView(gyroAdsBtn)
        gyroRow.addView(makeSmallLabel("  Sens: "))
        gyroRow.addView(makeSmallBtn("-") {
            gyroSens = (round((gyroSens - 0.2f) * 10f) / 10f).coerceAtLeast(0.2f)
            saveGyroConfig()
            updateGyroUi()
        })
        hudGyroSensText = makeSmallLabel(" 1.0x ", Color.parseColor("#FFB86C"))
        gyroRow.addView(hudGyroSensText)
        gyroRow.addView(makeSmallBtn("+") {
            gyroSens = (round((gyroSens + 0.2f) * 10f) / 10f).coerceAtMost(4.0f)
            saveGyroConfig()
            updateGyroUi()
        })
        gyroInvYBtn = makeSmallBtn("Inv Y") {
            gyroInvertY = !gyroInvertY
            saveGyroConfig()
            updateGyroUi()
        }
        gyroRow.addView(gyroInvYBtn)
        hudDrawer.addView(HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            addView(gyroRow)
        }, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(4) })

        hudNoticeText = TextView(this).apply {
            setTextColor(Color.parseColor("#FFB86C"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
            visibility = View.GONE
        }
        hudDrawer.addView(hudNoticeText)

        hudDirLanText = TextView(this).apply {
            setTextColor(Color.parseColor("#8B98A8"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
            setPadding(0, dp(2), 0, dp(4))
        }
        hudDrawer.addView(hudDirLanText)

        // Mod selector row
        modRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        hudDrawer.addView(HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            addView(modRow)
        }, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(4) })

        // Custom maps row
        mapRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        hudDrawer.addView(HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            addView(mapRow)
        }, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(6) })

        // Bottom actions row
        val bottomRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        bottomRow.addView(makeHudActionBtn("QuickSave", Color.parseColor("#2B3340")) {
            pulseKey(KeyEvent.KEYCODE_F6)
            setHudVisible(false)
        })
        bottomRow.addView(makeHudActionBtn("QuickLoad", Color.parseColor("#2B3340")) {
            pulseKey(KeyEvent.KEYCODE_F9)
            setHudVisible(false)
        })
        bottomRow.addView(makeHudActionBtn("Select Folder", Color.parseColor("#B83227")) {
            launchFolderPicker()
        })
        bottomRow.addView(makeHudActionBtn("Hide HUD", Color.parseColor("#2B3340")) {
            setHudVisible(false)
        })
        hudDrawer.addView(bottomRow)

        hudDrawerScroll.addView(hudDrawer)
        rootLayout.addView(
            hudDrawerScroll,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END
            ).apply {
                topMargin = dp(12)
                rightMargin = dp(12)
            }
        )
    }

    private fun buildTouchControlsOverlay() {
        // Add each ergonomic touch control directly to rootLayout (NOT inside a full-screen
        // wrapper or rectangular grid) so empty space between buttons passes straight through
        // to surfaceView for smooth multi-touch camera look!
        touchOverlayViews.clear()

        fun circleBg(fill: Int, stroke: Int, strokeDp: Int = 1): GradientDrawable =
            GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                setColor(fill)
                setStroke(dp(strokeDp), stroke)
            }

        fun makeCircleBtn(
            label: String,
            sizeDp: Int,
            fillColor: Int,
            pressedColor: Int,
            strokeColor: Int,
            textColor: Int = Color.WHITE,
            textSp: Float = 11f,
            bold: Boolean = false,
            onState: (Boolean) -> Unit
        ): Button = Button(this).apply {
            text = label
            isAllCaps = false
            setTextColor(textColor)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, textSp)
            if (bold) typeface = Typeface.DEFAULT_BOLD
            background = circleBg(fillColor, strokeColor, 1)
            setPadding(0, 0, 0, 0)
            minWidth = 0
            minimumWidth = 0
            minHeight = 0
            minimumHeight = 0
            visibility = View.GONE
            setOnTouchListener { _, ev ->
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        background = circleBg(pressedColor, Color.argb(210, 255, 255, 255), 2)
                        onState(true)
                        true
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        background = circleBg(fillColor, strokeColor, 1)
                        onState(false)
                        true
                    }
                    else -> true
                }
            }
        }

        fun addOverlay(v: View, lp: FrameLayout.LayoutParams) {
            v.visibility = View.GONE
            rootLayout.addView(v, lp)
            touchOverlayViews.add(v)
        }

        val darkFill = Color.argb(118, 16, 20, 28)
        val darkPressed = Color.argb(185, 60, 74, 96)
        val ringSoft = Color.argb(105, 230, 237, 243)
        val fireFill = Color.argb(165, 184, 50, 39)
        val firePressed = Color.argb(225, 229, 64, 48)
        val fireRing = Color.argb(180, 255, 180, 165)

        // 1. Bottom-left: Movement Analog Stick (clean, no left FIRE button)
        stickView = VirtualStickView(this) { nx, ny ->
            RfNative.virtualPadState(0, nx, ny, 0f, 0f)
        }.apply {
            visibility = View.GONE
        }
        rootLayout.addView(
            stickView,
            FrameLayout.LayoutParams(dp(148), dp(148), Gravity.BOTTOM or Gravity.START).apply {
                leftMargin = dp(24)
                bottomMargin = dp(22)
            }
        )

        // 2. Top-center utility pills: ESC & LOG (keeps top-left health HUD & top-right ammo HUD clear)
        val topUtilRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            isMotionEventSplittingEnabled = true
        }
        topUtilRow.addView(makeTouchTapBtn("ESC", 46, 30, Color.argb(135, 16, 20, 28), Color.parseColor("#FFB86C")) { down ->
            RfNative.keyEvent(KeyEvent.KEYCODE_ESCAPE, down)
        }.apply {
            (layoutParams as LinearLayout.LayoutParams).leftMargin = 0
        })
        topUtilRow.addView(makeTouchTapBtn("LOG", 46, 30, Color.argb(135, 16, 20, 28), Color.parseColor("#E6EDF3")) { down ->
            RfNative.keyEvent(KeyEvent.KEYCODE_M, down)
        })
        addOverlay(
            topUtilRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.CENTER_HORIZONTAL
            ).apply {
                topMargin = dp(10)
            }
        )

        // 3. Top-right below bullets/ammo HUD: RLD, USE, ALT with generous spacing
        val screenShortPx = minOf(resources.displayMetrics.widthPixels, resources.displayMetrics.heightPixels)
        val belowAmmoTopPx = maxOf(dp(84), (screenShortPx * 0.21f).toInt())
        val topRightRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            isMotionEventSplittingEnabled = true
        }
        topRightRow.addView(
            makeCircleBtn("RLD", 48, darkFill, darkPressed, ringSoft, Color.parseColor("#E6EDF3"), 10f) { down ->
                RfNative.keyEvent(KeyEvent.KEYCODE_R, down)
            }.apply {
                visibility = View.VISIBLE
                layoutParams = LinearLayout.LayoutParams(dp(48), dp(48)).apply { rightMargin = dp(14) }
            }
        )
        topRightRow.addView(
            makeCircleBtn("USE", 48, darkFill, darkPressed, Color.argb(145, 102, 255, 136), Color.parseColor("#C8FACC"), 10f, bold = true) { down ->
                RfNative.keyEvent(KeyEvent.KEYCODE_E, down)
            }.apply {
                visibility = View.VISIBLE
                layoutParams = LinearLayout.LayoutParams(dp(48), dp(48)).apply { rightMargin = dp(14) }
            }
        )
        topRightRow.addView(
            makeCircleBtn("ALT", 48, darkFill, darkPressed, Color.argb(145, 255, 184, 108), Color.parseColor("#FFB86C"), 11f, bold = true) { down ->
                touchMouseMask = if (down) (touchMouseMask or 2) else (touchMouseMask and 2.inv())
                RfNative.mouseDelta(0, 0, touchMouseMask)
            }.apply {
                visibility = View.VISIBLE
                layoutParams = LinearLayout.LayoutParams(dp(48), dp(48))
            }
        )
        addOverlay(
            topRightRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END
            ).apply {
                topMargin = belowAmmoTopPx
                rightMargin = dp(18)
            }
        )

        // 4. Bottom-center compact weapon switcher bar (PUBG / CODM style)
        val weapBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            isMotionEventSplittingEnabled = true
        }
        weapBar.addView(makeTouchTapBtn("◀", 38, 32, Color.argb(125, 16, 20, 28), Color.parseColor("#E6EDF3")) { down ->
            if (down) RfNative.wheelEvent(-20f, 0f)
        }.apply {
            (layoutParams as LinearLayout.LayoutParams).leftMargin = 0
        })
        weapBar.addView(makeTouchTapBtn("WEAP ▶", 66, 32, Color.argb(125, 16, 20, 28), Color.parseColor("#E6EDF3")) { down ->
            if (down) RfNative.wheelEvent(20f, 0f)
        })
        weapBar.addView(makeTouchTapBtn("HOLST", 54, 32, Color.argb(125, 16, 20, 28), Color.parseColor("#B8C4D0")) { down ->
            RfNative.keyEvent(KeyEvent.KEYCODE_H, down)
        })
        addOverlay(
            weapBar,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
            ).apply {
                bottomMargin = dp(14)
            }
        )

        // 5. Bottom-right combat cluster: FIRE, JUMP, CRCH with wide ergonomic spacing
        // Primary FIRE (74dp crimson circle)
        addOverlay(
            makeCircleBtn("FIRE", 74, fireFill, firePressed, fireRing, Color.WHITE, 13f, bold = true) { down ->
                touchMouseMask = if (down) (touchMouseMask or 1) else (touchMouseMask and 1.inv())
                RfNative.mouseDelta(0, 0, touchMouseMask)
            },
            FrameLayout.LayoutParams(dp(74), dp(74), Gravity.BOTTOM or Gravity.END).apply {
                rightMargin = dp(26)
                bottomMargin = dp(54)
            }
        )

        // JUMP (56dp circle well above FIRE — 42dp open gap)
        addOverlay(
            makeCircleBtn("JUMP", 56, darkFill, darkPressed, ringSoft, Color.WHITE, 11f, bold = true) { down ->
                RfNative.keyEvent(KeyEvent.KEYCODE_SPACE, down)
            },
            FrameLayout.LayoutParams(dp(56), dp(56), Gravity.BOTTOM or Gravity.END).apply {
                rightMargin = dp(28)
                bottomMargin = dp(170)
            }
        )

        // CRCH (54dp toggle circle well to the left of FIRE — 42dp open gap)
        lateinit var crchBtn: Button
        crchBtn = Button(this).apply {
            text = "CRCH"
            isAllCaps = false
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
            background = circleBg(darkFill, ringSoft, 1)
            setPadding(0, 0, 0, 0)
            minWidth = 0
            minimumWidth = 0
            minHeight = 0
            minimumHeight = 0
            setOnTouchListener { _, ev ->
                if (ev.actionMasked == MotionEvent.ACTION_DOWN) {
                    isCrouching = !isCrouching
                    RfNative.keyEvent(KeyEvent.KEYCODE_C, isCrouching)
                    crchBtn.background = circleBg(
                        if (isCrouching) Color.argb(185, 184, 50, 39) else darkFill,
                        if (isCrouching) fireRing else ringSoft,
                        1
                    )
                }
                true
            }
        }
        addOverlay(
            crchBtn,
            FrameLayout.LayoutParams(dp(54), dp(54), Gravity.BOTTOM or Gravity.END).apply {
                rightMargin = dp(142)
                bottomMargin = dp(50)
            }
        )
    }

    private fun makeActionButton(label: String, bgColor: Int, onClick: () -> Unit): Button =
        Button(this).apply {
            text = label
            isAllCaps = false
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            background = roundedBg(bgColor, 8)
            setPadding(dp(16), 0, dp(16), 0)
            setOnClickListener { onClick() }
        }

    private fun makePillButton(label: String, onClick: () -> Unit): Button =
        Button(this).apply {
            text = label
            isAllCaps = false
            setTextColor(Color.parseColor("#E6EDF3"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            background = roundedBg(Color.argb(140, 16, 20, 28), 6)
            setPadding(dp(10), 0, dp(10), 0)
            minWidth = 0
            minimumWidth = 0
            setOnClickListener { onClick() }
        }

    private fun makeSmallLabel(txt: String, color: Int = Color.parseColor("#E6EDF3")): TextView =
        TextView(this).apply {
            text = txt
            setTextColor(color)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
        }

    private fun makeSmallBtn(label: String, bgColor: Int = Color.parseColor("#2B3340"), onClick: () -> Unit): Button =
        Button(this).apply {
            text = label
            isAllCaps = false
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
            background = roundedBg(bgColor, 5)
            setPadding(dp(8), 0, dp(8), 0)
            minWidth = dp(28)
            minimumWidth = dp(28)
            minHeight = dp(26)
            minimumHeight = dp(26)
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, dp(26)
            ).apply { rightMargin = dp(5) }
            setOnClickListener { onClick() }
        }

    private fun makeHudActionBtn(label: String, bgColor: Int, onClick: () -> Unit): Button =
        Button(this).apply {
            text = label
            isAllCaps = false
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            background = roundedBg(bgColor, 6)
            setPadding(dp(10), 0, dp(10), 0)
            minWidth = 0
            minimumWidth = 0
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, dp(30)
            ).apply { rightMargin = dp(6) }
            setOnClickListener { onClick() }
        }

    private fun makeTouchTapBtn(
        label: String, wDp: Int, hDp: Int, bgColor: Int, textColor: Int,
        bold: Boolean = false, onState: (Boolean) -> Unit
    ): Button = Button(this).apply {
        text = label
        isAllCaps = false
        setTextColor(textColor)
        setTextSize(TypedValue.COMPLEX_UNIT_SP, if (bold) 13f else 11f)
        if (bold) typeface = Typeface.DEFAULT_BOLD
        background = roundedBg(bgColor, 8)
        setPadding(0, 0, 0, 0)
        minWidth = 0
        minimumWidth = 0
        layoutParams = LinearLayout.LayoutParams(dp(wDp), dp(hDp)).apply {
            leftMargin = dp(6)
        }
        setOnTouchListener { _, ev ->
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> { onState(true); true }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> { onState(false); true }
                else -> true
            }
        }
    }

    private fun rebuildResolutionButtons() {
        resRow.removeAllViews()
        val presets = listOf(
            Triple("800x600", 800, 600),
            Triple("1280x960", 1280, 960),
            Triple("1600x1200", 1600, 1200),
            Triple("Native (${deviceNativeW}x${deviceNativeH})", deviceNativeW, deviceNativeH),
            Triple("Native/2 (${deviceHalfW}x${deviceHalfH})", deviceHalfW, deviceHalfH)
        )
        for ((btnLabel, w, h) in presets) {
            val resKey = "${w}x${h}"
            val active = (currentRes == resKey)
            resRow.addView(makeSmallBtn(btnLabel, if (active) Color.parseColor("#B83227") else Color.parseColor("#2B3340")) {
                RfNative.setResolution(w, h)
                currentRes = resKey
                showNotice("Render FBO set to $resKey (relaunch for full RF UI rescale)")
                rebuildResolutionButtons()
            })
        }
    }

    private fun refreshModsAndNet() {
        val ip = RfNative.getLanIp()
        hudDirLanText.text = "Game dir: $gameFolder  |  LAN IP: ${ip.ifEmpty { "offline" }}"
        activeMod = RfNative.getMod()

        modRow.removeAllViews()
        modRow.addView(makeSmallLabel("Mod: "))
        modRow.addView(makeSmallBtn("Base", if (activeMod.isEmpty()) Color.parseColor("#B83227") else Color.parseColor("#2B3340")) {
            RfNative.setMod("")
            activeMod = ""
            showNotice("Mod set to Base — reopen app to apply")
            refreshModsAndNet()
        })
        val mods = RfNative.listMods().trim().split('\n').filter { it.isNotEmpty() }
        if (mods.isEmpty()) {
            modRow.addView(makeSmallLabel("(put mods in mods/<name>/)", Color.parseColor("#6E7B8B")))
        } else {
            for (m in mods.take(6)) {
                modRow.addView(makeSmallBtn(m, if (activeMod == m) Color.parseColor("#B83227") else Color.parseColor("#2B3340")) {
                    RfNative.setMod(m)
                    activeMod = m
                    showNotice("Mod '$m' selected — reopen app to apply")
                    refreshModsAndNet()
                })
            }
        }

        mapRow.removeAllViews()
        mapRow.addView(makeSmallLabel("Maps: "))
        val maps = RfNative.listCustomLevels().trim().split('\n').filter { it.isNotEmpty() }
        if (maps.isEmpty()) {
            mapRow.addView(makeSmallLabel("(put .rfl/.vpp in user_maps/single or multi)", Color.parseColor("#6E7B8B")))
        } else {
            for (lvl in maps.take(6)) {
                val shortName = lvl.replace(Regex("\\.rfl$", RegexOption.IGNORE_CASE), "")
                mapRow.addView(makeSmallBtn(shortName, if (queuedLevel == lvl) Color.parseColor("#B83227") else Color.parseColor("#2B3340")) {
                    RfNative.setLaunchLevel(lvl)
                    queuedLevel = lvl
                    showNotice("Queued '$lvl' — reopen app to launch directly")
                    refreshModsAndNet()
                })
            }
        }
    }

    private fun updateSensLabels() {
        hudMouseSensText.text = " %.1fx ".format(mouseSens)
        hudLookSensText.text = " %.1fx ".format(lookSens)
    }

    // ---- Player-Space Gyroscope Aiming ----

    private fun initGyroSensors() {
        val sm = getSystemService(Context.SENSOR_SERVICE) as? SensorManager ?: return
        sensorManager = sm
        gyroSensor = sm.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
            ?: sm.getDefaultSensor(Sensor.TYPE_GYROSCOPE_UNCALIBRATED)
        gravSensor = sm.getDefaultSensor(Sensor.TYPE_GRAVITY)
            ?: sm.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)
    }

    private fun gyroConfigFile(): File = File(filesDir, "rf_gyro.txt")

    private fun loadGyroConfig() {
        val f = gyroConfigFile()
        if (!f.isFile) return
        try {
            val parts = f.readText().trim().split(Regex("\\s+"))
            if (parts.isNotEmpty()) {
                gyroMode = parts[0].toIntOrNull()?.coerceIn(GYRO_OFF, GYRO_ADS) ?: GYRO_OFF
            }
            if (parts.size >= 2) {
                gyroSens = parts[1].toFloatOrNull()?.coerceIn(0.2f, 4.0f) ?: 1.0f
            }
            if (parts.size >= 3) {
                gyroInvertY = parts[2] == "1"
            }
            if (gyroSensor == null) gyroMode = GYRO_OFF
        } catch (_: Exception) {
        }
    }

    private fun saveGyroConfig() {
        try {
            gyroConfigFile().writeText("$gyroMode ${"%.1f".format(java.util.Locale.US, gyroSens)} ${if (gyroInvertY) 1 else 0}\n")
        } catch (_: Exception) {
        }
    }

    private fun updateGyroUi() {
        if (::gyroPillBtn.isInitialized) {
            gyroPillBtn.text = when (gyroMode) {
                GYRO_ON -> "Gyro: ON"
                GYRO_ADS -> "Gyro: ADS"
                else -> "Gyro: OFF"
            }
            gyroPillBtn.background = roundedBg(
                if (gyroMode != GYRO_OFF) Color.argb(180, 184, 50, 39) else Color.argb(140, 16, 20, 28), 6
            )
        }
        val activeCol = Color.parseColor("#B83227")
        val idleCol = Color.parseColor("#2B3340")
        if (::gyroOffBtn.isInitialized) {
            gyroOffBtn.background = roundedBg(if (gyroMode == GYRO_OFF) activeCol else idleCol, 5)
            gyroOnBtn.background = roundedBg(if (gyroMode == GYRO_ON) activeCol else idleCol, 5)
            gyroAdsBtn.background = roundedBg(if (gyroMode == GYRO_ADS) activeCol else idleCol, 5)
            hudGyroSensText.text = " %.1fx ".format(gyroSens)
            gyroInvYBtn.background = roundedBg(if (gyroInvertY) activeCol else idleCol, 5)
        }
    }

    private fun syncGyroRegistration(resumed: Boolean) {
        val sm = sensorManager ?: return
        val want = resumed && gyroMode != GYRO_OFF && gyroSensor != null
        if (want && !gyroRegistered) {
            gyroLastTsNs = 0L
            hasGravity = false
            val rateUs = SensorManager.SENSOR_DELAY_GAME
            sm.registerListener(this, gyroSensor, rateUs)
            gravSensor?.let { sm.registerListener(this, it, SensorManager.SENSOR_DELAY_GAME) }
            gyroRegistered = true
        } else if (!want && gyroRegistered) {
            sm.unregisterListener(this)
            gyroRegistered = false
            gyroLastTsNs = 0L
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {}

    override fun onSensorChanged(event: SensorEvent) {
        val stype = event.sensor.type
        if (stype == Sensor.TYPE_GRAVITY || stype == Sensor.TYPE_ACCELEROMETER) {
            if (stype == Sensor.TYPE_GRAVITY) {
                gravX = event.values[0]
                gravY = event.values[1]
                gravZ = event.values[2]
            } else {
                // Simple low-pass filter when falling back to raw accelerometer
                val alpha = 0.85f
                if (!hasGravity) {
                    gravX = event.values[0]
                    gravY = event.values[1]
                    gravZ = event.values[2]
                } else {
                    gravX = alpha * gravX + (1f - alpha) * event.values[0]
                    gravY = alpha * gravY + (1f - alpha) * event.values[1]
                    gravZ = alpha * gravZ + (1f - alpha) * event.values[2]
                }
            }
            hasGravity = true
            return
        }

        if (stype != Sensor.TYPE_GYROSCOPE && stype != Sensor.TYPE_GYROSCOPE_UNCALIBRATED) return

        val ts = event.timestamp
        if (gyroLastTsNs == 0L) {
            gyroLastTsNs = ts
            return
        }
        val dt = ((ts - gyroLastTsNs) * 1e-9f).coerceIn(0.001f, 0.05f)
        gyroLastTsNs = ts

        if (!started || showControls || !inGameplay || gyroMode == GYRO_OFF) return

        if (gyroMode == GYRO_ADS) {
            val adsOrFireHeld =
                (touchMouseMask and 3) != 0 ||
                (lastMouseButtons and (MotionEvent.BUTTON_PRIMARY or MotionEvent.BUTTON_SECONDARY)) != 0 ||
                (physPadButtons and (RfNative.PAD_L or RfNative.PAD_ZL or RfNative.PAD_ZR)) != 0
            if (!adsOrFireHeld) return
        }

        val rx = event.values[0]
        val ry = event.values[1]
        val rz = event.values[2]

        // Rotate raw sensor axes into screen-aligned right-handed frame:
        // +sx = screen right, +sy = screen up, +sz = out of screen toward user
        val rot = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display?.rotation ?: Surface.ROTATION_0
        } else {
            @Suppress("DEPRECATION")
            windowManager.defaultDisplay.rotation
        }
        val sx: Float
        val sy: Float
        val sz: Float
        val gsx: Float
        val gsy: Float
        val gsz: Float
        when (rot) {
            Surface.ROTATION_90 -> {
                sx = -ry; sy = rx; sz = rz
                gsx = -gravY; gsy = gravX; gsz = gravZ
            }
            Surface.ROTATION_180 -> {
                sx = -rx; sy = -ry; sz = rz
                gsx = -gravX; gsy = -gravY; gsz = gravZ
            }
            Surface.ROTATION_270 -> {
                sx = ry; sy = -rx; sz = rz
                gsx = gravY; gsy = -gravX; gsz = gravZ
            }
            else -> {
                sx = rx; sy = ry; sz = rz
                gsx = gravX; gsy = gravY; gsz = gravZ
            }
        }

        // Player-Space world-vertical yaw (projects gyro onto world UP from gravity so
        // turning left/right works naturally at any holding angle, upright or flat!)
        var ux = 0f
        var uy = 1f
        var uz = 0f
        if (hasGravity) {
            val gLen = sqrt(gsx * gsx + gsy * gsy + gsz * gsz)
            if (gLen > 1.0f) {
                ux = gsx / gLen
                uy = gsy / gLen
                uz = gsz / gLen
            }
        }
        val worldYaw = sx * ux + sy * uy + sz * uz
        val pitchRate = sx

        // Soft tremor deadzone (0.015 rad/s) so crosshair stays rock-steady when held still
        val dz = 0.015f
        val yawClean = when {
            worldYaw > dz -> worldYaw - dz
            worldYaw < -dz -> worldYaw + dz
            else -> 0f
        }
        val pitchClean = when {
            pitchRate > dz -> pitchRate - dz
            pitchRate < -dz -> pitchRate + dz
            else -> 0f
        }

        val dx = -yawClean * dt * 650f * gyroSens
        val dy = -pitchClean * dt * 550f * gyroSens * (if (gyroInvertY) -1f else 1f)
        if (dx != 0f || dy != 0f) {
            RfNative.gyroDelta(dx, dy)
        }
    }

    private fun showNotice(msg: String) {
        hudNoticeText.text = msg
        hudNoticeText.visibility = View.VISIBLE
    }

    private fun setHudVisible(visible: Boolean) {
        showControls = visible
        hudDrawerScroll.visibility = if (visible) View.VISIBLE else View.GONE
        topPillsRow.visibility = if (!visible && started) View.VISIBLE else View.GONE
        updateSystemPointerIcon()
    }

    private fun setGamepadVisible(visible: Boolean) {
        showGamepad = visible
        val vis = if (visible && started) View.VISIBLE else View.GONE
        stickView.visibility = vis
        for (v in touchOverlayViews) {
            v.visibility = vis
        }
        padToggleBtn.text = if (visible) "Pad: ON" else "Pad"
        padToggleBtn.background = roundedBg(
            if (visible) Color.argb(180, 184, 50, 39) else Color.argb(140, 16, 20, 28), 6
        )
        if (!visible) {
            stickView.reset()
            touchMouseMask = 0
            RfNative.virtualPadState(0, 0f, 0f, 0f, 0f)
        }
    }

    private fun pulseKey(keyCode: Int) {
        RfNative.keyEvent(keyCode, true)
        handler.postDelayed({ RfNative.keyEvent(keyCode, false) }, 100L)
    }

    // ---- Storage & Game Folder Discovery ----

    private fun isReadableFile(f: File): Boolean {
        if (!f.isFile || !f.canRead()) return false
        return try {
            f.inputStream().use { it.read() >= 0 }
        } catch (_: Exception) {
            false
        }
    }

    private fun hasRfExe(dir: File): Boolean =
        isReadableFile(File(dir, "RF.exe")) || isReadableFile(File(dir, "rf.exe"))

    private fun savedGameDirFile(): File = File(filesDir, "rf_game_dir.txt")

    private fun findAutoGameDir(): String {
        val candidates = mutableListOf<File>()
        val cfg = savedGameDirFile()
        if (cfg.isFile) {
            val saved = cfg.readText().trim()
            if (saved.isNotEmpty()) candidates.add(File(saved))
        }
        val ext = Environment.getExternalStorageDirectory()
        candidates.add(File(ext, "Documents/Red Faction"))
        candidates.add(File(ext, "Red Faction"))
        getExternalFilesDir(null)?.let { candidates.add(it) }

        for (dir in candidates) {
            if (dir.isDirectory && hasRfExe(dir)) {
                return dir.absolutePath
            }
        }
        return ""
    }

    private fun tryAutoBootOrShowSetup(showErrorIfMissing: Boolean = false) {
        if (started) return
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            if (checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(
                    arrayOf(Manifest.permission.READ_EXTERNAL_STORAGE, Manifest.permission.WRITE_EXTERNAL_STORAGE),
                    REQ_STORAGE_PERM
                )
            }
        }
        val found = findAutoGameDir()
        if (found.isNotEmpty()) {
            bootRuntime(found)
        } else {
            setupOverlay.visibility = View.VISIBLE
            if (showErrorIfMissing) {
                val permHint = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
                    " (Grant All Files Access first to read /sdcard/Documents/Red Faction)"
                } else ""
                setupErrorText.text = "RF.exe not found yet.$permHint"
                setupErrorText.visibility = View.VISIBLE
            }
        }
    }

    private fun requestAllFilesAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                val intent = Intent(
                    Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:$packageName")
                )
                startActivityForResult(intent, REQ_ALL_FILES)
            } catch (_: Exception) {
                startActivityForResult(Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION), REQ_ALL_FILES)
            }
        }
    }

    private fun launchFolderPicker() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
        startActivityForResult(intent, REQ_PICK_FOLDER)
    }

    private fun resolveTreeUriToPath(treeUri: Uri): String? {
        val docId = DocumentsContract.getTreeDocumentId(treeUri) ?: return null
        val parts = docId.split(":")
        if (parts.isEmpty()) return null
        val type = parts[0]
        val rel = if (parts.size > 1) parts[1] else ""
        return if (type.equals("primary", ignoreCase = true)) {
            val base = Environment.getExternalStorageDirectory().absolutePath
            if (rel.isEmpty()) base else "$base/$rel"
        } else {
            "/storage/$type/$rel"
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQ_ALL_FILES) {
            tryAutoBootOrShowSetup(showErrorIfMissing = true)
        } else if (requestCode == REQ_PICK_FOLDER && resultCode == RESULT_OK) {
            val uri = data?.data ?: return
            val path = resolveTreeUriToPath(uri)
            if (path != null && hasRfExe(File(path))) {
                savedGameDirFile().writeText(path)
                if (started) {
                    gameFolder = path
                    showNotice("Folder saved! Relaunch app to load the new folder.")
                } else {
                    bootRuntime(path)
                }
            } else {
                val msg = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
                    "Cannot read RF.exe in ${path ?: uri}. Please tap 'Grant All Files Access' first."
                } else {
                    "RF.exe not found in ${path ?: uri}."
                }
                if (started) showNotice(msg) else {
                    setupErrorText.text = msg
                    setupErrorText.visibility = View.VISIBLE
                }
            }
        }
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQ_STORAGE_PERM) {
            tryAutoBootOrShowSetup()
        }
    }

    private fun bootRuntime(dir: String) {
        gameFolder = dir
        setupOverlay.visibility = View.GONE
        updateDeviceMetrics()
        val rc = RfNative.start(filesDir.absolutePath, dir, deviceHalfW, deviceHalfH)
        started = rc > 0
        RfNative.setSens(mouseSens, lookSens)
        topPillsRow.visibility = View.VISIBLE
        currentRes = RfNative.getResolution()
        rebuildResolutionButtons()
        refreshModsAndNet()
        startHudPolling()
        surfaceView.requestFocus()
    }

    private fun startHudPolling() {
        if (hudRunnable != null) return
        val r = object : Runnable {
            override fun run() {
                if (started) {
                    pollRuntimeState()
                }
                handler.postDelayed(this, 100L)
            }
        }
        hudRunnable = r
        handler.post(r)
    }

    private fun pollRuntimeState() {
        if (RfNative.isExited()) {
            finishAffinity()
            return
        }
        val fps = RfNative.fps()
        val res = RfNative.getResolution()
        if (res != currentRes) {
            currentRes = res
            rebuildResolutionButtons()
        }
        hudPillBtn.text = "HUD | %.0f FPS | %s".format(fps, currentRes)
        if (showControls) {
            hudFpsGpuText.text = "Game FPS: %.1f  |  %s  |  %s".format(fps, currentRes, RfNative.gpuInfo())
            hudStatusText.text = RfNative.statusText()
            hudPadText.text = if (physPadDetected) "Controller: Connected (BT/USB Gamepad)" else "Controller: Ready (BT/USB Gamepad)"
            hudPadText.setTextColor(if (physPadDetected) Color.parseColor("#66FF88") else Color.parseColor("#A0B0C0"))
        }

        val mstate = RfNative.pollMouseState()
        val wantLock = (mstate and 1) != 0
        val inGame = (mstate and 2) != 0
        val mAct = (mstate and 4) != 0
        inGameplay = inGame
        mouseActive = mAct

        if (wantLock && !showControls && !surfaceView.hasPointerCapture()) {
            requestPointerCaptureSafe()
        } else if ((!wantLock || showControls) && surfaceView.hasPointerCapture()) {
            releasePointerCaptureSafe()
        }
        cursorLocked = surfaceView.hasPointerCapture()

        if (!padUserOverride) {
            val wantPad = inGame && !cursorLocked && !mouseActive && !physPadDetected
            if (wantPad != showGamepad) {
                setGamepadVisible(wantPad)
            }
        }
        updateSystemPointerIcon()
    }

    private fun requestPointerCaptureSafe() {
        if (!started || showControls) return
        surfaceView.requestFocus()
        surfaceView.requestPointerCapture()
        cursorLocked = true
        tpPrevPos.clear()
        tpScrollAccum = 0f
        RfNative.setCursorLocked(true)
        if (showGamepad && !padUserOverride) {
            setGamepadVisible(false)
        }
    }

    private fun releasePointerCaptureSafe() {
        if (surfaceView.hasPointerCapture()) {
            surfaceView.releasePointerCapture()
        }
        cursorLocked = false
        tpPrevPos.clear()
        tpScrollAccum = 0f
        RfNative.setCursorLocked(false)
    }

    private fun updateSystemPointerIcon() {
        val hideSysCursor = started && !showControls && mouseActive
        surfaceView.pointerIcon = PointerIcon.getSystemIcon(
            this,
            if (hideSysCursor) PointerIcon.TYPE_NULL else PointerIcon.TYPE_ARROW
        )
    }

    // ---- SurfaceHolder.Callback ----

    override fun surfaceCreated(holder: SurfaceHolder) {
        val f = holder.surfaceFrame
        RfNative.surfaceCreated(holder.surface, f.width(), f.height())
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        RfNative.surfaceChanged(width, height)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        RfNative.surfaceDestroyed()
    }

    // ---- Touch / Mouse / Pointer Capture / Gamepad Input ----

    private fun isMouseSource(ev: MotionEvent): Boolean {
        val tool = if (ev.pointerCount > 0) ev.getToolType(0) else MotionEvent.TOOL_TYPE_UNKNOWN
        return tool == MotionEvent.TOOL_TYPE_MOUSE ||
            (ev.source and InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE
    }

    private fun syncMouseButtons(ev: MotionEvent, x: Float, y: Float, areaW: Float, areaH: Float) {
        val cur = ev.buttonState
        val changed = cur xor lastMouseButtons
        if (changed != 0) {
            val map = arrayOf(
                MotionEvent.BUTTON_PRIMARY to 1,
                MotionEvent.BUTTON_SECONDARY to 2,
                MotionEvent.BUTTON_TERTIARY to 3,
                MotionEvent.BUTTON_BACK to 4,
                MotionEvent.BUTTON_FORWARD to 5
            )
            for ((mask, btn) in map) {
                if ((changed and mask) != 0) {
                    val down = (cur and mask) != 0
                    val locked = RfNative.mouseEvent(
                        if (down) 1 else 2, btn, x, y, 0f, 0f, false, areaW, areaH
                    )
                    if (locked && !surfaceView.hasPointerCapture()) requestPointerCaptureSafe()
                }
            }
            lastMouseButtons = cur
        }
    }

    private fun handleSurfaceHover(v: View, ev: MotionEvent): Boolean {
        if (!started || showControls) return false
        if (ev.actionMasked == MotionEvent.ACTION_HOVER_MOVE) {
            mouseActive = true
            updateSystemPointerIcon()
            val locked = RfNative.mouseEvent(
                3, 0, ev.x, ev.y, 0f, 0f, false, v.width.toFloat(), v.height.toFloat()
            )
            if (locked && !surfaceView.hasPointerCapture()) requestPointerCaptureSafe()
            return true
        }
        return false
    }

    private fun handleCapturedPointer(ev: MotionEvent): Boolean {
        if (!started || showControls) return false
        val aw = surfaceView.width.toFloat().coerceAtLeast(1f)
        val ah = surfaceView.height.toFloat().coerceAtLeast(1f)

        val isRelativeMouse =
            (ev.source and InputDevice.SOURCE_MOUSE_RELATIVE) == InputDevice.SOURCE_MOUSE_RELATIVE

        if (isRelativeMouse) {
            when (ev.actionMasked) {
                MotionEvent.ACTION_MOVE -> {
                    val dx = ev.x
                    val dy = ev.y
                    if (dx != 0f || dy != 0f) {
                        RfNative.mouseEvent(3, 0, 0f, 0f, dx, dy, true, aw, ah)
                    }
                    syncMouseButtons(ev, 0f, 0f, aw, ah)
                    return true
                }
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP,
                MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> {
                    syncMouseButtons(ev, 0f, 0f, aw, ah)
                    return true
                }
                MotionEvent.ACTION_SCROLL -> {
                    val vscroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
                    val hscroll = ev.getAxisValue(MotionEvent.AXIS_HSCROLL)
                    if (abs(vscroll) > 0.01f || abs(hscroll) > 0.01f) {
                        RfNative.wheelEvent(-vscroll * 15f, hscroll * 15f)
                    }
                    return true
                }
            }
            return true
        }

        // Captured touchpad / trackpad (SOURCE_TOUCHPAD): Android reports raw absolute finger
        // coordinates in ev.x/ev.y instead of relative deltas -> compute per-finger deltas cleanly!
        // On portrait-native tablets (e.g. Galaxy Tab S7 Book Cover Keyboard), raw touchpad axes
        // remain in natural portrait orientation (rngX < rngY) while the app runs in landscape
        // (aw > ah) -> rotate deltas by display.rotation so X/Y match the screen orientation.
        val rangeX = ev.device?.getMotionRange(MotionEvent.AXIS_X, ev.source)?.range
            ?.takeIf { it > 10f } ?: aw
        val rangeY = ev.device?.getMotionRange(MotionEvent.AXIS_Y, ev.source)?.range
            ?.takeIf { it > 10f } ?: ah
        val needsRotation = (rangeX < rangeY) != (aw < ah)
        val dispRot = if (needsRotation) {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                display?.rotation ?: Surface.ROTATION_90
            } else {
                @Suppress("DEPRECATION")
                windowManager.defaultDisplay.rotation
            }
        } else {
            Surface.ROTATION_0
        }

        fun rotateDelta(rawDx: Float, rawDy: Float): Pair<Float, Float> = when (dispRot) {
            Surface.ROTATION_90 -> Pair(rawDy, -rawDx)
            Surface.ROTATION_270 -> Pair(-rawDy, rawDx)
            Surface.ROTATION_180 -> Pair(-rawDx, -rawDy)
            else -> Pair(rawDx, rawDy)
        }

        val effRangeX = if (dispRot == Surface.ROTATION_90 || dispRot == Surface.ROTATION_270) rangeY else rangeX
        val effRangeY = if (dispRot == Surface.ROTATION_90 || dispRot == Surface.ROTATION_270) rangeX else rangeY
        val scaleX = (1250f / effRangeX).coerceIn(0.3f, 4.0f)
        val scaleY = (1000f / effRangeY).coerceIn(0.3f, 4.0f)

        syncMouseButtons(ev, 0f, 0f, aw, ah)
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                tpPrevPos.clear()
                tpScrollAccum = 0f
                for (i in 0 until ev.pointerCount) {
                    tpPrevPos[ev.getPointerId(i)] = Pair(ev.getX(i), ev.getY(i))
                }
                return true
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = ev.actionIndex
                tpPrevPos[ev.getPointerId(idx)] = Pair(ev.getX(idx), ev.getY(idx))
                tpScrollAccum = 0f
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                if (ev.pointerCount == 1) {
                    val pid = ev.getPointerId(0)
                    val cx = ev.getX(0)
                    val cy = ev.getY(0)
                    val prev = tpPrevPos[pid]
                    tpPrevPos[pid] = Pair(cx, cy)
                    if (prev != null) {
                        val (rdx, rdy) = rotateDelta(cx - prev.first, cy - prev.second)
                        val dx = rdx * scaleX
                        val dy = rdy * scaleY
                        if (dx != 0f || dy != 0f) {
                            RfNative.mouseEvent(3, 0, 0f, 0f, dx, dy, true, aw, ah)
                        }
                    }
                    return true
                }
                if (ev.pointerCount >= 2) {
                    // Compute rotated delta for every active pointer so a resting thumb on the
                    // clicker NEVER freezes aiming while another finger moves!
                    var bestMag = 0f
                    var bestDx = 0f
                    var bestDy = 0f
                    val allDy = FloatArray(ev.pointerCount)
                    val allDx = FloatArray(ev.pointerCount)
                    var validCount = 0

                    for (i in 0 until ev.pointerCount) {
                        val pid = ev.getPointerId(i)
                        val cx = ev.getX(i)
                        val cy = ev.getY(i)
                        val prev = tpPrevPos[pid]
                        tpPrevPos[pid] = Pair(cx, cy)
                        if (prev != null) {
                            val (rdx, rdy) = rotateDelta(cx - prev.first, cy - prev.second)
                            allDx[i] = rdx
                            allDy[i] = rdy
                            validCount++
                            val mag = rdx * rdx + rdy * rdy
                            if (mag > bestMag) {
                                bestMag = mag
                                bestDx = rdx
                                bestDy = rdy
                            }
                        }
                    }

                    // Only trigger 2-finger scroll when no mouse button is held AND both fingers
                    // are clearly moving together vertically in the same direction.
                    val isTwoFingerScroll = ev.pointerCount == 2 &&
                        ev.buttonState == 0 &&
                        validCount == 2 &&
                        abs(allDy[0]) > 1.5f && abs(allDy[1]) > 1.5f &&
                        (allDy[0] * allDy[1] > 0f) &&
                        abs(allDy[0] + allDy[1]) > abs(allDx[0] + allDx[1])

                    if (isTwoFingerScroll) {
                        val avgDy = (allDy[0] + allDy[1]) * 0.5f
                        tpScrollAccum += avgDy
                        if (abs(tpScrollAccum) > 10f) {
                            RfNative.wheelEvent(tpScrollAccum * 0.35f, 0f)
                            tpScrollAccum = 0f
                        }
                    } else if (bestMag > 0f) {
                        tpScrollAccum = 0f
                        val dx = bestDx * scaleX
                        val dy = bestDy * scaleY
                        if (dx != 0f || dy != 0f) {
                            RfNative.mouseEvent(3, 0, 0f, 0f, dx, dy, true, aw, ah)
                        }
                    }
                }
                return true
            }
            MotionEvent.ACTION_POINTER_UP -> {
                tpPrevPos.remove(ev.getPointerId(ev.actionIndex))
                tpScrollAccum = 0f
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                tpPrevPos.clear()
                tpScrollAccum = 0f
                return true
            }
            MotionEvent.ACTION_SCROLL -> {
                val vscroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
                val hscroll = ev.getAxisValue(MotionEvent.AXIS_HSCROLL)
                if (abs(vscroll) > 0.01f || abs(hscroll) > 0.01f) {
                    RfNative.wheelEvent(-vscroll * 15f, hscroll * 15f)
                }
                return true
            }
        }
        return true
    }

    private fun handleSurfaceTouch(v: View, ev: MotionEvent): Boolean {
        if (!started || showControls) return false
        val aw = v.width.toFloat().coerceAtLeast(1f)
        val ah = v.height.toFloat().coerceAtLeast(1f)

        if (isMouseSource(ev)) {
            mouseActive = true
            updateSystemPointerIcon()
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    if (ev.buttonState != lastMouseButtons) {
                        syncMouseButtons(ev, ev.x, ev.y, aw, ah)
                    } else {
                        val act = if (ev.actionMasked == MotionEvent.ACTION_DOWN) 1 else 2
                        val locked = RfNative.mouseEvent(act, 1, ev.x, ev.y, 0f, 0f, false, aw, ah)
                        if (locked && !surfaceView.hasPointerCapture()) requestPointerCaptureSafe()
                    }
                }
                MotionEvent.ACTION_MOVE -> {
                    syncMouseButtons(ev, ev.x, ev.y, aw, ah)
                    RfNative.mouseEvent(3, 0, ev.x, ev.y, 0f, 0f, false, aw, ah)
                }
            }
            return true
        }

        // Real finger touch -> exit mouse mode cleanly
        if (mouseActive || cursorLocked) {
            mouseActive = false
            releasePointerCaptureSafe()
            RfNative.exitMouseMode()
            updateSystemPointerIcon()
        }

        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = ev.actionIndex
                RfNative.touchPoint(ev.getPointerId(idx), ev.getX(idx), ev.getY(idx), 0)
            }
            MotionEvent.ACTION_MOVE -> {
                for (i in 0 until ev.pointerCount) {
                    RfNative.touchPoint(ev.getPointerId(i), ev.getX(i), ev.getY(i), 2)
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val idx = ev.actionIndex
                RfNative.touchPoint(ev.getPointerId(idx), ev.getX(idx), ev.getY(idx), 1)
            }
            MotionEvent.ACTION_CANCEL -> {
                RfNative.touchPoint(0, 0f, 0f, 3)
            }
        }
        return true
    }

    private fun handleGenericMotion(v: View, ev: MotionEvent): Boolean {
        if (!started || showControls) return false

        // Mouse scroll wheel (unlocked)
        if ((ev.source and InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE &&
            ev.actionMasked == MotionEvent.ACTION_SCROLL
        ) {
            val vscroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
            val hscroll = ev.getAxisValue(MotionEvent.AXIS_HSCROLL)
            if (abs(vscroll) > 0.01f || abs(hscroll) > 0.01f) {
                RfNative.wheelEvent(-vscroll * 15f, hscroll * 15f)
            }
            return true
        }

        // Physical Bluetooth / USB Gamepad analog sticks, triggers, and D-pad hat
        val isJoy = (ev.source and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK ||
            (ev.source and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
        if (isJoy && ev.actionMasked == MotionEvent.ACTION_MOVE) {
            physPadDetected = true
            physLx = ev.getAxisValue(MotionEvent.AXIS_X)
            physLy = ev.getAxisValue(MotionEvent.AXIS_Y)
            val rz = ev.getAxisValue(MotionEvent.AXIS_RZ)
            val z = ev.getAxisValue(MotionEvent.AXIS_Z)
            val rx = ev.getAxisValue(MotionEvent.AXIS_RX)
            val ry = ev.getAxisValue(MotionEvent.AXIS_RY)
            physRx = if (abs(z) > abs(rx)) z else rx
            physRy = if (abs(rz) > abs(ry)) rz else ry

            val lt = maxOf(ev.getAxisValue(MotionEvent.AXIS_LTRIGGER), ev.getAxisValue(MotionEvent.AXIS_BRAKE))
            val rt = maxOf(ev.getAxisValue(MotionEvent.AXIS_RTRIGGER), ev.getAxisValue(MotionEvent.AXIS_GAS))
            val hx = ev.getAxisValue(MotionEvent.AXIS_HAT_X)
            val hy = ev.getAxisValue(MotionEvent.AXIS_HAT_Y)

            var mask = physPadButtons and (
                RfNative.PAD_ZL or RfNative.PAD_ZR or
                    RfNative.PAD_LEFT or RfNative.PAD_RIGHT or RfNative.PAD_UP or RfNative.PAD_DOWN
                ).inv()
            if (lt > 0.35f) mask = mask or RfNative.PAD_ZL
            if (rt > 0.35f) mask = mask or RfNative.PAD_ZR
            if (hx < -0.5f) mask = mask or RfNative.PAD_LEFT
            if (hx > 0.5f) mask = mask or RfNative.PAD_RIGHT
            if (hy < -0.5f) mask = mask or RfNative.PAD_UP
            if (hy > 0.5f) mask = mask or RfNative.PAD_DOWN
            physPadButtons = mask
            RfNative.physicalPadState(physPadButtons, physLx, physLy, physRx, physRy)
            return true
        }
        return false
    }

    private fun mapGamepadButton(keyCode: Int): Int = when (keyCode) {
        KeyEvent.KEYCODE_BUTTON_A -> RfNative.PAD_A
        KeyEvent.KEYCODE_BUTTON_B -> RfNative.PAD_B
        KeyEvent.KEYCODE_BUTTON_X -> RfNative.PAD_X
        KeyEvent.KEYCODE_BUTTON_Y -> RfNative.PAD_Y
        KeyEvent.KEYCODE_BUTTON_L1 -> RfNative.PAD_L
        KeyEvent.KEYCODE_BUTTON_R1 -> RfNative.PAD_R
        KeyEvent.KEYCODE_BUTTON_L2 -> RfNative.PAD_ZL
        KeyEvent.KEYCODE_BUTTON_R2 -> RfNative.PAD_ZR
        KeyEvent.KEYCODE_BUTTON_THUMBL -> RfNative.PAD_LS
        KeyEvent.KEYCODE_BUTTON_THUMBR -> RfNative.PAD_RS
        KeyEvent.KEYCODE_BUTTON_START -> RfNative.PAD_MENU
        KeyEvent.KEYCODE_BUTTON_SELECT -> RfNative.PAD_BACK
        else -> 0
    }

    private fun handlePhysicalKey(keyCode: Int, ev: KeyEvent, down: Boolean): Boolean {
        if (!started) return false
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN ||
            keyCode == KeyEvent.KEYCODE_VOLUME_MUTE
        ) {
            return false
        }
        if (keyCode == KeyEvent.KEYCODE_BACK && !down) {
            if (showControls) {
                setHudVisible(false)
            } else {
                pulseKey(KeyEvent.KEYCODE_ESCAPE)
            }
            return true
        }
        if (keyCode == KeyEvent.KEYCODE_BACK) return true

        val isPadSrc = (ev.source and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
            (ev.source and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
        val padBit = mapGamepadButton(keyCode)
        if (padBit != 0 || (isPadSrc && keyCode in KeyEvent.KEYCODE_DPAD_UP..KeyEvent.KEYCODE_DPAD_RIGHT)) {
            physPadDetected = true
            val bit = if (padBit != 0) padBit else when (keyCode) {
                KeyEvent.KEYCODE_DPAD_LEFT -> RfNative.PAD_LEFT
                KeyEvent.KEYCODE_DPAD_RIGHT -> RfNative.PAD_RIGHT
                KeyEvent.KEYCODE_DPAD_UP -> RfNative.PAD_UP
                KeyEvent.KEYCODE_DPAD_DOWN -> RfNative.PAD_DOWN
                else -> 0
            }
            if (bit != 0) {
                physPadButtons = if (down) (physPadButtons or bit) else (physPadButtons and bit.inv())
                RfNative.physicalPadState(physPadButtons, physLx, physLy, physRx, physRy)
            }
            return true
        }

        val res = RfNative.keyEvent(keyCode, down)
        if (res == 2) {
            if (surfaceView.hasPointerCapture()) releasePointerCaptureSafe() else requestPointerCaptureSafe()
            return true
        }
        return res != 0
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (handlePhysicalKey(keyCode, event, true)) return true
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (handlePhysicalKey(keyCode, event, false)) return true
        return super.onKeyUp(keyCode, event)
    }
}

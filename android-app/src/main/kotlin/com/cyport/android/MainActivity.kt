package com.cyport.android

import android.app.Activity
import android.app.AlertDialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.util.Log
import android.os.Environment
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.provider.Settings
import android.text.Editable
import android.text.TextWatcher
import android.view.Gravity
import android.view.View
import android.view.WindowInsets
import android.widget.Button
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Launcher. Five tabs:
 *   GAME     — start, picture (render size, widescreen, FPS limit), shader cache;
 *   GRAPHICS — Vulkan driver, GPU Turbo, frame generation (LSFG), a note on the in-game graphics presets;
 *   SYSTEM   — file access, game folder (its logs/ subfolder holds the logs) and the game file check, in-game HUD /
 *              on-screen controller, about;
 *   DEBUG    — everything that exists for diagnosing a run (time-limited run, debug logs, Turnip / ir3 flags), behind
 *              one switch: off = the game starts as if none of it was set;
 *   LOGS     — the last log.
 * The interface follows the Android language by default and can be changed from the top bar.
 */
class MainActivity : Activity() {
    companion object {
        private const val REQ_MANAGE_STORAGE = 1001
        private const val REQ_PICK_TREE = 1002
        private const val REQ_EXPORT_LOG = 1003
        private const val REQ_PICK_DRIVER = 1004
        private const val REQ_PICK_LSFG = 1005
        // "_v2": the tab order changed in 0.1.98 (an old index would open another page).
        private const val KEY_UI_TAB = "ui_tab_v2"

        private val TABS: List<Pair<String, String>>
            get() = listOf("▶" to tr("GAME", "ГРА"), "◈" to tr("GRAPHICS", "ГРАФІКА"), "⚙" to tr("SYSTEM", "СИСТЕМА"),
                "⚒" to tr("DEBUG", "ВІДЛАДКА"), "≡" to tr("LOGS", "ЛОГИ"))
        private const val TAB_PLAY = 0
        private const val TAB_GFX = 1
        private const val TAB_SYSTEM = 2
        private const val TAB_DEBUG = 3
        private const val TAB_LOGS = 4

        /** RAM the kernel manages, MiB (/proc/meminfo MemTotal: a little under the advertised size), 0 = unreadable. */
        private val DEVICE_RAM_MB: Int by lazy {
            try {
                File("/proc/meminfo").useLines { lines ->
                    lines.first { it.startsWith("MemTotal:") }.split(Regex("\\s+"))[1].toLong() / 1024
                }.toInt()
            } catch (_: Exception) {
                0
            }
        }

        /**
         * "Memory the game sees" choices, MiB (0 = the device's real RAM). Only sizes below the phone's own RAM: an
         * 8 GB phone (~7.4 GiB managed) is not offered "8 GB", which would be more than it has.
         */
        private val GAME_RAM_OPTIONS_MB: List<Int>
            get() = listOf(0) + listOf(8192, 6144, 4096).filter { DEVICE_RAM_MB == 0 || it < DEVICE_RAM_MB }
        private val GAME_RAM_LABELS: List<String>
            get() = GAME_RAM_OPTIONS_MB.map { if (it == 0) tr("AUTO", "АВТО") else tr("${it / 1024} GB", "${it / 1024} ГБ") }
    }

    private lateinit var ui: CyberFactory

    // Persistent state (SharedPreferences: only the launcher writes these)
    private var renderHeight = GameActivity.DEFAULT_RENDER_HEIGHT
    private var alarmSec = 0
    private var driverId = DriverStore.SYSTEM_ID
    private var gameLanguage = GameLanguage.AUTO
    private val tuFlags = mutableSetOf<String>()
    private var tuAutotune = ""
    private var ir3Debug = ""
    private var debugMode = false
    private var debugLog = false
    private var shaderDebug = false
    private var gpuBreadcrumbs = false
    private var presentTiming = false
    private var perfDiag = true
    private var psoWarmup = true
    private var abFlags = 0  // CyPortJni.AB_*: old code paths for A/B runs (debug mode only)
    /** Memory the game is told the machine has, MiB; 0 = the device's real RAM. */
    private var gameRamMb = 0
    private var profileApplied = false

    // Values the in-game panel changes too (a file both processes read; reloaded on every resume).
    private var live = LiveSettings()
    private var widescreen: Boolean
        get() = live.widescreen
        set(v) { live.widescreen = v }

    // Views
    private val pages = mutableListOf<View>()
    private val navItems = mutableListOf<LinearLayout>()
    private lateinit var playStatusBox: LinearLayout
    private lateinit var resolutionBtn: Button
    private lateinit var tuAutotuneBtn: Button
    private lateinit var ir3DebugBtn: Button
    private lateinit var driversBox: LinearLayout
    private lateinit var tuDebugValue: TextView
    private lateinit var tuDebugExtra: EditText
    private val tuChecks = mutableMapOf<String, android.widget.CheckBox>()
    private lateinit var turboSelect: (Int) -> Unit
    private lateinit var lsfgStatusText: TextView
    private lateinit var debugBody: LinearLayout
    private lateinit var permStatusText: TextView
    private lateinit var permButton: Button
    private lateinit var pathEdit: EditText
    private lateinit var gameStatusText: TextView
    private lateinit var startButton: Button
    // Above the start button: why the game cannot start (red), tap = details.
    private lateinit var startBlockBox: LinearLayout
    // The game file check (GameFiles): the last result, the folder it was for, a counter that drops stale results.
    private var filesCheck: GameFiles.Result? = null
    private var filesCheckRoot: String? = null
    private var filesCheckGen = 0
    private var filesCheckRunning = false
    private lateinit var logMetaText: TextView
    private lateinit var logPreviewText: TextView
    // Setters of the controls that mirror LiveSettings (the game may have changed the values meanwhile).
    private val liveSync = ArrayList<() -> Unit>()

    private var selectedLogFile: File? = null

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()
    private fun prefs() = getSharedPreferences(LogStorage.PREFS_NAME, MODE_PRIVATE)
    /**
     * The game's data folder: saves, settings and caches all live under it (the game's macOS "home" is mapped into
     * <data>/home). By default that is the app's private storage, which means a different package - the test build
     * com.cyport.android.test against the main com.cyport.android - starts with no saves.
     *
     * With the marker file "cyport_shared_data" in the folder that holds the game folder, the data lives on shared
     * storage instead (<games>/cyport_data), and the private folder is copied there once. Both packages then read the
     * same saves, and an uninstall no longer takes them with it.
     */
    private fun dataDir(): File {
        val privateDir = File(filesDir, "cp2077_data")
        val gamesDir = File(LogStorage.gameRoot(this)).parentFile
        val marker = gamesDir?.let { File(it, "cyport_shared_data") }
        if (marker?.isFile != true || gamesDir == null || !Environment.isExternalStorageManager()) {
            return privateDir
        }
        val shared = File(gamesDir, "cyport_data")
        // Merge this package's own data into the shared folder on every start, adding only what the shared folder does
        // not have yet: the two packages may each hold saves, and neither may overwrite the other's. Files already in
        // the shared folder win (they are the newer, played data), so a package that sat unused cannot roll them back.
        copyMissing(File(privateDir, "home"), File(shared, "home"))
        copyMissing(File(privateDir, "config_overrides"), File(shared, "config_overrides"))
        return shared
    }

    /**
     * Copies files that the destination does not have yet; a destination file is never replaced. Shader caches are not
     * merged on purpose - they are large and rebuilt on demand.
     */
    private fun copyMissing(src: File, dst: File) {
        if (!src.exists()) return
        if (src.isDirectory) {
            if (!dst.exists() && !dst.mkdirs()) return
            src.listFiles()?.forEach { child -> copyMissing(child, File(dst, child.name)) }
            return
        }
        if (dst.exists()) return
        try {
            dst.parentFile?.mkdirs()
            src.copyTo(dst, overwrite = false)
        } catch (e: java.io.IOException) {
            Log.w("CyPort", "data folder: copy failed " + src + " -> " + dst, e)
        }
    }

    /** Recursive copy; a missing source counts as success (nothing to copy). */
    private fun copyTree(src: File, dst: File): Boolean {
        if (!src.exists()) return true
        if (src.isDirectory) {
            if (!dst.exists() && !dst.mkdirs()) return false
            src.listFiles()?.forEach { child -> if (!copyTree(child, File(dst, child.name))) return false }
            return true
        }
        return try {
            dst.parentFile?.mkdirs()
            src.copyTo(dst, overwrite = true)
            true
        } catch (e: java.io.IOException) {
            Log.w("CyPort", "data folder: copy failed " + src + " -> " + dst, e)
            false
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        L10n.load(this)
        L10n.applyLayoutDirection(window.decorView)
        ui = CyberFactory(this)
        window.statusBarColor = Cyber.BG
        window.navigationBarColor = Cyber.BLACK
        loadPrefs()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Cyber.BG)
        }
        root.addView(buildTopBar())

        val pageHost = FrameLayout(this)
        listOf(buildPlayPage(), buildGraphicsPage(), buildSystemPage(), buildDebugPage(), buildLogsPage()).forEach { content ->
            val scroll = ScrollView(this).apply {
                isFillViewport = true
                isVerticalScrollBarEnabled = false
                addView(content)
            }
            pages += scroll
            pageHost.addView(scroll, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        }
        root.addView(pageHost, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        val nav = buildNavBar()
        root.addView(nav)
        // targetSdk 35 draws edge-to-edge: keep the header below the status bar and the tabs above the
        // gesture bar (the nav background still extends under it).
        root.setOnApplyWindowInsetsListener { v, insets ->
            val bars = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
            v.setPadding(bars.left, bars.top, bars.right, 0)
            nav.setPadding(dp(6), 0, dp(6), dp(6) + bars.bottom)
            insets
        }
        setContentView(root)
        selectTab(prefs().getInt(KEY_UI_TAB, TAB_PLAY).coerceIn(0, TABS.size - 1))
    }

    override fun onResume() {
        super.onResume()
        if (profileApplied) {
            profileApplied = false
            Toast.makeText(this, tr(
                "Adreno 840 profile applied: 720p, LSFG x2, 60 fps, Turbo max, Auto memory, PSO warm-up.",
                "Профіль Adreno 840 застосовано: 720p, LSFG x2, 60 fps, Turbo max, Auto, PSO warm-up."),
                Toast.LENGTH_LONG).show()
        }
        // The in-game panel may have changed these while the launcher was in the background.
        live = LiveSettings.load(this)
        liveSync.forEach { it() }
        // Files may have been copied or removed meanwhile: check the game folder again (the old result shows until then).
        checkGameFiles(force = true)
        refreshStatus()
        refreshDrivers()
        refreshLsfg()
        loadLatestOrSelectedLog(forceLatest = true)
    }

    override fun onPause() {
        super.onPause()
        savePrefs()
    }

    // ---------------------------------------------------------------- prefs

    private fun loadPrefs() {
        val p = prefs()
        live = LiveSettings.load(this)
        renderHeight = GameActivity.resolutionForHeight(
            p.getInt(LogStorage.KEY_RENDER_HEIGHT, GameActivity.DEFAULT_RENDER_HEIGHT),
        ).third
        alarmSec = when (p.getInt(LogStorage.KEY_ALARM_SEC, 0)) { 30 -> 30; 15 -> 15; else -> 0 }
        driverId = p.getString(LogStorage.KEY_VK_DRIVER, DriverStore.SYSTEM_ID) ?: DriverStore.SYSTEM_ID
        val savedGameLanguage = p.getString(GameLanguage.PREF_KEY, null)
        val languageMigrationDone = p.getBoolean(GameLanguage.PREF_MIGRATION_KEY, false)
        gameLanguage = if (!languageMigrationDone && savedGameLanguage == GameLanguage.EN_US) {
            GameLanguage.AUTO
        } else {
            GameLanguage.sanitize(savedGameLanguage ?: GameLanguage.AUTO)
        }
        if (!languageMigrationDone) {
            p.edit()
                .putBoolean(GameLanguage.PREF_MIGRATION_KEY, true)
                .putString(GameLanguage.PREF_KEY, gameLanguage)
                .apply()
        }
        tuFlags.clear()
        tuFlags += TuDebugFlags.parse(p.getString(LogStorage.KEY_TU_DEBUG, "") ?: "")
        tuAutotune = (p.getString(LogStorage.KEY_TU_AUTOTUNE, "") ?: "")
            .let { v -> if (TuDebugFlags.AUTOTUNE_ALGOS.any { it.name == v }) v else "" }
        ir3Debug = (p.getString(LogStorage.KEY_IR3_DEBUG, "") ?: "")
            .let { v -> if (TuDebugFlags.IR3_DEBUG_OPTIONS.any { it.name == v }) v else "" }
        debugLog = p.getBoolean(LogStorage.KEY_DEBUG_LOG, false)
        shaderDebug = p.getBoolean(LogStorage.KEY_SHADER_DEBUG, false)
        perfDiag = p.getBoolean(LogStorage.KEY_PERF_DIAG, true)
        gpuBreadcrumbs = p.getBoolean(LogStorage.KEY_GPU_BREADCRUMBS, false)
        presentTiming = p.getBoolean(LogStorage.KEY_PRESENT_TIMING, false)
        psoWarmup = p.getBoolean(LogStorage.KEY_PSO_WARMUP, true)
        abFlags = p.getInt(LogStorage.KEY_AB_FLAGS, 0).let { f ->
            // A CPU count above this phone's cores (settings carried over from another phone) falls back to "System".
            val count = (f and CyPortJni.EXP_CPU_COUNT_MASK) ushr CyPortJni.EXP_CPU_COUNT_SHIFT
            if (count > LiveSettings.CPU_COUNT) f and CyPortJni.EXP_CPU_COUNT_MASK.inv() else f
        }
        gameRamMb = p.getInt(LogStorage.KEY_GAME_RAM_MB, 0).let { if (it in GAME_RAM_OPTIONS_MB) it else 0 }
        // First start of a build with the debug switch: an installation that already has saved settings keeps
        // behaving exactly as before (its diagnostics, flags and run limit stay applied); a fresh one starts clean.
        debugMode = if (p.contains(LogStorage.KEY_DEBUG_MODE)) p.getBoolean(LogStorage.KEY_DEBUG_MODE, false)
        else p.contains(LogStorage.KEY_PERF_DIAG) || p.contains(LogStorage.KEY_TU_DEBUG)
        applyA840ProfileIfNeeded(p)
    }

    /**
     * One-time Adreno 840 profile for a clean install (SM8850 / Snapdragon 8 Elite Gen 5): 720p, LSFG x2, 60 fps,
     * Turbo max-clock, Auto memory, PSO warm-up, the patched Turnip if one is installed, otherwise the system driver.
     * It never overwrites settings a player already saved and never installs a driver.
     */
    private fun applyA840ProfileIfNeeded(p: android.content.SharedPreferences) {
        if (p.contains(LogStorage.KEY_PROFILE_VERSION) || p.contains(LogStorage.KEY_RENDER_HEIGHT)) return
        if (!SocNames.model.startsWith("SM8850", ignoreCase = true)) return
        val patched = DriverStore.list(this).firstOrNull { d ->
            d.isMesa && (d.name.contains("patched", true) || d.description.contains("patched", true) ||
                d.name.contains("v39", true) || d.description.contains("v39", true))
        }
        renderHeight = 720
        psoWarmup = true
        gameRamMb = 0
        driverId = patched?.id ?: DriverStore.SYSTEM_ID
        live.fpsLimit = 60
        live.frameGen = 2
        live.gpuTurbo = LiveSettings.TURBO_MAX_CLOCK
        live.adpf = LiveSettings.ADPF_ON
        live.lowLatency = false
        live.unlockRefresh = false
        live.cpuMask = 0L
        live.save(this)
        p.edit()
            .putInt(LogStorage.KEY_RENDER_HEIGHT, 720)
            .putString(LogStorage.KEY_VK_DRIVER, driverId)
            .putBoolean(LogStorage.KEY_PSO_WARMUP, true)
            .putInt(LogStorage.KEY_GAME_RAM_MB, 0)
            .putInt(LogStorage.KEY_PROFILE_VERSION, 1)
            .apply()
        profileApplied = true
    }

    /** Back to the built-in layout for one scheme of on-screen controls (the editor itself lives in the game). */
    private fun resetControlLayout(scheme: String) {
        val layout = ControlLayout.load(this)
        if (!layout.hasChanges(scheme)) {
            Toast.makeText(this, tr("This layout is already the built-in one", "Ця розкладка і так стандартна"), Toast.LENGTH_SHORT).show()
            return
        }
        layout.resetScheme(scheme)
        layout.save(this)
        Toast.makeText(this, tr("Layout reset", "Розкладку скинуто"), Toast.LENGTH_SHORT).show()
    }

    private fun savePrefs() {
        if (!::pathEdit.isInitialized || !::tuDebugExtra.isInitialized) return
        prefs().edit()
            .putString(LogStorage.KEY_GAME_ROOT, pathEdit.text.toString().trim())
            .remove(LogStorage.KEY_LOG_DIR)
            .putInt(LogStorage.KEY_ALARM_SEC, alarmSec)
            .putBoolean(LogStorage.KEY_DEBUG_MODE, debugMode)
            .putBoolean(LogStorage.KEY_DEBUG_LOG, debugLog)
            .putBoolean(LogStorage.KEY_SHADER_DEBUG, shaderDebug)
            .putInt(LogStorage.KEY_RENDER_HEIGHT, renderHeight)
            .putString(LogStorage.KEY_VK_DRIVER, driverId)
            .putString(GameLanguage.PREF_KEY, gameLanguage)
            .putBoolean(LogStorage.KEY_PERF_DIAG, perfDiag)
            .putBoolean(LogStorage.KEY_GPU_BREADCRUMBS, gpuBreadcrumbs)
            .putBoolean(LogStorage.KEY_PRESENT_TIMING, presentTiming)
            .putBoolean(LogStorage.KEY_PSO_WARMUP, psoWarmup)
            .putInt(LogStorage.KEY_AB_FLAGS, abFlags)
            .putInt(LogStorage.KEY_GAME_RAM_MB, gameRamMb)
            .putString(LogStorage.KEY_TU_DEBUG, TuDebugFlags.ALL.map { it.name }.filter { it in tuFlags }.joinToString(","))
            .putString(LogStorage.KEY_TU_DEBUG_EXTRA, tuDebugExtra.text.toString().trim())
            .putString(LogStorage.KEY_TU_AUTOTUNE, tuAutotune)
            .putString(LogStorage.KEY_IR3_DEBUG, ir3Debug)
            .apply()
        live.save(this)
    }

    private fun tuDebugString(): String = TuDebugFlags.join(tuFlags, tuDebugExtra.text.toString())

    private fun autotuneButtonLabel(): String = "TU_AUTOTUNE_ALGO: ${TuDebugFlags.autotuneLabel(tuAutotune)}"

    private fun chooseAutotuneDialog() {
        val algos = TuDebugFlags.AUTOTUNE_ALGOS
        val items = algos.map { (if (it.name.isEmpty()) "default" else it.name) + " — " + it.hint }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle("TU_AUTOTUNE_ALGO")
            .setSingleChoiceItems(items, algos.indexOfFirst { it.name == tuAutotune }) { dlg, which ->
                tuAutotune = algos[which].name
                tuAutotuneBtn.text = autotuneButtonLabel()
                savePrefs()
                refreshStatus()
                dlg.dismiss()
            }
            .setNegativeButton(tr("Cancel", "Скасувати"), null)
            .show()
    }

    private fun ir3DebugButtonLabel(): String = "IR3_SHADER_DEBUG: ${TuDebugFlags.ir3DebugLabel(ir3Debug)}"

    private fun chooseIr3DebugDialog() {
        val opts = TuDebugFlags.IR3_DEBUG_OPTIONS
        val items = opts.map { (if (it.name.isEmpty()) tr("not set", "не задано") else it.name) + " — " + it.hint }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle("IR3_SHADER_DEBUG")
            .setSingleChoiceItems(items, opts.indexOfFirst { it.name == ir3Debug }) { dlg, which ->
                ir3Debug = opts[which].name
                ir3DebugBtn.text = ir3DebugButtonLabel()
                savePrefs()
                refreshStatus()
                dlg.dismiss()
            }
            .setNegativeButton(tr("Cancel", "Скасувати"), null)
            .show()
    }

    // ---------------------------------------------------------------- chrome

    private fun buildTopBar(): View = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(18), dp(18), dp(18), dp(10))
        val brand = LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.BOTTOM
            addView(TextView(this@MainActivity).apply {
                text = "CYPORT"
                setTextColor(Cyber.YELLOW)
                textSize = 26f
                typeface = Cyber.SANS_COND
                letterSpacing = 0.06f
                // Chromatic offset: a cyan ghost of the logo slightly to the left.
                setShadowLayer(0.01f, -dp(2).toFloat(), 0f, Cyber.CYAN)
            })
            addView(TextView(this@MainActivity).apply {
                text = "  // CP2077"
                setTextColor(Cyber.RED)
                textSize = 14f
                typeface = Cyber.MONO_BOLD
                setPadding(0, 0, 0, dp(4))
            })
            // The interface follows Android by default; the game subtitle locale is selected separately on SYSTEM.
            addView(View(this@MainActivity), LinearLayout.LayoutParams(0, 1, 1f))
            addView(TextView(this@MainActivity).apply {
                text = "${L10n.shortCode()} ▾"
                textSize = 12f
                typeface = Cyber.MONO_BOLD
                letterSpacing = 0.06f
                setTextColor(Cyber.YELLOW)
                setPadding(dp(8), dp(6), dp(8), dp(6))
                contentDescription = tr("Interface language", "Мова інтерфейсу")
                setOnClickListener { chooseInterfaceLanguage() }
            })
        }
        addView(brand)
        addView(TextView(this@MainActivity).apply {
            text = "${Build.MANUFACTURER} ${Build.MODEL} · ${SocNames.brand()} · ANDROID ${Build.VERSION.RELEASE} · v${appVersion()}".uppercase()
            setTextColor(Cyber.MUTED)
            textSize = 10f
            typeface = Cyber.MONO
            letterSpacing = 0.05f
            setPadding(0, dp(2), 0, dp(10))
        })
        // Neon rule with a "glitch" segment.
        addView(LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(View(this@MainActivity).apply { setBackgroundColor(Cyber.YELLOW) },
                LinearLayout.LayoutParams(dp(56), dp(3)))
            addView(View(this@MainActivity).apply { setBackgroundColor(Cyber.CYAN) },
                LinearLayout.LayoutParams(dp(14), dp(3)).apply { leftMargin = dp(4) })
            addView(View(this@MainActivity).apply { setBackgroundColor(Cyber.LINE) },
                LinearLayout.LayoutParams(0, dp(1), 1f).apply { leftMargin = dp(4); topMargin = dp(1) })
        })
    }

    private fun chooseInterfaceLanguage() {
        val languages = GameLanguage.supported
        val autoLabel = "${tr("Automatic", "Автоматически")} · ${GameLanguage.entry(L10n.activeLocale).nativeName}"
        val labels = listOf(autoLabel) + languages.map { it.nativeName }
        val selected = if (L10n.selectedLanguage == GameLanguage.AUTO) 0
        else languages.indexOfFirst { it.tag == L10n.selectedLanguage }.let { if (it < 0) 0 else it + 1 }
        AlertDialog.Builder(this)
            .setTitle(tr("Interface language", "Язык интерфейса"))
            .setSingleChoiceItems(labels.toTypedArray(), selected) { dialog, which ->
                val choice = if (which == 0) GameLanguage.AUTO else languages[which - 1].tag
                L10n.setLanguage(this, choice)
                dialog.dismiss()
                recreate()
            }
            .setNegativeButton(tr("Cancel", "Отмена"), null)
            .show()
    }

    private fun buildNavBar(): View = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        setBackgroundColor(Cyber.BLACK)
        setPadding(dp(6), 0, dp(6), dp(6))
        TABS.forEachIndexed { i, (glyph, label) ->
            val item = LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                setPadding(0, 0, 0, dp(6))
                addView(View(this@MainActivity), LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(2)))
                addView(TextView(this@MainActivity).apply {
                    text = glyph
                    textSize = 17f
                    gravity = Gravity.CENTER
                    setPadding(0, dp(7), 0, 0)
                })
                addView(TextView(this@MainActivity).apply {
                    text = label
                    textSize = 9f
                    typeface = Cyber.MONO_BOLD
                    letterSpacing = 0.06f
                    gravity = Gravity.CENTER
                    maxLines = 1
                })
                setOnClickListener { selectTab(i) }
            }
            navItems += item
            addView(item, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        }
    }

    private fun selectTab(index: Int) {
        pages.forEachIndexed { i, v -> v.visibility = if (i == index) View.VISIBLE else View.GONE }
        navItems.forEachIndexed { i, item ->
            val on = i == index
            item.getChildAt(0).setBackgroundColor(if (on) Cyber.YELLOW else 0)
            (item.getChildAt(1) as TextView).setTextColor(if (on) Cyber.YELLOW else Cyber.DIM)
            (item.getChildAt(2) as TextView).setTextColor(if (on) Cyber.YELLOW else Cyber.MUTED)
        }
        prefs().edit().putInt(KEY_UI_TAB, index).apply()
        if (index == TAB_LOGS) loadLatestOrSelectedLog(forceLatest = false)
    }

    private fun pageColumn(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(14), dp(12), dp(14), dp(20))
    }

    // ---------------------------------------------------------------- page: play

    private fun buildPlayPage(): View {
        val col = pageColumn()

        val hero = ui.panel(Cyber.YELLOW)
        hero.addView(ui.header("01", tr("Launch", "Запуск"), "NC-2077 // MACOS ARM64"))
        hero.addView(TextView(this).apply {
            text = "CYBERPUNK 2077"
            setTextColor(Cyber.TEXT)
            textSize = 28f
            typeface = Cyber.SANS_COND
            letterSpacing = 0.04f
            setShadowLayer(0.01f, dp(2).toFloat(), 0f, 0x88FF003C.toInt())
        })
        playStatusBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, dp(8), 0, dp(4))
        }
        hero.addView(playStatusBox)
        startBlockBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = CutCornerDrawable(0x33FF003C, Cyber.RED, dp(1).toFloat(), dp(10).toFloat())
            setPadding(dp(12), dp(10), dp(12), dp(10))
            visibility = View.GONE
        }
        hero.addView(startBlockBox, ui.full(View(this), 10))
        startButton = ui.primary(tr("Start", "Запустити")) { launchGame() }
        hero.addView(startButton, ui.full(View(this), 12))
        col.addView(hero, ui.panelLp())

        val pic = ui.panel(Cyber.CYAN)
        pic.addView(ui.header("02", tr("Picture", "Зображення"), "RENDER"))
        pic.addView(ui.label(tr("Render resolution", "Роздільна здатність рендера"), top = 0))
        resolutionBtn = ui.ghost(resolutionLabel(), Cyber.YELLOW) { chooseResolutionDialog() }
        pic.addView(resolutionBtn, ui.full(View(this), 0))
        val (wideRow, wideSw) = ui.toggle(
            tr("Widescreen", "Широкий екран"),
            tr("The game renders in the phone screen's proportions instead of 16:9: the picture fills the whole " +
                "width with no black bars (a really wider view, not a stretch). More pixels: at the same height " +
                "the GPU load is higher. Also switchable in the game.",
                "Гра рендерить у пропорціях екрана телефона, а не 16:9: картинка на всю ширину, без чорних смуг " +
                "(справді ширший огляд, а не розтягування). Пікселів більше — за тієї самої висоти навантаження на GPU " +
                "вище. Перемикається і в грі."),
            widescreen,
        ) {
            widescreen = it
            resolutionBtn.text = resolutionLabel()
            savePrefs()
            refreshStatus()
        }
        pic.addView(wideRow)
        liveSync += {
            if (wideSw.isChecked != live.widescreen) wideSw.isChecked = live.widescreen
            resolutionBtn.text = resolutionLabel()
        }
        if ("SM8850".equals(Build.SOC_MODEL, ignoreCase = true)) {
            pic.addView(ui.body(
                tr("GPU-bound profile for Snapdragon 8 Elite Gen 5: uses 720p at the phone's full aspect ratio and turns " +
                    "Low latency off. Compared with 1080p wide, this draws about 56% fewer output pixels; " +
                    "image detail is softer, and the FPS gain depends on the scene and temperature. You can change " +
                    "resolution and latency again at any time.",
                    "Профіль під обмеження GPU для Snapdragon 8 Elite Gen 5: 720p у пропорціях екрана телефона і " +
                    "вимкнена низька затримка. Порівняно з 1080p на широкому екрані це приблизно на 56% менше " +
                    "пікселів; деталізація нижча, а приріст FPS залежить від сцени й температури. Роздільність і " +
                    "затримку можна змінити будь-коли."),
                Cyber.DIM, 11f,
            ))
            pic.addView(ui.primary(tr("Try SM8850 performance profile · 720p", "Спробувати профіль SM8850 · 720p"), Cyber.YELLOW) {
                renderHeight = 720
                live.widescreen = true
                live.lowLatency = false
                savePrefs()
                resolutionBtn.text = resolutionLabel()
                liveSync.forEach { it() }
                refreshStatus()
                Toast.makeText(this, tr("720p performance profile applied", "Профіль 720p застосовано"), Toast.LENGTH_SHORT).show()
            }, ui.full(View(this), 8))
        }
        val (fpsBox, fpsBar) = ui.slider(tr("FPS limit", "Ліміт FPS"), LiveSettings.FPS_SLIDER_OFF, LiveSettings.FPS_LIMIT_MAX,
            LiveSettings.fpsToSlider(live.fpsLimit), { LiveSettings.fpsSliderText(it) },
            onChange = { live.fpsLimit = LiveSettings.fpsFromSlider(it) },
            onDone = { live.save(this); refreshStatus() },
            step = LiveSettings.FPS_STEP,
        )
        pic.addView(fpsBox)
        pic.addView(ui.body(tr("An even game frame pace. With frame generation (GRAPHICS tab), set the limit slightly below what " +
            "the game holds steadily.",
            "Рівний темп кадрів гри. З генерацією кадрів (вкладка «Графіка») ставте ліміт трохи нижче " +
            "того, що гра тримає стабільно."), Cyber.DIM, 11f))
        liveSync += {
            syncBar(fpsBar, ui.sliderProgress(LiveSettings.fpsToSlider(live.fpsLimit), LiveSettings.FPS_SLIDER_OFF,
                LiveSettings.FPS_LIMIT_MAX, LiveSettings.FPS_STEP))
        }
        col.addView(pic, ui.panelLp())

        val pso = ui.panel(Cyber.YELLOW)
        pso.addView(ui.header("03", tr("Shaders", "Шейдери"), "PSO"))
        pso.addView(ui.toggle(
            tr("PSO warm-up at start", "Прогрів PSO під час запуску"),
            tr("Recorded PSOs that are still missing are compiled first: fewer hitches in the game.",
                "Спочатку докомпілюються відсутні записані PSO — менше фризів у грі."),
            psoWarmup,
        ) { psoWarmup = it; savePrefs() }.first)
        pso.addView(ui.row(
            ui.ghost(tr("Compile now", "Скомпілювати зараз")) { launchGame(psoWarmupOnly = true) },
            ui.ghost(tr("Clear cache", "Очистити кеш"), Cyber.RED) { clearCacheDialog() },
        ))
        col.addView(pso, ui.panelLp())
        return col
    }

    /** Long side / short side of this phone's screen. */
    private fun screenAspect(): Double {
        val b = windowManager.currentWindowMetrics.bounds
        return maxOf(b.width(), b.height()).toDouble() / minOf(b.width(), b.height()).coerceAtLeast(1)
    }

    private fun resolutionLabel(): String {
        val (name, w, h) = GameActivity.resolutionForHeight(renderHeight)
        val aspect = screenAspect()
        return if (widescreen && aspect > 16.0 / 9.0 + 0.01) tr("$name · ${GameActivity.wideWidth(h, aspect)}×$h (wide)", "$name · ${GameActivity.wideWidth(h, aspect)}×$h (широкий)")
        else "$name · $w×$h"
    }

    private fun chooseResolutionDialog() {
        val items = GameActivity.RESOLUTIONS.map { (name, w, h) -> "$name — $w×$h" }.toTypedArray()
        val current = GameActivity.RESOLUTIONS.indexOfFirst { it.third == renderHeight }
        AlertDialog.Builder(this)
            .setTitle(tr("Render resolution", "Роздільна здатність рендера"))
            .setSingleChoiceItems(items, current) { dlg, which ->
                renderHeight = GameActivity.RESOLUTIONS[which].third
                resolutionBtn.text = resolutionLabel()
                savePrefs()
                refreshStatus()
                dlg.dismiss()
            }
            .setNegativeButton(tr("Cancel", "Скасувати"), null)
            .show()
    }

    // ---------------------------------------------------------------- page: graphics

    private fun buildGraphicsPage(): View {
        val col = pageColumn()

        val drv = ui.panel(Cyber.CYAN)
        drv.addView(ui.header("01", tr("Vulkan driver", "Драйвер Vulkan"), "ADRENOTOOLS"))
        driversBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        drv.addView(driversBox)
        drv.addView(ui.primary(tr("+ Install from .zip", "+ Встановити з .zip"), Cyber.CYAN) { pickDriverZip() }, ui.full(View(this), 12))
        drv.addView(ui.body(
            tr("adrenotools packages (.zip with meta.json): Mesa Turnip, Qualcomm. If the driver fails to load, " +
                "the game starts on the system driver and the log says why.",
                "Пакети adrenotools (.zip з meta.json): Mesa Turnip, Qualcomm. Якщо драйвер не завантажиться, гра " +
                "запуститься на системному — причина буде в лозі."),
            Cyber.DIM, 11f,
        ))
        col.addView(drv, ui.panelLp())

        val turbo = ui.panel(Cyber.RED)
        turbo.addView(ui.header("02", "GPU Turbo", "KGSL"))
        val adreno = File("/dev/kgsl-3d0").exists()
        val (turboSeg, sel) = ui.segmented(LiveSettings.TURBO_LABELS, live.gpuTurbo, Cyber.RED) { i ->
            // Not an Adreno phone: there is no KGSL device to ask (the runtime's request would only log a failure).
            live.gpuTurbo = if (adreno) i else LiveSettings.TURBO_OFF
            if (!adreno) turboSelect(LiveSettings.TURBO_OFF)
            savePrefs()
            refreshStatus()
        }
        turboSelect = sel
        liveSync += { turboSelect(live.gpuTurbo) }
        turbo.addView(turboSeg, ui.full(turboSeg, 8))
        turbo.addView(ui.body(
            tr("Adreno only (KGSL). MAX CLOCK: while the game shows frames the GPU is held at the highest clock that " +
                "heat and the battery still allow; the memory clock keeps adapting and the request ends by itself " +
                "when the game stops. AWAKE: the GPU never powers down and its frequency control is switched off (the " +
                "GPU Turbo of earlier versions). Both add heat, so a hot phone throttles sooner; compare with OFF. " +
                "Also switchable in the game.",
                "Лише Adreno (KGSL). МАКС. ЧАСТОТА: поки гра показує кадри, GPU тримає найвищу частоту, " +
                "яку ще дозволяють нагрівання і батарея; частота пам’яті підлаштовується як зазвичай, запит знімається " +
                "сам, коли гра зупиняється. НЕ СПАТИ: GPU не вимикається, керування його частотою вимкнено " +
                "(GPU Turbo попередніх версій). Обидва режими гріють сильніше, і гарячий телефон раніше скине частоти; " +
                "порівнюйте з ВИМК. Перемикається і в грі."),
            Cyber.DIM, 11f,
        ))
        if (!adreno) {
            turbo.addView(ui.body(tr("Not available: this phone's GPU is not an Adreno.",
                "Недоступно: GPU цього телефона — не Adreno."), Cyber.DIM, 11f))
        }
        col.addView(turbo, ui.panelLp())

        col.addView(buildFrameGenPanel(), ui.panelLp())

        // The engine's graphics switches moved into the game itself (gear -> "ГРАФІКА ГРИ": presets per group,
        // applied while the game runs). The user.ini editor and the Potato preset of earlier builds are gone; a
        // user.ini they left behind is still applied at every start, so it is shown here until it is removed.
        val gfx = ui.panel(Cyber.CYAN)
        gfx.addView(ui.header("04", tr("Game graphics", "Графіка гри"), tr("IN GAME", "У ГРІ")))
        gfx.addView(ui.body(
            tr("Shadows, fog, reflections, lighting, anti-aliasing and effects are switched right in the game: " +
                "gear → GRAPHICS. Each group has presets from OFF to ULTRA; they change on the fly and the choice " +
                "is remembered.",
                "Тіні, туман, відбиття, освітлення, згладжування й ефекти перемикаються прямо в грі: шестерня → " +
                "«ГРАФІКА ГРИ». У кожної групи пресети від ВИМК до УЛЬТРА, змінюються на льоту, вибір запам’ятовується."),
            Cyber.MUTED, 11.5f,
        ))
        // The game's MetalFX upscaler: which implementation runs it (0.1.237); also in the in-game panel.
        gfx.addView(ui.label(tr("MetalFX upscaler (game)", "Апскейлер MetalFX (гри)"), top = 8))
        val (mfxSeg, setMfx) = ui.segmented(LiveSettings.MTLFX_LABELS, live.mtlfxUpscaler, Cyber.CYAN) { i ->
            live.mtlfxUpscaler = i
            live.save(this)
        }
        liveSync += { setMfx(live.mtlfxUpscaler) }
        gfx.addView(mfxSeg, ui.full(mfxSeg, 8))
        gfx.addView(ui.body(
            tr("When MetalFX is the upscaler chosen in the game's graphics menu. OURS: the port's temporal upscaler " +
                "with sharpening. SGSR 2: Snapdragon Game Super Resolution 2 (Qualcomm), built for phone GPUs, no " +
                "sharpening. Also switchable in the game.",
                "Коли в графічному меню гри вибрано апскейлер MetalFX. НАШ — темпоральний апскейлер порту з різкістю. " +
                "SGSR 2 — Snapdragon Game Super Resolution 2 (Qualcomm), зроблений для GPU телефонів, без різкості. " +
                "Перемикається і в грі."),
            Cyber.DIM, 11f,
        ))
        val oldIni = File(dataDir(), "config_overrides/user.ini")
        if (oldIni.exists()) {
            val note = ui.body(tr("A user.ini from an old version was found: it is applied at every start and may conflict with the " +
                "presets.",
                "Знайдено user.ini від старої версії: він застосовується під час кожного запуску і може " +
                "сперечатися з пресетами."), Cyber.RED, 11.5f)
            gfx.addView(note)
            var del: View? = null
            del = ui.ghost(tr("Delete the old user.ini", "Видалити старий user.ini"), Cyber.RED) {
                oldIni.delete()
                note.text = tr("The old user.ini was deleted.", "Старий user.ini видалено.")
                note.setTextColor(Cyber.MUTED)
                del?.visibility = View.GONE
            }
            gfx.addView(del, ui.full(View(this), 8))
        }
        addGpuFaultNote(gfx)
        col.addView(gfx, ui.panelLp())

        // Low latency and ADPF: launcher settings since 0.1.198 (the markers cyport_no_low_latency / cyport_adpf
        // are gone), also in the in-game panel, applied while the game runs.
        val pace = ui.panel(Cyber.YELLOW)
        pace.addView(ui.header("05", tr("Latency and power", "Затримка та енергія"), "LATENCY / ADPF"))
        val (latRow, latSw) = ui.toggle(
            tr("Low latency", "Низька затримка (Low latency)"),
            tr("Without frame generation, the next frame starts only when the GPU is ready to take it: faster " +
                "response, but ~6 fps less when GPU-bound. Also switchable in the game.",
                "Без генерації кадрів наступний кадр починається, лише коли GPU готовий його взяти: відгук швидший, але " +
                "при впиранні в GPU ~6 fps менше. Перемикається і в грі."),
            live.lowLatency,
        ) { live.lowLatency = it; live.save(this) }
        liveSync += { if (latSw.isChecked != live.lowLatency) latSw.isChecked = live.lowLatency }
        pace.addView(latRow)
        pace.addView(ui.label(tr("ADPF (Android performance hints)", "ADPF (підказки навантаження Android)"), top = 6))
        val (adpfSeg, setAdpf) = ui.segmented(LiveSettings.ADPF_LABELS, live.adpf, Cyber.CYAN) { i ->
            live.adpf = i
            live.save(this)
        }
        liveSync += { setAdpf(live.adpf) }
        pace.addView(adpfSeg, ui.full(adpfSeg, 8))
        pace.addView(ui.body(
            tr("Android learns how much of the frame time the CPU needs and can lower core clocks while the CPU " +
                "keeps up with the GPU: less heat. ECO also asks Android to save power (Android 15+). On by " +
                "default. Also switchable in the game.",
                "Android дізнається, скільки часу кадру потрібно CPU, і може знижувати частоти ядер, поки CPU встигає за " +
                "GPU: менше нагрівання. «Економ» — ще й прохання берегти енергію (Android 15+). За замовчуванням увімкнено. " +
                "Перемикається і в грі."),
            Cyber.DIM, 11f,
        ))
        col.addView(pace, ui.panelLp())
        return col
    }

    /**
     * shader_cache/v<N>/gpu_faults.txt: one "<tag> e<epoch> d=<driver> <context>" line per GPU fault the runtime blamed
     * on a shader. With two lines for one driver (runtime kGpuFaultStrikes) the shader runs there as an empty stub
     * and the picture is incomplete: in 0.1.176-0.1.189 the volumetric fog (cs:9e8b) was such a stub on Turnip for
     * hours unnoticed. The list is shown here with a reset. Lines of an older retry epoch still show until the next
     * game start drops them.
     */
    private fun addGpuFaultNote(panel: LinearLayout) {
        val files = shaderCacheDir().listFiles { f -> f.isDirectory && f.name.matches(Regex("v\\d+")) }
            ?.map { File(it, "gpu_faults.txt") }?.filter { it.isFile } ?: emptyList()
        val counts = LinkedHashMap<String, Int>()
        for (f in files) {
            val lines = try { f.readLines() } catch (_: Exception) { emptyList() }
            for (line in lines) {
                val parts = line.trim().split(' ')
                val tag = parts.firstOrNull() ?: continue
                if (tag.length != 15 || tag[2] != ':') continue
                val drv = parts.firstOrNull { it.startsWith("d=") }?.substring(2) ?: tr("driver not recorded", "драйвер не записано")
                val key = "$tag ($drv)"
                counts[key] = (counts[key] ?: 0) + 1
            }
        }
        if (counts.isEmpty()) return
        val stubs = counts.count { it.value >= 2 }
        val list = counts.entries.joinToString("\n") { (k, n) ->
            tr("  $k: $n faults — ", "  $k: збоїв $n — ") +
                if (n >= 2) tr("DISABLED (stub)", "ВИМКНЕНО (заглушка)") else tr("works, under suspicion", "працює, під підозрою")
        }
        val note = ui.body(
            (if (stubs > 0) tr("Shaders disabled after GPU faults: the in-game picture is incomplete (for example, cs:9e8b is " +
                "the volumetric fog). ",
                "Шейдери, вимкнені після збоїв GPU: картинка в грі неповна (наприклад, cs:9e8b — " +
                "об’ємний туман). ") else tr("Shaders suspected in GPU faults. ", "Шейдери, на які падала підозра при збоях GPU. ")) +
                tr("A reset brings them back; if a shader really crashes the GPU, it is disabled again after two " +
                    "faults.\n$list",
                    "Скидання поверне їх; якщо шейдер справді валить GPU, після двох збоїв він вимкнеться знову.\n$list"),
            if (stubs > 0) Cyber.RED else Cyber.MUTED, 11.5f,
        )
        panel.addView(note)
        var del: View? = null
        del = ui.ghost(tr("Reset the GPU fault list", "Скинути список збоїв GPU"), Cyber.RED) {
            val ok = files.all { !it.exists() || it.delete() }
            note.text = if (ok) tr("GPU fault list reset: all shaders run for real from the next start.",
                "Список збоїв GPU скинуто: усі шейдери працюють по-справжньому з наступного запуску.")
            else tr("Could not delete the GPU fault list (is the game running?).",
                "Не вдалося видалити список збоїв GPU (гра запущена?).")
            note.setTextColor(Cyber.MUTED)
            if (ok) del?.visibility = View.GONE
        }
        panel.addView(del, ui.full(View(this), 8))
    }

    // ---- frame generation (LSFG) ----

    /** The player's own Lossless.dll, copied into the app's data (never part of the APK). */
    private fun lsfgDll(): File = File(dataDir(), "lsfg/Lossless.dll")

    private fun buildFrameGenPanel(): View {
        val fg = ui.panel(Cyber.YELLOW)
        fg.addView(ui.header("03", tr("Frame generation", "Генерація кадрів"), "LSFG"))
        fg.addView(ui.body(
            tr("Frames inserted between the game's frames by LSFG (Lossless Scaling 3.1). Its shaders come from your " +
                "own Lossless.dll (in the folder of the Lossless Scaling program installed through Steam), which is " +
                "not part of the app: without it there is no frame generation.",
                "Проміжні кадри між кадрами гри — LSFG (Lossless Scaling 3.1). Шейдери беруться з вашого файлу " +
                "Lossless.dll (тека встановленої у Steam програми Lossless Scaling), до застосунку він не входить: " +
                "без нього генерації кадрів немає."),
            Cyber.MUTED, 11.5f,
        ))
        lsfgStatusText = TextView(this).apply {
            textSize = 11f
            typeface = Cyber.MONO
            setPadding(0, dp(8), 0, 0)
        }
        fg.addView(lsfgStatusText)
        fg.addView(ui.row(
            ui.ghost(tr("Choose Lossless.dll", "Вибрати Lossless.dll"), Cyber.CYAN) {
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "*/*"
                }, REQ_PICK_LSFG)
            },
            ui.ghost(tr("Delete", "Видалити"), Cyber.RED) {
                File(dataDir(), "lsfg").deleteRecursively()
                refreshLsfg()
                refreshStatus()
            },
        ))
        fg.addView(ui.label(tr("Frame multiplier", "Множник кадрів")))
        val (mult, setMult) = ui.segmented(LiveSettings.FRAME_GEN_LABELS,
            LiveSettings.FRAME_GEN_VALUES.indexOf(live.frameGen).coerceAtLeast(0)) { i ->
            live.frameGen = LiveSettings.FRAME_GEN_VALUES[i]
            savePrefs()
            refreshStatus()
        }
        fg.addView(mult)
        fg.addView(ui.label(tr("Motion field resolution (Flow Scale, LSFG only)", "Роздільна здатність поля руху (Flow Scale, лише LSFG)")))
        val (flow, setFlow) = ui.segmented(LiveSettings.FG_FLOW_VALUES.map { "$it %" },
            LiveSettings.FG_FLOW_VALUES.indexOf(live.fgFlow).coerceAtLeast(0)) { i ->
            live.fgFlow = LiveSettings.FG_FLOW_VALUES[i]
            savePrefs()
        }
        fg.addView(flow)
        fg.addView(ui.label(tr("Mode", "Режим")))
        val (perf, setPerf) = ui.segmented(listOf("PERFORMANCE", "QUALITY"), if (live.fgPerformance) 0 else 1) { i ->
            live.fgPerformance = i == 0
            savePrefs()
        }
        fg.addView(perf)
        liveSync += {
            setMult(LiveSettings.FRAME_GEN_VALUES.indexOf(live.frameGen).coerceAtLeast(0))
            setFlow(LiveSettings.FG_FLOW_VALUES.indexOf(live.fgFlow).coerceAtLeast(0))
            setPerf(if (live.fgPerformance) 0 else 1)
        }
        fg.addView(ui.body(tr("Smoother picture, but the response comes one game frame later, and generation takes GPU time. " +
            "The first LSFG start with a new DLL translates the shaders (a few seconds, in the background). Mode: " +
            "LSFG's performance / quality network. All of this can also be switched in the game.",
            "Плавніша картинка, але відгук пізніше на кадр гри, і генерація займає час GPU. Перший запуск " +
            "LSFG з новим DLL транслює шейдери (кілька секунд, у фоні). Режим: мережа LSFG продуктивність / " +
            "якість. Усе це перемикається і в грі."),
            Cyber.DIM, 11f))

        // The game's own frame generation (its "MetalFX" setting): which generator makes the frame (0.1.201).
        fg.addView(ui.label(tr("Game frame generation (MetalFX): generator", "Генерація кадрів гри (MetalFX): генератор"), top = 10))
        val (gfgSeg, setGfg) = ui.segmented(LiveSettings.GAME_FG_LABELS, LiveSettings.gameFgIndex(live.gameFgEngine),
            Cyber.CYAN) { i ->
            live.gameFgEngine = LiveSettings.GAME_FG_CHOICES[i]
            live.save(this)
        }
        fg.addView(gfgSeg, ui.full(gfgSeg, 8))
        liveSync += { setGfg(LiveSettings.gameFgIndex(live.gameFgEngine)) }
        fg.addView(ui.body(tr("Works when Graphics → Frame Generation → MetalFX is chosen in the game. The frame is built " +
            "without the interface, between two real ones, and shown before the new one (as MetalFX does); the " +
            "game draws the interface over it itself. METALFX: as the game intends, from the game's motion " +
            "vectors (with the MetalFX upscaler) and depth, from the camera without them. CAMERA: from camera " +
            "motion only (moving objects stand still). LSFG: on the frame without the interface (needs " +
            "Lossless.dll); the multiplier above can stay off. Also switchable in the game.",
            "Працює, коли в грі вибрано Графіка → Генерація кадрів → MetalFX. Кадр будується без " +
            "інтерфейсу — між двома справжніми, показується перед новим (як у MetalFX); інтерфейс гра малює " +
            "поверх сама. METALFX: як задумано у грі — за векторами руху гри (при апскейлері MetalFX) і " +
            "глибиною, без них — за камерою. КАМЕРА: лише за рухом камери (рухомі об’єкти стоять). LSFG: на " +
            "кадрі без інтерфейсу (потрібен Lossless.dll); множник вище можна залишити вимкненим. Перемикається і в " +
            "грі."), Cyber.DIM, 11f))

        // The game's FSR 3 frame generation: always in the game's Frame Generation menu since 0.1.243 (0.1.238-0.1.242
        // behind a launcher test switch). It needs AMD FSR 3 in Resolution Scaling (the game's own upscaler, which
        // gives the generator its sizes; always listed and the first-run default since 0.1.241).
        fg.addView(ui.label(tr("Game frame generation (FSR 3)", "Генерація кадрів гри (FSR 3)"), top = 10))
        fg.addView(ui.body(tr("In the game: Graphics → Resolution Scaling = AMD FSR 3, then Frame Generation = FSR 3. " +
            "With MetalFX or FSR 2 scaling the generator has no frame size and its extra frames are copies. The game " +
            "paces the two frames itself. While any frame generation runs, the screen is asked for its fastest " +
            "refresh rate if the system allows it.",
            "У грі: Графіка → Масштабування = AMD FSR 3, потім Генерація кадрів = FSR 3. З MetalFX або FSR 2 " +
            "у генератора немає розміру кадру, і додані кадри будуть копіями. Кадри за часом розставляє сама " +
            "гра. Поки працює будь-яка генерація кадрів, в екрана запитується максимальна частота, якщо система " +
            "її дозволяє."), Cyber.DIM, 11f))
        return fg
    }

    private fun refreshLsfg() {
        if (!::lsfgStatusText.isInitialized) return
        val f = lsfgDll()
        if (f.exists()) {
            lsfgStatusText.text = tr("Lossless.dll: ${f.length() / 1024} KiB, installed", "Lossless.dll: ${f.length() / 1024} KiB, встановлено")
            lsfgStatusText.setTextColor(Cyber.GREEN)
        } else {
            lsfgStatusText.text = tr("Lossless.dll not chosen: frame generation (LSFG) is unavailable",
                "Lossless.dll не вибрано — генерація кадрів (LSFG) недоступна")
            lsfgStatusText.setTextColor(Cyber.YELLOW)
        }
    }

    /** Copies the picked file into the app's data after checking that it is a Windows DLL. */
    private fun installLsfgDll(uri: Uri) {
        val name = displayName(uri)
        Thread {
            val result = runCatching {
                val dir = File(dataDir(), "lsfg").apply { mkdirs() }
                val tmp = File(dir, "Lossless.dll.tmp")
                contentResolver.openInputStream(uri)?.use { input -> tmp.outputStream().use { input.copyTo(it) } }
                    ?: error(tr("the file cannot be opened", "файл не відкривається"))
                val head = ByteArray(2)
                tmp.inputStream().use { it.read(head) }
                if (tmp.length() < 64 * 1024 || head[0] != 'M'.code.toByte() || head[1] != 'Z'.code.toByte()) {
                    tmp.delete()
                    error(tr("this is not Lossless.dll (no MZ header, or the file is too small)",
                        "це не Lossless.dll (немає заголовка MZ або файл надто малий)"))
                }
                val target = lsfgDll()
                target.delete()
                // The translated shaders belong to the previous file.
                File(dir, "shaders.cache").delete()
                if (!tmp.renameTo(target)) error(tr("could not save the file", "не вдалося зберегти файл"))
                target.length()
            }
            runOnUiThread {
                result.onSuccess { size ->
                    Toast.makeText(this, tr("$name installed (${size / 1024} KiB)", "$name встановлено (${size / 1024} KiB)"), Toast.LENGTH_LONG).show()
                }.onFailure { e ->
                    AlertDialog.Builder(this).setTitle("Lossless.dll").setMessage("$name: ${e.message}")
                        .setPositiveButton("OK", null).show()
                }
                refreshLsfg()
                refreshStatus()
            }
        }.start()
    }

    // ---- drivers ----

    private fun refreshDrivers() {
        val drivers = DriverStore.list(this)
        if (driverId.isNotEmpty() && drivers.none { it.id == driverId }) {
            driverId = DriverStore.SYSTEM_ID
            savePrefs()
        }
        driversBox.removeAllViews()
        driversBox.addView(driverRow(null))
        drivers.forEach { driversBox.addView(driverRow(it)) }
        refreshStatus()
    }

    private fun driverRow(d: DriverStore.Driver?): View {
        val id = d?.id ?: DriverStore.SYSTEM_ID
        val on = id == driverId
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = CutCornerDrawable(
                if (on) 0x1AFCEE0A else 0x00000000,
                if (on) Cyber.YELLOW else Cyber.LINE,
                dp(1).toFloat(), dp(10).toFloat(),
            )
            setPadding(dp(12), dp(10), dp(8), dp(10))
            setOnClickListener { chooseDriver(d) }
        }
        row.addView(TextView(this).apply {
            text = if (on) "◉" else "○"
            setTextColor(if (on) Cyber.YELLOW else Cyber.DIM)
            textSize = 18f
            setPadding(0, 0, dp(10), 0)
        })
        val texts = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        texts.addView(TextView(this).apply {
            text = d?.name ?: tr("System driver", "Системний драйвер")
            setTextColor(if (on) Cyber.YELLOW else Cyber.TEXT)
            textSize = 14f
            typeface = Cyber.SANS_MED
        })
        val meta = if (d == null) {
            "VENDOR HAL · /vendor/lib64/hw"
        } else {
            listOf(d.vendor, d.driverVersion, "${d.sizeBytes / (1024 * 1024)} MiB", d.libraryName)
                .filter { it.isNotBlank() }.joinToString(" · ")
        }
        texts.addView(TextView(this).apply {
            text = meta.uppercase()
            setTextColor(Cyber.MUTED)
            textSize = 9.5f
            typeface = Cyber.MONO
            setPadding(0, dp(2), 0, 0)
        })
        if (d != null && d.description.isNotBlank() && d.description != d.name) {
            texts.addView(TextView(this).apply {
                text = d.description
                setTextColor(Cyber.DIM)
                textSize = 11f
                maxLines = 2
                setPadding(0, dp(3), 0, 0)
            })
        }
        if (d != null && d.minApi > Build.VERSION.SDK_INT) {
            texts.addView(TextView(this).apply {
                text = tr("NEEDS ANDROID API ${d.minApi}+", "ПОТРІБЕН ANDROID API ${d.minApi}+")
                setTextColor(Cyber.RED)
                textSize = 9.5f
                typeface = Cyber.MONO_BOLD
            })
        }
        row.addView(texts, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        if (d != null) {
            row.addView(TextView(this).apply {
                text = "✕"
                setTextColor(Cyber.RED)
                textSize = 16f
                gravity = Gravity.CENTER
                setPadding(dp(12), dp(6), dp(6), dp(6))
                setOnClickListener { confirmDeleteDriver(d) }
            })
        }
        return LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, dp(4), 0, dp(4))
            addView(row)
        }
    }

    private fun chooseDriver(d: DriverStore.Driver?) {
        driverId = d?.id ?: DriverStore.SYSTEM_ID
        savePrefs()
        refreshDrivers()
        if (d != null && d.minApi > Build.VERSION.SDK_INT) {
            Toast.makeText(this, tr("The driver needs API ${d.minApi}+, this device has ${Build.VERSION.SDK_INT}",
                "Драйвер розрахований на API ${d.minApi}+, у вас ${Build.VERSION.SDK_INT}"), Toast.LENGTH_LONG).show()
        }
    }

    private fun confirmDeleteDriver(d: DriverStore.Driver) {
        AlertDialog.Builder(this)
            .setTitle(tr("Delete the driver?", "Видалити драйвер?"))
            .setMessage(tr("${d.name}\n${d.dir.absolutePath}\n\nThe driver's files will be deleted from the app's storage.",
                "${d.name}\n${d.dir.absolutePath}\n\nФайли драйвера буде видалено зі сховища застосунку."))
            .setPositiveButton(tr("Delete", "Видалити")) { _, _ ->
                if (!DriverStore.delete(this, d.id)) Toast.makeText(this, tr("Could not delete", "Не вдалося видалити"), Toast.LENGTH_SHORT).show()
                if (driverId == d.id) driverId = DriverStore.SYSTEM_ID
                savePrefs()
                refreshDrivers()
            }
            .setNegativeButton(tr("Cancel", "Скасувати"), null)
            .show()
    }

    private fun pickDriverZip() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
            putExtra(Intent.EXTRA_MIME_TYPES, arrayOf("application/zip", "application/x-zip-compressed", "application/octet-stream"))
        }
        startActivityForResult(intent, REQ_PICK_DRIVER)
    }

    private fun displayName(uri: Uri): String {
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0)?.let { return it }
        }
        return uri.lastPathSegment?.substringAfterLast('/') ?: "file"
    }

    private fun installDriver(uri: Uri) {
        val name = displayName(uri)
        val progress = AlertDialog.Builder(this)
            .setTitle(tr("Installing the driver", "Встановлення драйвера"))
            .setMessage(tr("Unpacking $name…", "Розпакування $name…"))
            .setCancelable(false)
            .show()
        Thread {
            val result = runCatching { DriverStore.install(this, uri, name) }
            runOnUiThread {
                progress.dismiss()
                result.onSuccess { d ->
                    driverId = d.id
                    savePrefs()
                    refreshDrivers()
                    Toast.makeText(this, tr("Installed and selected: ${d.name}", "Встановлено і вибрано: ${d.name}"), Toast.LENGTH_LONG).show()
                }.onFailure { e ->
                    AlertDialog.Builder(this)
                        .setTitle(tr("Could not install", "Не вдалося встановити"))
                        .setMessage("$name\n\n${e.message ?: e.javaClass.simpleName}")
                        .setPositiveButton("OK", null)
                        .show()
                }
            }
        }.start()
    }

    // ---------------------------------------------------------------- page: system

    private fun buildSystemPage(): View {
        val col = pageColumn()
        val p = prefs()

        val access = ui.panel(Cyber.RED)
        access.addView(ui.header("01", tr("File access", "Доступ до файлів"), "STORAGE"))
        permStatusText = ui.body("", Cyber.TEXT, 12.5f)
        access.addView(permStatusText)
        permButton = ui.ghost(tr("Grant all-files access", "Надати доступ до всіх файлів"), Cyber.YELLOW) {
            startActivityForResult(
                Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")),
                REQ_MANAGE_STORAGE,
            )
        }
        access.addView(permButton, ui.full(View(this), 10))
        col.addView(access, ui.panelLp())

        val game = ui.panel(Cyber.YELLOW)
        game.addView(ui.header("02", tr("Files", "Файли"), "PATHS"))
        game.addView(ui.label(tr("Game folder (contains Cyberpunk2077.app)", "Тека гри (містить Cyberpunk2077.app)"), top = 0))
        pathEdit = ui.input(p.getString(LogStorage.KEY_GAME_ROOT, LogStorage.DEFAULT_GAME_ROOT) ?: "")
        game.addView(pathEdit)
        game.addView(ui.row(
            ui.ghost(tr("Choose folder", "Вибрати теку")) { startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_PICK_TREE) },
            ui.ghost(tr("Check", "Перевірити"), Cyber.YELLOW) {
                // Every game file, with the list of what is missing.
                savePrefs()
                refreshStatus()
                checkGameFiles(force = true) { showFilesReport(it) }
            },
        ))
        gameStatusText = TextView(this).apply {
            textSize = 11f
            typeface = Cyber.MONO
            setPadding(0, dp(10), 0, 0)
        }
        game.addView(gameStatusText)
        game.addView(ui.body(tr("Logs are written to the game folder, subfolder logs.",
            "Логи пишуться в теку гри, підтека logs."), Cyber.MUTED, 11f))
        col.addView(game, ui.panelLp())

        val language = ui.panel(Cyber.CYAN)
        language.addView(ui.header("03", tr("Game language", "Мова гри"), "LOCALIZATION"))
        language.addView(ui.label(tr("Game text and subtitles; applies on next launch", "Текст і субтитри гри; застосується при наступному запуску"), top = 0))
        lateinit var gameLanguageButton: Button
        gameLanguageButton = ui.ghost(gameLanguageLabel(), Cyber.CYAN) {
            chooseGameLanguage(gameLanguageButton)
        }
        language.addView(gameLanguageButton, ui.full(View(this), 0))
        language.addView(ui.body(
            tr("Automatic follows the phone language when the game has that text pack; otherwise it uses English. " +
                "Choosing a language changes OnScreen and Subtitles at launch and keeps the current voice-over.",
                "Автоматичний режим наслідує мову телефона, якщо в грі є відповідний текстовий пакет; інакше " +
                "використовується англійська. Вибір змінює OnScreen і Subtitles при запуску, поточна озвучка зберігається."),
            Cyber.DIM, 11f,
        ))
        col.addView(language, ui.panelLp())

        val ingame = ui.panel(Cyber.CYAN)
        ingame.addView(ui.header("03", tr("In game", "У грі"), "HUD / PAD"))
        ingame.addView(ui.label(tr("HUD over the game", "HUD поверх гри"), top = 0))
        val (hud, setHud) = ui.segmented(LiveSettings.HUD_LABELS, live.hudMode) { i ->
            live.hudMode = i
            live.save(this)
        }
        ingame.addView(hud)
        ingame.addView(ui.body(tr("FPS (default): one line; FULL: also temperatures (coloured by heat) and CPU / GPU / RAM load; " +
                "+ LOG: the last lines of the log.",
                "FPS (за замовчуванням) — один рядок; Повний — ще температури (колір за нагріванням) і навантаження CPU / GPU / " +
                "ОЗП; + Лог — останні рядки логу."),
            Cyber.DIM, 11f))
        ingame.addView(ui.divider())
        val (padRow, padSw) = ui.toggle(tr("Touch controls", "Сенсорне керування"),
            tr("On-screen gamepad. A USB / Bluetooth controller is picked up automatically and hides the " +
                "on-screen one.",
                "Екранний геймпад. Контролер по USB / Bluetooth підхоплюється сам і ховає екранний."),
            live.padEnabled) { live.padEnabled = it; live.save(this) }
        ingame.addView(padRow)
        ingame.addView(ui.label(tr("Control scheme", "Схема керування"), top = 4))
        val (schemeSeg, setScheme) = ui.segmented(LiveSettings.SCHEME_LABELS, live.controlScheme) { i ->
            live.controlScheme = i
            live.save(this)
        }
        ingame.addView(schemeSeg)
        ingame.addView(ui.body(tr("GAMEPAD: a virtual Xbox controller. TOUCH: touches act as the game's mouse and keyboard " +
            "(stick = WASD, a free swipe = look, buttons = keys; in menus a tap clicks, two fingers scroll). The buttons " +
            "follow the game's default PC key bindings. Move and resize the buttons of either scheme in the game: gear → " +
            "Edit layout.",
            "ГЕЙМПАД — віртуальний контролер Xbox. ДОТИКИ — дотики працюють як миша і клавіатура гри (стік = WASD, " +
            "вільний свайп = огляд, кнопки = клавіші; у меню дотик = клацання, два пальці = прокручування). Кнопки " +
            "відповідають стандартним клавішам ПК-версії. Положення і розмір кнопок обох схем змінюються у грі: " +
            "шестерня → «Змінити розкладку»."), Cyber.DIM, 11f))
        val (sens, sensBar) = ui.slider(tr("Look sensitivity (touch)", "Чутливість огляду (дотики)"),
            LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.lookSens, { "$it %" },
            onChange = { live.lookSens = it },
            onDone = { live.save(this) },
            step = 10,
        )
        ingame.addView(sens)
        ingame.addView(ui.row(
            ui.ghost(tr("Reset gamepad layout", "Скинути розкладку геймпада"), Cyber.RED) {
                resetControlLayout(ControlLayout.SCHEME_PAD)
            },
            ui.ghost(tr("Reset touch layout", "Скинути розкладку дотиків"), Cyber.RED) {
                resetControlLayout(ControlLayout.SCHEME_TOUCH)
            },
        ))
        ingame.addView(ui.label(tr("Auto-hide when not touched", "Автоприховування без дотиків"), top = 4))
        val (hide, setHide) = ui.segmented(LiveSettings.AUTO_HIDE_LABELS,
            LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0)) { i ->
            live.padAutoHideSec = LiveSettings.AUTO_HIDE_SECONDS[i]
            live.save(this)
        }
        ingame.addView(hide)
        val (opacity, opacityBar) = ui.slider(tr("Opacity", "Непрозорість"), 20, 100, live.padOpacity, { "$it %" },
            onChange = { live.padOpacity = it },
            onDone = { live.save(this) },
            step = 5,
        )
        ingame.addView(opacity)
        ingame.addView(ui.body(tr("Hidden buttons keep working: the first touch both presses them and brings them back. The gear at " +
            "the bottom centre opens the settings right in the game.",
            "Приховані кнопки продовжують працювати: перший дотик і натискає, і повертає їх на екран. " +
            "Шестерня внизу по центру відкриває налаштування прямо в грі."), Cyber.DIM, 11f))
        liveSync += {
            setHud(live.hudMode)
            if (padSw.isChecked != live.padEnabled) padSw.isChecked = live.padEnabled
            setScheme(live.controlScheme)
            syncBar(sensBar, ui.sliderProgress(live.lookSens, LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, 10))
            setHide(LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0))
            syncBar(opacityBar, ui.sliderProgress(live.padOpacity, 20, 100, 5))
        }
        col.addView(ingame, ui.panelLp())

        val ram = ui.panel(Cyber.RED)
        ram.addView(ui.header("04", tr("Memory for the game", "Пам’ять для гри"), "RAM"))
        val (ramSeg, _) = ui.segmented(GAME_RAM_LABELS, GAME_RAM_OPTIONS_MB.indexOf(gameRamMb).coerceAtLeast(0)) { i ->
            gameRamMb = GAME_RAM_OPTIONS_MB[i]
            savePrefs()
            refreshStatus()
        }
        ram.addView(ramSeg)
        ram.addView(ui.body(
            tr("How much memory the game may use. Below 10 GB the game turns on its low-memory mode (shorter " +
                "resource cache, less vegetation, fewer people and cars). On top of that the texture detail is " +
                "capped: 8 GB at most Medium, 6 GB at most Low, 4 GB one step below Low (each step needs about 4 " +
                "times less memory for large textures; the in-game menu keeps showing your choice), and the ray " +
                "tracing BLAS cache gets 700 / 525 / 350 MiB. Render targets, geometry and the game's CPU memory " +
                "do not depend on it. AUTO: the phone's own RAM (below 10 GB the limits of the nearest value " +
                "apply). Applies when the game starts.",
                "Скільки пам’яті може займати гра. Менше 10 ГБ — гра вмикає свій режим браку пам’яті " +
                "(коротший кеш ресурсів, рідша рослинність, натовп і машини). Понад це обмежується " +
                "деталізація текстур: 8 ГБ — не вище «Середнього», 6 ГБ — не вище «Низького», 4 ГБ — ще на щабель " +
                "нижче «Низького» (кожен щабель — приблизно в 4 рази менше пам’яті на великі текстури; меню гри " +
                "й далі показує ваш вибір), а кеш BLAS трасування променів отримує 700 / 525 / 350 МіБ. " +
                "Рендер-таргети, геометрія та пам’ять гри на CPU від налаштування не залежать. АВТО — пам’ять телефона " +
                "(менше 10 ГБ — обмеження найближчого значення). Застосовується під час запуску гри."),
            Cyber.DIM, 11f,
        ))
        col.addView(ram, ui.panelLp())

        val cpu = ui.panel(Cyber.YELLOW)
        cpu.addView(ui.header("06", tr("CPU cores", "Ядра CPU"), "AFFINITY"))
        val cpuStatus = ui.body("", Cyber.TEXT, 12f)
        fun cpuText() { cpuStatus.text = tr("Cores available to the game: ${live.cpuSummary()}", "Грі доступні ядра: ${live.cpuSummary()}") }
        cpuText()
        cpu.addView(cpuStatus)
        val (grid, repaintCores) = ui.chips(LiveSettings.coreLabels(), 4, isOn = { live.coreEnabled(it) }) { i ->
            if (live.toggleCore(i)) { live.save(this); cpuText() }
            else Toast.makeText(this, tr("At least one core must stay on", "Має залишитися хоча б одне ядро"), Toast.LENGTH_SHORT).show()
        }
        cpu.addView(grid, ui.full(View(this), 8))
        cpu.addView(ui.ghost(tr("All cores", "Усі ядра"), Cyber.CYAN) {
            live.cpuMask = 0L
            live.save(this)
            cpuText()
            repaintCores()
        }, ui.full(View(this), 8))
        cpu.addView(ui.body(tr("All by default. The game does not use disabled cores (none of its threads). The clock shown is " +
            "the core's maximum. Also changeable in the game.",
            "За замовчуванням — усі. Вимкнені ядра гра не використовує (усі її потоки). Частота — " +
            "максимум ядра. Змінюється і в грі."), Cyber.DIM, 11f))
        liveSync += { cpuText(); repaintCores() }
        col.addView(cpu, ui.panelLp())

        val about = ui.panel(Cyber.DIM)
        about.addView(ui.header("06", tr("About", "Про програму"), "BUILD"))
        about.addView(ui.stat(tr("Version", "Версія"), appVersion(), Cyber.TEXT))
        about.addView(ui.stat(tr("Package", "Пакет"), packageName, Cyber.TEXT))
        about.addView(ui.stat(tr("Device", "Пристрій"), "${Build.MANUFACTURER} ${Build.MODEL}", Cyber.TEXT))
        about.addView(ui.stat("Android", "${Build.VERSION.RELEASE} (SDK ${Build.VERSION.SDK_INT})", Cyber.TEXT))
        about.addView(ui.stat("SoC", SocNames.display(), Cyber.TEXT))
        about.addView(ui.stat("CPU", LiveSettings.coreClassesText(), Cyber.TEXT))
        if (DEVICE_RAM_MB > 0) {
            about.addView(ui.stat("RAM", String.format(Locale.US, tr("%.1f GB", "%.1f ГБ"), DEVICE_RAM_MB / 1024.0), Cyber.TEXT))
        }
        col.addView(about, ui.panelLp())
        return col
    }

    private fun gameLanguageLabel(): String {
        val effective = GameLanguage.resolve(gameLanguage, File(pathEdit.text.toString().trim()))
        val native = GameLanguage.entry(effective).nativeName
        return if (gameLanguage == GameLanguage.AUTO) "${tr("Automatic", "Автоматически")} · $native"
        else native
    }

    private fun chooseGameLanguage(button: Button) {
        val languages = GameLanguage.supported
        val gameRoot = File(pathEdit.text.toString().trim())
        val available = GameLanguage.availableTextLocales(gameRoot)
        val automatic = "${tr("Automatic", "Автоматически")} · ${GameLanguage.entry(GameLanguage.resolve(GameLanguage.AUTO, gameRoot)).nativeName}"
        val missing = tr("text pack missing", "нет текстового пакета")
        val labels = listOf(automatic) + languages.map { language ->
            if (language.tag in available) language.nativeName
            else "${language.nativeName} · $missing"
        }
        val selected = if (gameLanguage == GameLanguage.AUTO) 0
        else languages.indexOfFirst { it.tag == gameLanguage }.let { if (it < 0) 0 else it + 1 }
        AlertDialog.Builder(this)
            .setTitle(tr("Game language", "Язык игры"))
            .setSingleChoiceItems(labels.toTypedArray(), selected) { dialog, which ->
                gameLanguage = if (which == 0) GameLanguage.AUTO else languages[which - 1].tag
                savePrefs()
                button.text = gameLanguageLabel()
                dialog.dismiss()
                if (gameLanguage != GameLanguage.AUTO && gameLanguage !in available) {
                    Toast.makeText(
                        this,
                        "${GameLanguage.entry(gameLanguage).nativeName}: " +
                            tr("text pack missing from the selected game folder", "в выбранной папке игры нет текстового пакета"),
                        Toast.LENGTH_LONG,
                    ).show()
                }
            }
            .setNegativeButton(tr("Cancel", "Отмена"), null)
            .show()
    }

    private fun syncBar(bar: SeekBar, progress: Int) {
        if (bar.progress != progress) bar.progress = progress
    }

    // ---------------------------------------------------------------- page: debug

    private fun buildDebugPage(): View {
        val col = pageColumn()

        val master = ui.panel(Cyber.RED)
        master.addView(ui.header("01", tr("Debug mode", "Режим відладки"), "DEBUG"))
        master.addView(ui.toggle(
            tr("Apply debug settings", "Застосовувати відладочні параметри"),
            tr("Off: the game starts clean, with no time limit, no TU_DEBUG / TU_AUTOTUNE / IR3 flags, no debug " +
                "logs, shader debugging or performance diagnostics. The values below stay saved.",
                "Вимк — гра запускається чисто: без ліміту часу, без флагів TU_DEBUG / TU_AUTOTUNE / IR3, без " +
                "debug-логів, відладки шейдерів і діагностики продуктивності. Самі значення нижче зберігаються."),
            debugMode,
        ) { on ->
            debugMode = on
            debugBody.visibility = if (on) View.VISIBLE else View.GONE
            savePrefs()
            refreshStatus()
        }.first)
        col.addView(master, ui.panelLp())

        debugBody = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = if (debugMode) View.VISIBLE else View.GONE
        }
        col.addView(debugBody)

        val run = ui.panel(Cyber.YELLOW)
        run.addView(ui.header("02", tr("Diagnostic run", "Діагностичний прогін"), "SIGALRM"))
        val limits = listOf(0, 15, 30)
        val (seg, _) = ui.segmented(listOf(tr("NO LIMIT", "БЕЗ ЛІМІТУ"), tr("15 SEC", "15 СЕК"), tr("30 SEC", "30 СЕК")), limits.indexOf(alarmSec).coerceAtLeast(0)) { i ->
            alarmSec = limits[i]
            savePrefs()
            refreshStatus()
        }
        run.addView(seg)
        run.addView(ui.body(tr("15 / 30 sec: the game quits by itself on the timer and writes a report to the log.",
            "15 / 30 сек — гра сама завершується за таймером і пише звіт у лог."), Cyber.DIM, 11f))
        debugBody.addView(run, ui.panelLp())

        val diag = ui.panel(Cyber.CYAN)
        diag.addView(ui.header("03", tr("Logs and diagnostics", "Логи і діагностика"), "DIAG"))
        diag.addView(ui.toggle(tr("Performance diagnostics", "Діагностика продуктивності"),
            tr("Frame GPU profile (GPU top), driver shader statistics and ir3 dumps in the log. Needed to " +
                "analyse logs; it has some overhead.",
                "GPU-профіль кадру (GPU top), статистика шейдерів драйвера і дампи ir3 в лозі. Потрібна для аналізу " +
                "логів; має накладні витрати."), perfDiag) {
            perfDiag = it; savePrefs(); refreshStatus()
        }.first)
        diag.addView(ui.toggle(tr("Verbose debug logs", "Докладні debug-логи"), tr("CYP_LOGD: many more lines in the log", "CYP_LOGD: помітно більше рядків у лозі"), debugLog) {
            debugLog = it; savePrefs(); refreshStatus()
        }.first)
        diag.addView(ui.toggle(tr("Shader debugging", "Відладка шейдерів"),
            tr("AIR dump of all stubs and a purple screen-output test", "Дамп AIR усіх заглушок і фіолетовий тест виводу на екран"), shaderDebug) {
            shaderDebug = it; savePrefs(); refreshStatus()
        }.first)
        diag.addView(ui.toggle(tr("GPU breadcrumbs", "GPU breadcrumbs"),
            tr("For GPU crashes (DEVICE_LOST): marks every pass, dispatch and draw on the GPU, so the log names the one " +
                "that crashed and its buffers. Slower. Without it, only the run right after a crash records them.",
                "Для падінь GPU (DEVICE_LOST): мітка після кожного проходу, dispatch і draw, і лог називає той, на " +
                "якому GPU упав, та його буфери. Повільніше. Без неї мітки пише лише запуск одразу після падіння."),
            gpuBreadcrumbs) {
            gpuBreadcrumbs = it; savePrefs(); refreshStatus()
        }.first)
        diag.addView(ui.toggle(tr("Present timing (experimental)", "Present timing (експеримент)"),
            tr("Create the device with VK_KHR_present_id2 / present_wait2 / VK_EXT_present_timing and log the " +
                "swapchain timing properties. Presents are unchanged in this step; drivers without the extensions " +
                "stay off. A/B it before enabling by default.",
                "Створити пристрій з VK_KHR_present_id2 / present_wait2 / VK_EXT_present_timing і залогувати " +
                "властивості таймінгу swapchain. Present-виклик у цьому кроці не змінюється; драйвери без розширень " +
                "лишаються вимкненими. Спершу A/B, потім вмикати за замовчуванням."), presentTiming) {
            presentTiming = it; savePrefs(); refreshStatus()
        }.first)
        debugBody.addView(diag, ui.panelLp())

        val tu = ui.panel(Cyber.YELLOW)
        tu.addView(ui.header("04", "Turnip / ir3", "MESA"))
        tu.addView(ui.body(tr("Environment variables of the Mesa Turnip driver. Proprietary Qualcomm drivers ignore them; old " +
            "Turnip builds skip flags they do not know.",
            "Змінні середовища драйвера Mesa Turnip. Пропрієтарні драйвери Qualcomm їх ігнорують; " +
            "старі збірки Turnip незнайомі флаги пропускають."), Cyber.MUTED, 11.5f))
        tuDebugValue = TextView(this).apply {
            setTextColor(Cyber.CYAN)
            textSize = 11.5f
            typeface = Cyber.MONO_BOLD
            background = CutCornerDrawable(0xFF0A0B10.toInt(), Cyber.LINE, dp(1).toFloat(), dp(8).toFloat())
            setPadding(dp(12), dp(10), dp(12), dp(10))
        }
        tu.addView(tuDebugValue, ui.full(View(this), 10))
        tu.addView(ui.row(
            ui.ghost(tr("Bannerlator preset", "Пресет Bannerlator"), Cyber.YELLOW) {
                tuFlags.clear()
                tuFlags += TuDebugFlags.BANNERLATOR_PRESET
                tuChecks.forEach { (name, cb) -> cb.isChecked = name in tuFlags }
                refreshTuDebug()
                savePrefs()
            },
            ui.ghost(tr("Reset", "Скинути"), Cyber.RED) {
                tuFlags.clear()
                tuChecks.values.forEach { it.isChecked = false }
                tuDebugExtra.setText("")
                refreshTuDebug()
                savePrefs()
            },
        ))
        tu.addView(ui.body(tr("Bannerlator preset = noconform,sysmem.", "Пресет Bannerlator = noconform,sysmem."), Cyber.DIM, 11f))
        tu.addView(ui.label(tr("TU_AUTOTUNE_ALGO: sysmem / GMEM per render pass", "TU_AUTOTUNE_ALGO — sysmem / GMEM за рендер-проходами"), Cyber.YELLOW, 11f, top = 14))
        tuAutotuneBtn = ui.ghost(autotuneButtonLabel(), Cyber.YELLOW) { chooseAutotuneDialog() }
        tu.addView(tuAutotuneBtn, ui.full(View(this), 0))
        tu.addView(ui.body(tr("profiled times every pass on the GPU in both modes and keeps the faster one. The sysmem / gmem " +
            "flags below override this choice.",
            "profiled міряє час GPU кожного проходу в обох режимах і лишає швидший. Флаги " +
            "sysmem / gmem нижче перекривають цей вибір."), Cyber.DIM, 11f))
        tu.addView(ui.label(tr("IR3_SHADER_DEBUG: the ir3 shader compiler", "IR3_SHADER_DEBUG — компілятор шейдерів ir3"), Cyber.YELLOW, 11f, top = 14))
        ir3DebugBtn = ui.ghost(ir3DebugButtonLabel(), Cyber.YELLOW) { chooseIr3DebugDialog() }
        tu.addView(ir3DebugBtn, ui.full(View(this), 0))
        tu.addView(ui.body(tr("With a value set, a separate pipeline cache file is used: the first start compiles the shaders " +
            "again.",
            "Зі значенням використовується окремий файл кешу пайплайнів: перший запуск компілює шейдери " +
            "заново."), Cyber.DIM, 11f))
        for (group in TuDebugFlags.GROUPS) {
            tu.addView(ui.label(group.title, Cyber.YELLOW, 11f, top = 14))
            for (flag in group.flags) {
                val cb = ui.check(flag.name, flag.hint, flag.name in tuFlags) { on ->
                    if (on) tuFlags += flag.name else tuFlags -= flag.name
                    refreshTuDebug()
                    savePrefs()
                }
                tuChecks[flag.name] = cb
                tu.addView(cb)
            }
        }
        tu.addView(ui.label(tr("Extra TU_DEBUG flags (comma-separated)", "Додаткові флаги TU_DEBUG (через кому)"), top = 14))
        tuDebugExtra = ui.input(prefs().getString(LogStorage.KEY_TU_DEBUG_EXTRA, "") ?: "")
        tuDebugExtra.hint = tr("e.g. flag1,flag2", "напр. flag1,flag2")
        tuDebugExtra.addTextChangedListener(object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
            override fun onTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
            override fun afterTextChanged(s: Editable?) { refreshTuDebug() }
        })
        tu.addView(tuDebugExtra)
        refreshTuDebug()
        debugBody.addView(tu, ui.panelLp())

        // A/B of the runtime audit (docs/runtime-audit.md, phase 2): each switch brings back the old code path of
        // one change, to compare two runs of the same scene. Read when the game starts.
        val ab = ui.panel(Cyber.CYAN)
        ab.addView(ui.header("05", tr("Runtime A/B", "A/B рантайму"), "AUDIT"))
        ab.addView(ui.body(tr("Old code paths, to compare a run with and without a runtime change on the same scene. " +
            "Leave them off for normal play. Applied at the next game start.",
            "Старі шляхи коду, щоб порівняти прогін зі зміною рантайму і без неї на одній сцені. Для звичайної " +
            "гри залиште вимкненими. Застосовуються під час наступного запуску гри."), Cyber.MUTED, 11.5f))
        fun abToggle(bit: Int, title: String, text: String) {
            ab.addView(ui.toggle(title, text, abFlags and bit != 0) { on ->
                abFlags = if (on) abFlags or bit else abFlags and bit.inv()
                savePrefs(); refreshStatus()
            }.first)
        }
        abToggle(CyPortJni.AB_LEGACY_RECORDING_LOCK, tr("Old recording lock", "Старе блокування запису"),
            tr("Command buffers, commits, texture creation, blits, uploads and mipmaps take the global lock " +
                "exclusively again, as up to 0.1.222.",
                "Командні буфери, коміти, створення текстур, бліти, завантаження і міпмапи знову беруть глобальне " +
                "блокування ексклюзивно, як до 0.1.222."))
        abToggle(CyPortJni.AB_LEGACY_RWLOCK, tr("Old shared lock", "Старий спільний режим"),
            tr("The recording lock's shared mode is a pthread rwlock again (one cache line for all recording " +
                "threads), as up to 0.1.225.",
                "Спільний режим блокування запису знову на pthread rwlock (одна кеш-лінія на всі потоки запису), " +
                "як до 0.1.225."))
        abToggle(CyPortJni.AB_LEGACY_RECORD_PATHS, tr("Old recording paths", "Старі шляхи запису"),
            tr("Arguments ring under one mutex, all raster states re-sent, separate locks for PSO / viewport / " +
                "dispatch, command pools re-created, as up to 0.1.224.",
                "Кільце аргументів під одним м’ютексом, усі стани растеризації заново, окремі захоплення на " +
                "PSO / viewport / dispatch, пули команд створюються заново, як до 0.1.224."))
        abToggle(CyPortJni.AB_LEGACY_DARWIN_SYNC, tr("Old Darwin semaphores", "Старі семафори Darwin"),
            tr("dispatch and Mach semaphores and os_unfair_lock without the futex fast path, as up to 0.1.222.",
                "Семафори dispatch і Mach та os_unfair_lock без швидкого шляху на futex, як до 0.1.222."))
        abToggle(CyPortJni.AB_LEGACY_OBJC, tr("Old ObjC paths", "Старі шляхи ObjC"),
            tr("Autorelease pools allocated every time, class lookups and isKindOfClass under the global mutex, " +
                "no super-send cache, as up to 0.1.225.",
                "Пули autorelease виділяються щоразу, пошук класів і isKindOfClass під спільним м’ютексом, без " +
                "кешу super-викликів, як до 0.1.225."))
        abToggle(CyPortJni.AB_LEGACY_VK_DISPATCH, tr("Old Vulkan dispatch", "Старі виклики Vulkan"),
            tr("Vulkan device calls go through the loader's trampolines again instead of straight into the " +
                "driver, as up to 0.1.225.",
                "Виклики Vulkan знову йдуть через перехідники завантажувача, а не прямо в драйвер, як до 0.1.225."))
        abToggle(CyPortJni.AB_LEGACY_ADPF_MEASURE, tr("Old ADPF measure", "Старий замір ADPF"),
            tr("ADPF is told frame period minus waits against 0.9 x GPU time (always \"late\" when the GPU limits), " +
                "as up to 0.1.225. Only matters with ADPF on.",
                "ADPF отримує період кадру мінус очікування проти 0,9 × часу GPU (завжди «запізнюємось», коли " +
                "впираємось у GPU), як до 0.1.225. Важливо лише при увімкненому ADPF."))
        abToggle(CyPortJni.AB_LEGACY_RUNTIME_THREADS, tr("Old runtime thread priority", "Старий пріоритет потоків рантайму"),
            tr("Completion, pacer and audio threads keep the priority and timer slack they inherit, as up to 0.1.225.",
                "Потоки завершення, темпу і звуку зберігають успадковані пріоритет і timer slack, як до 0.1.225."))
        abToggle(CyPortJni.AB_LEGACY_SPATIAL_AUDIO, tr("Old spatial audio", "Старий просторовий звук"),
            tr("The game renders 36-channel ambisonics and the runtime plays two of the channels, as up to 0.1.225.",
                "Гра рендерить 36-канальну амбісоніку, а рантайм відтворює два канали з неї, як до 0.1.225."))
        abToggle(CyPortJni.AB_LEGACY_PRIVATE_MAPPED, tr("Old Private buffers (mapped)", "Старі Private-буфери (відображені)"),
            tr("Private Metal buffers get host-visible mapped memory, zeroed by the CPU, and -contents returns the " +
                "mapping, as up to 0.1.226.",
                "Private-буфери Metal знову отримують відображену в CPU пам’ять, обнуляються процесором, а -contents " +
                "повертає відображення, як до 0.1.226."))
        abToggle(CyPortJni.AB_LEGACY_ALLOCATION, tr("Old memory allocation", "Старе виділення пам’яті"),
            tr("Every buffer and texture gets its own vkAllocateMemory on the game's thread (plus the small " +
                "texture pool), as up to 0.1.226, instead of ranges of shared blocks made in the background.",
                "Кожен буфер і текстура знову отримують свій vkAllocateMemory у потоці гри (плюс малий пул " +
                "текстур), як до 0.1.226, замість ділянок спільних блоків, які готуються у фоні."))
        abToggle(CyPortJni.AB_LEGACY_MODULE_IDS, tr("No shader module identifiers", "Без ідентифікаторів шейдерів"),
            tr("Every pipeline build reads its shaders' SPIR-V from disk again, as up to 0.1.270, instead of first " +
                "asking the pipeline cache by module identifier (VK_EXT_shader_module_identifier).",
                "Кожна збірка pipeline знову читає SPIR-V шейдерів з диска, як до 0.1.270, а не спочатку питає " +
                "кеш pipeline’ів за ідентифікатором модуля (VK_EXT_shader_module_identifier)."))

        // Thread policy matrix (docs/runtime-audit.md D4, D2): experiments, off by default.
        ab.addView(ui.label(tr("Experiments: thread policy", "Досліди: політика потоків"), top = 14))
        abToggle(CyPortJni.EXP_BIG_CORE_AFFINITY, tr("Big cores for game threads", "Великі ядра для потоків гри"),
            tr("GameThread, the render workers and the runtime's frame threads are bound to every core but the " +
                "slowest class.",
                "GameThread, робочі потоки рендеру і потоки кадру рантайму прив’язані до всіх ядер, крім найповільнішого " +
                "класу."))
        abToggle(CyPortJni.EXP_CPU_SPLIT_PRIME, tr("Prime cores for game threads (D10)", "Prime-ядра для потоків гри (D10)"),
            tr("GameThread and the render workers are bound to the Prime cores (the fastest class; on SM8850 the " +
                "two 4.6-4.74 GHz cores). A no-op on a chip without a distinct Prime class; logged in the CPU layout line.",
                "GameThread і робочі потоки рендеру прив’язані до Prime-ядер (найшвидший клас; на SM8850 — два ядра " +
                "4.6–4.74 ГГц). На чипі без окремого Prime-класу нічого не робить; видно в рядку CPU layout."))
        abToggle(CyPortJni.EXP_CPU_SPLIT_RUNTIME_PERF,
            tr("Runtime threads on Performance (D10)", "Потоки рантайму на Performance (D10)"),
            tr("The runtime's own frame threads (present, completion, pacer, audio) are bound to every core except " +
                "the Prime ones. Combine with the Prime switch for the full split.",
                "Власні потоки кадру рантайму (present, completion, pacer, аудіо) прив’язані до всіх ядер, крім Prime. " +
                "Разом із перемикачем Prime дає повний поділ."))
        abToggle(CyPortJni.EXP_STAGED_YIELD, tr("Staged sched_yield", "Ступінчастий sched_yield"),
            tr("The game's sched_yield pauses without a system call first, then yields, then sleeps 50 us in long " +
                "waits.",
                "sched_yield гри спочатку чекає без системного виклику, потім поступається ядром, а в довгих очікуваннях " +
                "спить 50 мкс."))
        abToggle(CyPortJni.EXP_NO_ROBUST_IMAGE, tr("robustImageAccess off", "robustImageAccess вимкнено"),
            tr("The driver no longer bounds-checks image reads and writes. May be faster on the Qualcomm driver; " +
                "if the GPU device is lost, turn it back on.",
                "Драйвер перестає перевіряти межі при читанні й записі текстур. Може бути швидше на драйвері " +
                "Qualcomm; якщо пристрій GPU губиться, увімкніть назад."))
        abToggle(CyPortJni.EXP_RAM_8GB, tr("Simulate an 8 GB phone", "Емуляція телефона 8 ГБ"),
            tr("At start the game process takes the RAM above an 8 GB phone's as GPU memory (it cannot be swapped) " +
                "and keeps it; the game gets the 8 GB budgets. For memory tests on a phone with more RAM.",
                "Під час запуску процес гри забирає ОЗП понад обсяг телефона на 8 ГБ під пам’ять GPU (вона не йде у swap) і " +
                "тримає його; гра отримує бюджети 8 ГБ. Для перевірки пам’яті на телефоні, де ОЗП більше."))
        abToggle(CyPortJni.EXP_ARGS_RING_DELAY, tr("Args ring delay (Adreno 830 test)", "Затримка кільця аргументів (тест Adreno 830)"),
            tr("A used block of the argument ring waits 16 more frames before it is reused. For the second test run " +
                "on Adreno 830 phones that lose the GPU device; slightly more memory.",
                "Використаний блок кільця аргументів чекає ще 16 кадрів, перш ніж знову піти в діло. Для " +
                "другого тестового запуску на телефонах з Adreno 830, де губиться пристрій GPU; трохи більше пам’яті."))
        abToggle(CyPortJni.EXP_TURNIP_AUTO, tr("Turnip: GMEM allowed", "Turnip: дозволити GMEM"),
            tr("Turnip drivers only. Turnip picks GMEM or sysmem for each render pass itself instead of always sysmem. " +
                "May show single dark objects for a frame on some drivers. For the Adreno 830 crash test.",
                "Лише для драйверів Turnip. Turnip сам вибирає GMEM або sysmem для кожного проходу замість " +
                "постійного sysmem. На деяких драйверах можливі темні об’єкти на один кадр. Для тесту " +
                "вильотів на Adreno 830."))
        abToggle(CyPortJni.EXP_ROBUST_BUFFER, tr("robustBufferAccess on (Adreno 830 test)", "robustBufferAccess увімкнено (тест Adreno 830)"),
            tr("Out-of-range vertex and buffer reads return zeros instead of crashing the GPU. Slightly slower. For " +
                "the Adreno 830 crash test.",
                "Читання вершин і буферів за їх межами повертає нулі, а не валить GPU. Трохи повільніше. Для " +
                "тесту збоїв на Adreno 830."))
        abToggle(CyPortJni.EXP_DRAW_BOUNDS, tr("Draw bounds check", "Перевірка меж малювання"),
            tr("Before every draw the CPU checks that vertex, index and indirect reads stay inside their buffers and " +
                "writes DRAW BOUNDS lines to the log. Works on any GPU. Lower fps while on.",
                "Перед кожним малюванням CPU перевіряє, що читання вершин, індексів і аргументів не виходить за " +
                "буфери, і пише рядки DRAW BOUNDS у лог. Працює на будь-якому GPU. Поки увімкнено, fps нижчий."))
        ab.addView(ui.label(tr("CPU count told to the game", "Число ядер для гри"), top = 10))
        // "System" = the cores the game may use (all, or the "CPU cores" choice); then this phone's own count and the
        // two below it (the field holds up to 15).
        val cpuTop = LiveSettings.CPU_COUNT.coerceAtMost(15)
        val cpuValues = listOf(0) + (0..2).map { cpuTop - it }.filter { it >= 1 }
        val cpuNow = (abFlags and CyPortJni.EXP_CPU_COUNT_MASK) ushr CyPortJni.EXP_CPU_COUNT_SHIFT
        val (cpuSeg, _) = ui.segmented(listOf(tr("System", "Система")) + cpuValues.drop(1).map { it.toString() },
            cpuValues.indexOf(cpuNow).coerceAtLeast(0), Cyber.CYAN) { i ->
            abFlags = (abFlags and CyPortJni.EXP_CPU_COUNT_MASK.inv()) or
                (cpuValues[i] shl CyPortJni.EXP_CPU_COUNT_SHIFT)
            savePrefs(); refreshStatus()
        }
        ab.addView(cpuSeg, ui.full(cpuSeg, 6))
        debugBody.addView(ab, ui.panelLp())
        return col
    }

    private fun refreshTuDebug() {
        if (!::tuDebugExtra.isInitialized) return
        val v = tuDebugString()
        tuDebugValue.text = if (v.isEmpty()) tr("TU_DEBUG not set", "TU_DEBUG не задано") else "TU_DEBUG=$v"
    }

    /** What the debug tab adds to the next launch ("" = nothing: the switch is off or nothing is set). */
    private fun debugSummary(driver: DriverStore.Driver?): String {
        if (!debugMode) return ""
        val parts = ArrayList<String>()
        if (alarmSec != 0) parts += tr("limit $alarmSec s", "ліміт $alarmSec с")
        val tu = tuDebugString()
        if (tu.isNotEmpty()) parts += "TU_DEBUG=$tu"
        if (driver != null && driver.isMesa && tuAutotune.isNotEmpty()) parts += "autotune=$tuAutotune"
        if (driver != null && driver.isMesa && ir3Debug.isNotEmpty()) parts += "ir3=$ir3Debug"
        if (perfDiag) parts += tr("diagnostics", "діагностика")
        if (debugLog) parts += tr("debug log", "debug-лог")
        if (shaderDebug) parts += tr("shader debugging", "відладка шейдерів")
        if (gpuBreadcrumbs) parts += "GPU breadcrumbs"
        if (abFlags != 0) parts += "A/B 0x" + Integer.toHexString(abFlags)
        return parts.joinToString(" · ")
    }

    // ---------------------------------------------------------------- page: logs

    private fun buildLogsPage(): View {
        val col = pageColumn()
        val panel = ui.panel(Cyber.CYAN)
        panel.addView(ui.header("01", tr("Run log", "Журнал запуску"), "LOG"))
        logMetaText = TextView(this).apply {
            setTextColor(Cyber.MUTED)
            textSize = 10.5f
            typeface = Cyber.MONO
            setPadding(0, 0, 0, dp(6))
        }
        panel.addView(logMetaText)
        panel.addView(ui.row(
            ui.ghost(tr("Share", "Поділитися"), Cyber.YELLOW) { shareCurrentLog() },
            ui.ghost(tr("To Downloads", "У Завантаження")) { exportCurrentLog() },
        ))
        panel.addView(ui.row(
            ui.ghost(tr("All logs", "Усі логи")) { chooseLogDialog() },
            ui.ghost(tr("Copy", "Копіювати")) { copyTailToClipboard() },
            ui.ghost(tr("Refresh", "Оновити")) { loadLatestOrSelectedLog(forceLatest = true) },
            gap = 6,
        ))
        logPreviewText = TextView(this).apply {
            setTextColor(0xFFC9F7FF.toInt())
            textSize = 10f
            typeface = Cyber.MONO
            background = CutCornerDrawable(0xFF050608.toInt(), Cyber.LINE, dp(1).toFloat(), dp(10).toFloat())
            setPadding(dp(10), dp(10), dp(10), dp(10))
            setTextIsSelectable(true)
        }
        panel.addView(logPreviewText, ui.full(View(this), 10))
        col.addView(panel, ui.panelLp())
        return col
    }

    // ---------------------------------------------------------------- status

    private fun refreshStatus() {
        if (!::pathEdit.isInitialized || !::playStatusBox.isInitialized || !::tuDebugExtra.isInitialized) return
        val hasAllFiles = Environment.isExternalStorageManager()
        permStatusText.text = if (hasAllFiles) tr("All-files access: granted", "Доступ до всіх файлів: надано") else
            tr("All-files access is not granted: it is needed to read the game and write logs.",
                "Доступ до всіх файлів не надано — він потрібен для читання гри і запису логів.")
        permStatusText.setTextColor(if (hasAllFiles) Cyber.GREEN else Cyber.RED)
        permButton.visibility = if (hasAllFiles) View.GONE else View.VISIBLE

        val rootPath = pathEdit.text.toString().trim()
        val root = File(rootPath)
        val exe = File(root, GameFiles.EXE)
        val exeOk = exe.isFile && exe.canRead()
        // The file check of this folder: started here when there is none yet (onResume and Check redo it).
        val files = filesCheck?.takeIf { filesCheckRoot == rootPath }
        if (hasAllFiles && exeOk && files == null && !filesCheckRunning) checkGameFiles()
        val exeStatus = when {
            !root.exists() -> tr("Folder not found: ${root.absolutePath}", "Теку не знайдено: ${root.absolutePath}")
            !exe.exists() -> tr("Binary not found: ${exe.absolutePath}", "Бінарник не знайдено: ${exe.absolutePath}")
            !exe.canRead() -> tr("No read permission: ${exe.absolutePath}", "Немає прав на читання: ${exe.absolutePath}")
            else -> tr("Binary OK: ${exe.length() / (1024 * 1024)} MiB", "Бінарник OK: ${exe.length() / (1024 * 1024)} MiB")
        }
        val filesStatus = when {
            !exeOk -> null
            files == null -> tr("Game files: checking…", "Файли гри: перевірка…")
            files.ok -> tr("Game files: OK (${files.checkedFiles})", "Файли гри: OK (${files.checkedFiles})")
            else -> tr("Game files: ${filesSummary(files)} — CHECK shows the list",
                "Файли гри: ${filesSummary(files)} — «Перевірити» покаже список")
        }
        gameStatusText.text = listOfNotNull(exeStatus, filesStatus,
            tr("Log folder: ${logsDir().absolutePath}", "Тека логів: ${logsDir().absolutePath}")).joinToString("\n")
        gameStatusText.setTextColor(if (!exeOk || (files != null && !files.ok)) Cyber.YELLOW else Cyber.GREEN)

        // Above the start button: why the game cannot start; the button stays tappable and says the same.
        val blocker = startBlocker(rootPath, files)
        startBlockBox.removeAllViews()
        startBlockBox.visibility = if (blocker != null) View.VISIBLE else View.GONE
        startButton.alpha = if (blocker != null) 0.4f else 1f
        if (blocker != null) {
            startBlockBox.addView(ui.body(tr("CANNOT START: ", "ЗАПУСК НЕМОЖЛИВИЙ: ") + blocker.title, Cyber.RED, 12.5f).apply {
                typeface = Cyber.MONO_BOLD
                setPadding(0, 0, 0, 0)
            })
            startBlockBox.addView(ui.body(blocker.detail, Cyber.TEXT, 11.5f))
            startBlockBox.addView(ui.body(blocker.hint, Cyber.YELLOW, 11f).apply { typeface = Cyber.MONO })
            startBlockBox.setOnClickListener { blocker.action() }
        }

        // The start panel: what the next launch will use.
        val driver = DriverStore.find(this, driverId)
        playStatusBox.removeAllViews()
        if (blocker == null && exeOk) {
            val filesStat = when {
                files == null -> ui.stat(tr("Game files", "Файли гри"), tr("checking…", "перевірка…"), Cyber.MUTED)
                !files.ep1Installed -> ui.stat(tr("Game files", "Файли гри"), tr("OK · no Phantom Liberty", "OK · без Phantom Liberty"), Cyber.YELLOW)
                else -> ui.stat(tr("Game files", "Файли гри"), "OK", Cyber.GREEN)
            }
            if (files != null) filesStat.setOnClickListener { showFilesReport(files) }
            playStatusBox.addView(filesStat)
        }
        playStatusBox.addView(ui.stat(tr("Render", "Рендер"), resolutionLabel(), Cyber.TEXT))
        playStatusBox.addView(ui.stat(tr("Driver", "Драйвер"), driver?.name ?: tr("System", "Системний"), if (driver != null) Cyber.CYAN else Cyber.TEXT))
        if (live.frameGen != 0) {
            // LSFG needs the player's Lossless.dll.
            val ok = lsfgDll().exists()
            playStatusBox.addView(ui.stat(tr("Frame generation", "Генерація кадрів"),
                if (ok) "LSFG x${live.frameGen}" else tr("no Lossless.dll", "немає Lossless.dll"),
                if (ok) Cyber.CYAN else Cyber.YELLOW))
        }
        if (live.fpsLimit != 0) playStatusBox.addView(ui.stat(tr("FPS limit", "Ліміт FPS"), "${live.fpsLimit}", Cyber.CYAN))
        if (gameRamMb != 0) playStatusBox.addView(ui.stat(tr("Memory for the game", "Пам’ять для гри"), tr("${gameRamMb / 1024} GB", "${gameRamMb / 1024} ГБ"), Cyber.YELLOW))
        if (live.cpuMask != 0L) playStatusBox.addView(ui.stat(tr("CPU cores", "Ядра CPU"), live.cpuSummary(), Cyber.YELLOW))
        if (live.gpuTurbo != LiveSettings.TURBO_OFF) {
            playStatusBox.addView(ui.stat("GPU Turbo", LiveSettings.turboLabel(live.gpuTurbo), Cyber.YELLOW))
        }
        val dbg = debugSummary(driver)
        if (dbg.isNotEmpty()) {
            playStatusBox.addView(ui.body(tr("DEBUG: $dbg", "ВІДЛАДКА: $dbg"), Cyber.YELLOW, 10.5f).apply { typeface = Cyber.MONO })
        }
    }

    // ---------------------------------------------------------------- game file check

    /** Why a start is impossible: [title] after "CANNOT START:", [detail], [hint] = what a tap does. */
    private class Blocker(val title: String, val detail: String, val hint: String, val action: () -> Unit)

    /** The first reason a normal start cannot work, or null. [files] = the file check of [rootPath], if done. */
    private fun startBlocker(rootPath: String, files: GameFiles.Result?): Blocker? {
        val root = File(rootPath)
        val exe = File(root, GameFiles.EXE)
        val toSystem = tr("Tap: SYSTEM tab", "Натисніть — вкладка «Система»")
        return when {
            !Environment.isExternalStorageManager() -> Blocker(tr("no file access", "немає доступу до файлів"),
                tr("All-files access is needed to read the game and write logs.",
                    "Доступ до всіх файлів потрібен, щоб читати гру і писати логи."),
                toSystem) { selectTab(TAB_SYSTEM) }
            !root.isDirectory -> Blocker(tr("game folder not found", "теку гри не знайдено"),
                tr("$rootPath does not exist. Choose the folder that holds Cyberpunk2077.app.",
                    "$rootPath не існує. Виберіть теку, у якій лежить Cyberpunk2077.app."),
                toSystem) { selectTab(TAB_SYSTEM) }
            !exe.isFile -> Blocker(tr("no game in this folder", "у цій теці немає гри"),
                tr("$rootPath has no ${GameFiles.EXE}. Choose the folder that holds Cyberpunk2077.app.",
                    "У $rootPath немає ${GameFiles.EXE}. Виберіть теку, у якій лежить Cyberpunk2077.app."),
                toSystem) { selectTab(TAB_SYSTEM) }
            !exe.canRead() -> Blocker(tr("the game cannot be read", "гру не можна прочитати"),
                tr("No read permission: ${exe.absolutePath}", "Немає прав на читання: ${exe.absolutePath}"),
                toSystem) { selectTab(TAB_SYSTEM) }
            files != null && !files.ok -> Blocker(
                if (GameFiles.anotherVersion(files)) tr("another game version", "інша версія гри")
                else tr("game files missing or damaged", "бракує файлів гри або вони пошкоджені"),
                filesSummary(files) + tr(". The game would stop right after the start.",
                    ". Гра зупиниться одразу після запуску."),
                tr("Tap: the list of files", "Натисніть — список файлів")) { showFilesReport(files) }
            else -> null
        }
    }

    private fun filesSummary(r: GameFiles.Result): String = listOfNotNull(
        r.missingCount.takeIf { it > 0 }?.let { tr("$it missing", "бракує: $it") },
        r.wrongSizeCount.takeIf { it > 0 }?.let { tr("$it with a wrong size", "невірний розмір: $it") },
    ).joinToString(", ")

    /**
     * Checks the game folder off the UI thread (about 90 stat calls) and refreshes the status; [then] gets the result
     * on the UI thread. Without [force], a result for the same folder is reused. A newer check drops an older one.
     */
    private fun checkGameFiles(force: Boolean = false, then: ((GameFiles.Result) -> Unit)? = null) {
        if (!::pathEdit.isInitialized) return
        val rootPath = pathEdit.text.toString().trim()
        val cached = filesCheck
        if (!force && cached != null && filesCheckRoot == rootPath) { then?.invoke(cached); return }
        val gen = ++filesCheckGen
        filesCheckRunning = true
        Thread {
            val r = GameFiles.check(applicationContext, File(rootPath))
            runOnUiThread {
                if (isFinishing || isDestroyed || gen != filesCheckGen) return@runOnUiThread
                filesCheckRunning = false
                filesCheck = r
                filesCheckRoot = rootPath
                refreshStatus()
                then?.invoke(r)
            }
        }.start()
    }

    /** The check's details: what is missing, what has a wrong size, what to do; the list can be copied. */
    private fun showFilesReport(r: GameFiles.Result) {
        if (isFinishing) return
        val text = GameFiles.report(r)
        val body = TextView(this).apply {
            this.text = text
            textSize = 11.5f  // the dialog theme's text colour (the other launcher dialogs use it too)
            typeface = Cyber.MONO
            setTextIsSelectable(true)
            setPadding(dp(20), dp(10), dp(20), dp(10))
        }
        val title = when {
            r.ok -> tr("Game files: OK", "Файли гри: OK")
            else -> tr("The game cannot start: ${filesSummary(r)}", "Гра не запуститься: ${filesSummary(r)}")
        }
        AlertDialog.Builder(this)
            .setTitle(title)
            .setView(ScrollView(this).apply { addView(body) })
            .setPositiveButton("OK", null)
            .setNeutralButton(tr("Copy", "Скопіювати")) { _, _ ->
                val cm = getSystemService(CLIPBOARD_SERVICE) as ClipboardManager
                cm.setPrimaryClip(ClipData.newPlainText("CyPort-Android game files", text))
                Toast.makeText(this, tr("Copied", "Скопійовано"), Toast.LENGTH_SHORT).show()
            }
            .show()
    }

    // ---------------------------------------------------------------- launch

    private fun launchGame(psoWarmupOnly: Boolean = false, freshCheck: Boolean = false) {
        savePrefs()
        val gameRoot = pathEdit.text.toString().trim()
        val exe = File(gameRoot, GameFiles.EXE)
        if (!psoWarmupOnly) {
            // A game with missing or cut-short files stops itself within a second; say what is wrong instead. The
            // files are checked again right before every start (about 90 stat calls): a result from before files were
            // moved in a file manager must not let a start through (the re-check on return runs in the background
            // and the old result stood until it ended).
            val files = if (freshCheck) filesCheck?.takeIf { filesCheckRoot == gameRoot } else null
            if (freshCheck && files == null) return  // the folder field changed meanwhile: the user starts again
            val blocker = startBlocker(gameRoot, files)
            if (blocker != null) {
                if (files == null || files.ok) {
                    Toast.makeText(this, tr("Cannot start: ", "Запуск неможливий: ") + blocker.title, Toast.LENGTH_LONG).show()
                }
                blocker.action()
                return
            }
            if (files == null) {
                // Check now (a fraction of a second), then start or show the list.
                checkGameFiles(force = true) { launchGame(freshCheck = true) }
                return
            }
        }
        if (!Environment.isExternalStorageManager()) {
            Toast.makeText(this, tr("Grant all-files access first (SYSTEM tab)", "Спочатку надайте доступ до всіх файлів (вкладка «Система»)"), Toast.LENGTH_LONG).show()
            selectTab(TAB_SYSTEM)
            return
        }
        if (!exe.exists() || !exe.canRead()) {
            Toast.makeText(this, tr("Game file unavailable: ${exe.absolutePath}", "Файл гри недоступний: ${exe.absolutePath}"), Toast.LENGTH_LONG).show()
            selectTab(TAB_SYSTEM)
            return
        }
        val driver = DriverStore.find(this, driverId)
        val mesa = driver != null && driver.isMesa
        // The debug tab's switch: off = none of its values reach the game.
        val dbg = debugMode

        val dir = logsDir().apply { mkdirs() }
        val stamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
        val logFile = File(dir, "cyport_${stamp}.log")
        val dataDir = dataDir().apply { mkdirs() }
        val effectiveGameLanguage = GameLanguage.resolve(gameLanguage, File(gameRoot))
        if (!psoWarmupOnly) {
            when (val languageResult = GameLanguage.prepareUserSettings(dataDir, File(gameRoot), effectiveGameLanguage)) {
                is GameLanguage.PrepareResult.MissingTextPack -> {
                    Toast.makeText(
                        this,
                        "${GameLanguage.entry(languageResult.locale).nativeName}: " +
                            tr("the selected text pack is missing from the game folder", "у папці гри відсутній вибраний текстовий пакет"),
                        Toast.LENGTH_LONG,
                    ).show()
                    return
                }
                GameLanguage.PrepareResult.InvalidSettings -> Toast.makeText(
                    this,
                    tr("Could not update the game's saved language settings; starting with the runtime locale only.",
                        "Не вдалося оновити збережені мовні налаштування гри; запускаю лише з мовою середовища."),
                    Toast.LENGTH_LONG,
                ).show()
                else -> Unit
            }
        }

        prefs().edit().putString(LogStorage.KEY_LAST_LOG, logFile.absolutePath).apply()
        selectedLogFile = logFile

        val intent = Intent(this, GameActivity::class.java).apply {
            putExtra(GameActivity.EXTRA_GAME_ROOT, gameRoot)
            putExtra(GameActivity.EXTRA_DATA_DIR, dataDir.absolutePath)
            putExtra(GameActivity.EXTRA_LOG_PATH, logFile.absolutePath)
            putExtra(GameActivity.EXTRA_ALARM_SEC, if (dbg) alarmSec else 0)
            putExtra(GameActivity.EXTRA_DEBUG_LOG, dbg && debugLog)
            putExtra(GameActivity.EXTRA_SHADER_DEBUG, dbg && shaderDebug)
            putExtra(GameActivity.EXTRA_PSO_WARMUP_ONLY, psoWarmupOnly)
            val (_, w, h) = GameActivity.resolutionForHeight(renderHeight)
            putExtra(GameActivity.EXTRA_RENDER_WIDTH, w)
            putExtra(GameActivity.EXTRA_RENDER_HEIGHT, h)
            putExtra(GameActivity.EXTRA_VK_DRIVER_DIR, driver?.dir?.absolutePath ?: "")
            putExtra(GameActivity.EXTRA_VK_DRIVER_LIB, driver?.libraryName ?: "")
            putExtra(GameActivity.EXTRA_TU_DEBUG, if (dbg) tuDebugString() else "")
            putExtra(GameActivity.EXTRA_TU_AUTOTUNE, if (dbg && mesa) tuAutotune else "")
            putExtra(GameActivity.EXTRA_IR3_DEBUG, if (dbg && mesa) ir3Debug else "")
            putExtra(GameActivity.EXTRA_GPU_TURBO, live.gpuTurbo)
            putExtra(GameActivity.EXTRA_PSO_WARMUP, psoWarmup)
            putExtra(GameActivity.EXTRA_PERF_DIAG, dbg && perfDiag)
            putExtra(GameActivity.EXTRA_GPU_BREADCRUMBS, dbg && gpuBreadcrumbs)
            putExtra(GameActivity.EXTRA_PRESENT_TIMING, dbg && presentTiming)
            putExtra(GameActivity.EXTRA_AB_FLAGS, if (dbg) abFlags else 0)
            putExtra(GameActivity.EXTRA_LSFG_DLL, lsfgDll().takeIf { it.exists() }?.absolutePath ?: "")
            putExtra(GameActivity.EXTRA_GAME_RAM_MB, gameRamMb)
            putExtra(GameActivity.EXTRA_GAME_LANGUAGE, effectiveGameLanguage)
            putExtra(GameActivity.EXTRA_FILES_CHECK,
                filesCheck?.takeIf { filesCheckRoot == gameRoot }?.let { GameFiles.logLine(it) } ?: "")
        }
        startActivity(intent)
    }

    // ---------------------------------------------------------------- shader cache

    /** Runtime shader cache: v<N>/ (SPIR-V + VkPipelineCache), pso_library/, hot_pipelines.txt. */
    private fun shaderCacheDir(): File = File(dataDir(), "shader_cache")

    private fun dirSize(f: File): Long = f.walkTopDown().filter { it.isFile }.sumOf { it.length() }

    private fun clearCacheDialog() {
        val root = shaderCacheDir()
        Thread {
            // Thousands of SPIR-V files: sizes are summed off the UI thread.
            val pso = File(root, "pso_library")
            val total = if (root.exists()) dirSize(root) else 0L
            val psoSize = if (pso.exists()) dirSize(pso) else 0L
            val mib = { b: Long -> "${b / (1024 * 1024)} MiB" }
            val items = arrayOf(
                tr("Compiled cache (${mib(total - psoSize)}): the PSO library stays, the warm-up rebuilds it",
                    "Скомпільований кеш (${mib(total - psoSize)}) — бібліотека PSO залишається, прогрів перезбере його"),
                tr("Everything, including the PSO library (${mib(total)}): shaders are recorded again in the game",
                    "Усе, включно з бібліотекою PSO (${mib(total)}) — шейдери заново записуються у грі"),
            )
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                AlertDialog.Builder(this)
                    .setTitle(tr("Clear the shader cache? (the game must be closed)", "Очистити кеш шейдерів? (гра має бути закрита)"))
                    .setItems(items) { _, which -> clearShaderCache(keepPsoLibrary = which == 0) }
                    .setNegativeButton(tr("Cancel", "Скасувати"), null)
                    .show()
            }
        }.start()
    }

    private fun clearShaderCache(keepPsoLibrary: Boolean) {
        val root = shaderCacheDir()
        Thread {
            // The light option keeps the PSO library (recorded states) and hot_pipelines.txt (the next run's
            // ir3 dump list): both are inputs, not compiled output.
            val ok = if (!root.exists()) true
            else if (keepPsoLibrary) {
                root.listFiles()?.filter { it.name != "pso_library" && it.name != "hot_pipelines.txt" }
                    ?.all { it.deleteRecursively() } ?: true
            } else root.deleteRecursively()
            runOnUiThread {
                Toast.makeText(this, if (ok) tr("Shader cache cleared", "Кеш шейдерів очищено") else tr("Some cache files could not be deleted", "Частину файлів кешу не вдалося видалити"),
                    Toast.LENGTH_SHORT).show()
                refreshStatus()
            }
        }.start()
    }

    // ---------------------------------------------------------------- activity results

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        when (requestCode) {
            REQ_PICK_TREE -> {
                val resolved = treeUriToFilesystemPath(uri)
                if (resolved != null) {
                    pathEdit.setText(resolved)
                    savePrefs()
                    refreshStatus()
                } else {
                    Toast.makeText(this, tr("Could not convert the URI; enter the path by hand", "Не вдалося перетворити URI, введіть шлях вручну"), Toast.LENGTH_LONG).show()
                }
            }
            REQ_EXPORT_LOG -> {
                val src = selectedLogFile
                if (src != null && src.exists()) {
                    contentResolver.openOutputStream(uri)?.use { out -> src.inputStream().use { it.copyTo(out) } }
                    Toast.makeText(this, tr("Log saved: ${src.name}", "Лог збережено: ${src.name}"), Toast.LENGTH_SHORT).show()
                }
            }
            REQ_PICK_DRIVER -> installDriver(uri)
            REQ_PICK_LSFG -> installLsfgDll(uri)
        }
    }

    // ---------------------------------------------------------------- logs

    private fun logsDir(): File = LogStorage.getLogsDir(this)

    private fun allLogFiles(): List<File> =
        logsDir().listFiles { f -> f.isFile && f.name.endsWith(".log") }?.toList().orEmpty()
            .sortedByDescending { it.lastModified() }

    private fun loadLatestOrSelectedLog(forceLatest: Boolean) {
        if (!::logMetaText.isInitialized) return
        val logs = allLogFiles()
        if (forceLatest || selectedLogFile == null || !selectedLogFile!!.exists()) {
            val saved = prefs().getString(LogStorage.KEY_LAST_LOG, null)?.let { File(it) }?.takeIf { it.exists() }
            selectedLogFile = logs.firstOrNull() ?: saved
        }
        val f = selectedLogFile
        if (f == null || !f.exists()) {
            logMetaText.text = tr("NO LOGS YET\n${logsDir().absolutePath}", "ЛОГІВ ЩЕ НЕМАЄ\n${logsDir().absolutePath}")
            logPreviewText.text = tr("> the tail of the log appears here after a run or a crash_", "> після запуску або крашу тут з’явиться хвіст логу_")
            return
        }
        val lines = runCatching { f.readLines() }.getOrElse { listOf(tr("Read error: ${it.message}", "Помилка читання: ${it.message}")) }
        val tailCount = 150
        val tail = if (lines.size > tailCount) lines.takeLast(tailCount) else lines
        logMetaText.text = tr("${f.name} · ${f.length() / 1024} KB · ${lines.size} lines\n${f.parent}",
            "${f.name} · ${f.length() / 1024} KB · ${lines.size} рядків\n${f.parent}")
        logPreviewText.text = if (lines.size > tailCount) {
            tr("… last $tailCount of ${lines.size} lines …\n\n", "… останні $tailCount з ${lines.size} рядків …\n\n") + tail.joinToString("\n")
        } else {
            tail.joinToString("\n")
        }
    }

    private fun shareCurrentLog() {
        val f = selectedLogFile
        if (f == null || !f.exists()) {
            Toast.makeText(this, tr("No active log", "Немає активного логу"), Toast.LENGTH_SHORT).show()
            return
        }
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_STREAM, LogFileProvider.uriForLogFile(this@MainActivity, f))
            putExtra(Intent.EXTRA_SUBJECT, "CyPort-Android log ${f.name}")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        startActivity(Intent.createChooser(send, tr("Send log ${f.name}", "Надіслати лог ${f.name}")))
    }

    private fun exportCurrentLog() {
        val f = selectedLogFile
        if (f == null || !f.exists()) {
            Toast.makeText(this, tr("No active log", "Немає активного логу"), Toast.LENGTH_SHORT).show()
            return
        }
        startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "text/plain"
            putExtra(Intent.EXTRA_TITLE, f.name)
        }, REQ_EXPORT_LOG)
    }

    private fun chooseLogDialog() {
        val logs = allLogFiles()
        if (logs.isEmpty()) {
            Toast.makeText(this, tr("No logs", "Логи відсутні"), Toast.LENGTH_SHORT).show()
            return
        }
        AlertDialog.Builder(this)
            .setTitle(tr("Choose a log file", "Виберіть лог-файл"))
            .setItems(logs.map { "${it.name} (${it.length() / 1024} KB)" }.toTypedArray()) { _, which ->
                selectedLogFile = logs[which]
                loadLatestOrSelectedLog(forceLatest = false)
            }
            .show()
    }

    private fun copyTailToClipboard() {
        val cm = getSystemService(CLIPBOARD_SERVICE) as ClipboardManager
        cm.setPrimaryClip(ClipData.newPlainText("CyPort-Android Log", logPreviewText.text))
        Toast.makeText(this, tr("Log tail copied", "Хвіст логу скопійовано"), Toast.LENGTH_SHORT).show()
    }

    private fun treeUriToFilesystemPath(uri: Uri): String? {
        val docId = DocumentsContract.getTreeDocumentId(uri) ?: return null
        return when {
            docId.startsWith("primary:") -> "/storage/emulated/0/" + docId.removePrefix("primary:")
            docId.startsWith("raw:") -> docId.removePrefix("raw:")
            else -> null
        }
    }

    private fun appVersion(): String =
        runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: "?"
}

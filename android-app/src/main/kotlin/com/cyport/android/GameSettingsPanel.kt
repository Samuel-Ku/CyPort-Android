package com.cyport.android

import android.app.Activity
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Gravity
import android.view.View
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast

/**
 * In-game settings panel (opened by the gear of VirtualGamepadView): the values that can change while the game runs.
 * It sits inside GameActivity's own view tree (no Dialog: the window keeps its immersive mode and focus), on the right
 * side of the screen, so the picture stays visible on the left while settings are tried out.
 *
 * Every change goes to the runtime at once (CyPortJni.nativeSet*) and into LiveSettings, which the launcher reads
 * when it comes back to the front.
 */
class GameSettingsPanel(
    private val activity: Activity,
    private val live: LiveSettings,
    /** Switches the widescreen render (the screen's own aspect ratio). False = the screen is not wider than 16:9. */
    private val onWidescreen: (Boolean) -> Boolean,
    /** Frame generation (LSFG) can run in this run: the launcher passed a Lossless.dll and this is not the shader
     *  warm-up run. */
    private val frameGenLaunched: Boolean,
    private val onPadChanged: () -> Unit,
    /** Opens the on-screen layout editor of the scheme in use (the panel closes). */
    private val onEditLayout: () -> Unit,
    private val onHudChanged: () -> Unit,
    private val onExit: () -> Unit,
    private val onClosed: () -> Unit,
) {
    private val ui = CyberFactory(activity)
    private val handler = Handler(Looper.getMainLooper())

    // The game's graphics groups page. Declared before `init`: the page is built there, and a property initialised
    // further down the class body would still be null at that point (0.1.107 crashed at launch on exactly that).
    private lateinit var gfxStatus: TextView
    private val gfxHints = HashMap<String, TextView>()
    private val gfxSelectors = HashMap<String, (Int) -> Unit>()

    private lateinit var mtlfxStatus: TextView
    private val mtlfxState = IntArray(6)
    private lateinit var fgStatus: TextView
    private lateinit var gameFgStatus: TextView
    private lateinit var exitBtn: Button
    private var exitArmedMs = 0L

    val root: FrameLayout = FrameLayout(activity).apply {
        visibility = View.GONE
        // Scrim: a touch outside the panel closes it (and never reaches the controller underneath).
        isClickable = true
        setOnClickListener { hide() }
    }

    val isShown: Boolean get() = root.visibility == View.VISIBLE

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    // ---------------------------------------------------------------- sections

    private fun buildTitle(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        addView(TextView(activity).apply {
            text = tr("SETTINGS", "НАЛАШТУВАННЯ")
            setTextColor(Cyber.YELLOW)
            textSize = 18f
            typeface = Cyber.SANS_COND
            letterSpacing = 0.08f
        })
        addView(TextView(activity).apply {
            text = tr("// IN GAME", "  // У ГРІ")
            setTextColor(Cyber.RED)
            textSize = 11f
            typeface = Cyber.MONO_BOLD
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        addView(TextView(activity).apply {
            text = "✕"
            setTextColor(Cyber.TEXT)
            textSize = 20f
            gravity = Gravity.CENTER
            setPadding(dp(14), dp(4), dp(4), dp(4))
            setOnClickListener { hide() }
        })
    }

    private fun section(parent: LinearLayout, title: String) {
        parent.addView(ui.divider())
        parent.addView(ui.label(title, Cyber.CYAN, 11f, top = 4))
    }

    /** The game's own MetalFX upscaler: which implementation runs it (0.1.237). */
    private fun buildMtlfxUpscaler(parent: LinearLayout) {
        section(parent, tr("MetalFX upscaler (game)", "Апскейлер MetalFX (гри)"))
        mtlfxStatus = ui.body("", Cyber.MUTED, 11f)
        parent.addView(mtlfxStatus)
        val (seg, _) = ui.segmented(LiveSettings.MTLFX_LABELS, live.mtlfxUpscaler, Cyber.CYAN) { i ->
            live.mtlfxUpscaler = i
            CyPortJni.nativeSetMtlfxUpscaler(i)
            live.save(activity)
            refreshStatus()
        }
        parent.addView(seg, ui.full(seg, 8))
        parent.addView(ui.body(tr("Works when MetalFX is the upscaler chosen in the game's graphics menu. OURS: the port's " +
            "temporal upscaler with sharpening. SGSR 2: Snapdragon Game Super Resolution 2 (Qualcomm), built for " +
            "phone GPUs, no sharpening. Switches at once; the picture settles over a few frames. Compare the " +
            "\"MetalFX temporal upscale\" rows of the GPU profile in the log.",
            "Працює, коли в графічному меню гри вибрано апскейлер MetalFX. НАШ — темпоральний апскейлер " +
            "порту з різкістю. SGSR 2 — Snapdragon Game Super Resolution 2 (Qualcomm), зроблений для GPU телефонів, " +
            "без різкості. Перемикається одразу; картинка усталюється за кілька кадрів. Порівняти ціну — рядки " +
            "«MetalFX temporal upscale» у GPU-профілі логу."), Cyber.DIM, 10.5f))
    }

    private fun buildWidescreen(parent: LinearLayout) {
        section(parent, tr("Widescreen", "Широкий екран"))
        lateinit var sw: Switch
        val (row, s) = ui.toggle(tr("Use the full screen width", "На всю ширину екрана"),
            tr("The game gets a screen with the phone's proportions (wider view, no black bars). If the picture " +
                "has not changed after a couple of seconds, the game did not pick the change up on the fly; the " +
                "setting is saved and applies at the next start.",
                "Гра отримує екран з пропорціями телефона (ширший огляд, без чорних смуг). Якщо за пару секунд картинка " +
                "не змінилася — гра не підхопила зміну на льоту; налаштування збережено, і воно спрацює при наступному запуску."),
            live.widescreen) { on ->
            if (onWidescreen(on)) {
                live.widescreen = on
                live.save(activity)
            } else if (sw.isChecked != live.widescreen) {
                sw.isChecked = live.widescreen
            }
        }
        sw = s
        parent.addView(row)
    }

    private fun buildFpsLimit(parent: LinearLayout) {
        section(parent, tr("FPS limit", "Ліміт FPS"))
        parent.addView(ui.slider(tr("Game frames per second", "Кадрів гри за секунду"), LiveSettings.FPS_SLIDER_OFF, LiveSettings.FPS_LIMIT_MAX,
            LiveSettings.fpsToSlider(live.fpsLimit), { LiveSettings.fpsSliderText(it) },
            onChange = { pos ->
                live.fpsLimit = LiveSettings.fpsFromSlider(pos)
                CyPortJni.nativeSetFpsLimit(live.fpsLimit)
            },
            onDone = { live.save(activity) },
            step = LiveSettings.FPS_STEP,
        ).first)
        parent.addView(ui.body(tr("An even frame pace: less heat and stutter. With frame generation, set the limit slightly below " +
            "what the game holds steadily: the generated frames double or triple exactly that.",
            "Рівний темп кадрів: менше нагрівання й ривків. З генерацією кадрів ставте ліміт трохи " +
            "нижче того, що гра тримає стабільно, — проміжні кадри подвоять або потроять саме його."), Cyber.DIM, 10.5f))
    }

    private fun buildFrameGen(parent: LinearLayout) {
        section(parent, tr("Frame generation", "Генерація кадрів"))
        fgStatus = ui.body("", Cyber.MUTED, 11f)
        parent.addView(fgStatus)
        if (!frameGenLaunched) {
            fgStatus.text = tr("Unavailable in this run: LSFG needs a Lossless.dll chosen in the launcher before the " +
                "game starts (the shader warm-up run shows no game).",
                "Недоступна в цьому запуску: LSFG потрібен Lossless.dll, вибраний у лаунчері до запуску гри (прогрів " +
                "шейдерів гру не показує).")
            return
        }
        fun apply() {
            CyPortJni.nativeSetFrameGen(live.frameGen, live.fgFlow, live.fgPerformance)
            live.save(activity)
        }
        parent.addView(ui.label(tr("Frame multiplier", "Множник кадрів"), top = 4))
        val (mult, _) = ui.segmented(LiveSettings.FRAME_GEN_LABELS,
            LiveSettings.FRAME_GEN_VALUES.indexOf(live.frameGen).coerceAtLeast(0), Cyber.CYAN) { i ->
            live.frameGen = LiveSettings.FRAME_GEN_VALUES[i]
            apply()
        }
        parent.addView(mult, ui.full(mult, 8))
        parent.addView(ui.label(tr("Motion field resolution (Flow Scale, LSFG)", "Роздільна здатність поля руху (Flow Scale, LSFG)"), top = 10))
        val (flow, _) = ui.segmented(LiveSettings.FG_FLOW_VALUES.map { "$it %" },
            LiveSettings.FG_FLOW_VALUES.indexOf(live.fgFlow).coerceAtLeast(0)) { i ->
            live.fgFlow = LiveSettings.FG_FLOW_VALUES[i]
            apply()
        }
        parent.addView(flow)
        parent.addView(ui.label(tr("Mode", "Режим"), top = 10))
        val (perf, _) = ui.segmented(listOf("PERFORMANCE", "QUALITY"), if (live.fgPerformance) 0 else 1) { i ->
            live.fgPerformance = i == 0
            apply()
        }
        parent.addView(perf)
        val (autoFg, _) = ui.toggle(tr("Auto x2/x3 (hold 120 fps)", "Авто x2/x3 (тримати 120 fps)"),
            tr("Adaptive: x2 at 60 game fps, x3 below ~52, back to x2 above ~58, and LSFG off when the game itself " +
                "holds ~120 (no wasted generated frames). Heavy scenes keep ~120 shown frames; the picture gets " +
                "LSFG's interpolation artifacts.",
                "Адаптивно: x2 на 60 fps гри, x3 нижче ~52, назад на x2 вище ~58, і LSFG вимикається, коли гра сама " +
                    "тримає ~120 (без марних згенерованих кадрів). Важкі сцени тримають ~120 показаних кадрів; " +
                    "картинка отримує артефакти інтерполяції LSFG."),
            live.autoFrameGen) { on ->
            live.autoFrameGen = on
            apply()
        }
        parent.addView(autoFg)
        parent.addView(ui.body(tr("Generated frames are built between two real ones: smoother motion, but the response comes one " +
            "game frame later, and the generation itself takes GPU time. Mode: LSFG's performance or quality chain.",
            "Проміжні кадри будуються між двома справжніми: картинка плавніша, але відгук " +
            "пізніше на один кадр гри, а сама генерація займає час GPU. Режим: ланцюжок продуктивності або " +
            "якості LSFG."), Cyber.DIM, 10.5f))
    }

    /** The game's own frame generation (its "Frame Generation: MetalFX" setting): the generator. */
    private fun buildGameFg(parent: LinearLayout) {
        section(parent, tr("Game frame generation (MetalFX)", "Генерація кадрів гри (MetalFX)"))
        gameFgStatus = ui.body("", Cyber.MUTED, 11f)
        parent.addView(gameFgStatus)
        val (seg, _) = ui.segmented(LiveSettings.GAME_FG_LABELS, LiveSettings.gameFgIndex(live.gameFgEngine),
            Cyber.CYAN) { i ->
            live.gameFgEngine = LiveSettings.GAME_FG_CHOICES[i]
            CyPortJni.nativeSetGameFg(live.gameFgEngine)
            live.save(activity)
            refreshStatus()
        }
        parent.addView(seg, ui.full(seg, 8))
        parent.addView(ui.body(tr("Turned on in the game's menu: Graphics → Frame Generation → MetalFX. The frame without the " +
            "interface is built here, between two real ones and shown before the new one (as MetalFX does); the " +
            "game draws the interface itself. METALFX: as the game intends, from the game's motion vectors (when " +
            "the MetalFX upscaler is on) and depth, from the camera without them. CAMERA: from camera motion only " +
            "(moving objects stand still). LSFG: on the frame without the interface (needs a Lossless.dll chosen in " +
            "the launcher). Changes at once.",
            "Вмикається в меню гри: Графіка → Генерація кадрів → MetalFX. Кадр без інтерфейсу " +
            "будується тут — між двома справжніми, показується перед новим (як у MetalFX); інтерфейс гра " +
            "малює сама. METALFX — як задумано в грі: за векторами руху гри (коли увімкнено апскейлер MetalFX) " +
            "і глибиною, без них — за камерою. КАМЕРА — лише за рухом камери (рухомі об’єкти стоять на місці). " +
            "LSFG — на кадрі без інтерфейсу (потрібен Lossless.dll, вибраний у лаунчері). Змінюється одразу."), Cyber.DIM, 10.5f))
    }

    private fun buildGpu(parent: LinearLayout) {
        section(parent, "GPU Turbo (Adreno)")
        lateinit var select: (Int) -> Unit
        val (seg, sel) = ui.segmented(LiveSettings.TURBO_LABELS, live.gpuTurbo, Cyber.RED) { i ->
            if (CyPortJni.nativeSetGpuTurbo(i)) {
                live.gpuTurbo = i
                live.save(activity)
            } else {
                Toast.makeText(activity, tr("The kernel refused the GPU Turbo request (see the log)", "Ядро відхилило запит GPU Turbo (див. лог)"), Toast.LENGTH_SHORT).show()
                // What is in effect after a refusal (gpu_turbo.cpp): a refused AWAKE leaves the previous mode, a refused
                // MAX CLOCK leaves the GPU without a request.
                if (i == LiveSettings.TURBO_MAX_CLOCK) {
                    live.gpuTurbo = LiveSettings.TURBO_OFF
                    live.save(activity)
                }
                select(live.gpuTurbo)
            }
        }
        select = sel
        parent.addView(seg, ui.full(seg, 8))
        parent.addView(ui.body(tr("MAX CLOCK: the GPU stays at the highest clock heat and battery still allow while frames " +
            "are shown; the memory clock keeps adapting. AWAKE: the GPU never powers down and frequency control is off " +
            "(the old GPU Turbo; slower in some tests). Both add heat. Takes effect at once.",
            "МАКС. ЧАСТОТА: поки йдуть кадри, GPU тримає найвищу частоту, яку ще дозволяють нагрівання й батарея; " +
            "частота пам’яті підлаштовується як звичайно. НЕ СПАТИ: GPU не вимикається, керування частотою вимкнено " +
            "(старий GPU Turbo; у частині тестів повільніше). Обидва режими гріють сильніше. Працює одразу."), Cyber.DIM, 10.5f))
    }

    private fun buildLowLatency(parent: LinearLayout) {
        section(parent, tr("Latency", "Затримка"))
        val (row, _) = ui.toggle(tr("Low latency", "Низька затримка (Low latency)"),
            tr("Without frame generation, the game's next frame starts only when the GPU is ready to take it: " +
                "faster response. When GPU-bound it costs ~6 fps. Takes effect at once.",
                "Без генерації кадрів наступний кадр гри починається, лише коли GPU готовий його взяти: відгук швидший. " +
                "Коли навантаження впирається в GPU, це коштує ~6 fps. Працює одразу."),
            live.lowLatency) { on ->
            live.lowLatency = on
            CyPortJni.nativeSetLowLatency(on)
            live.save(activity)
        }
        parent.addView(row)
        val (unlockRow, _) = ui.toggle(tr("Unlock the refresh-rate cap (no vsync)", "Зняти обмеження частоти екрана (без vsync)"),
            tr("Frames go to the screen without waiting for its refresh. With the game's FSR 3 frame generation the " +
                "cap is otherwise half the refresh rate in game frames (60 at 120 Hz, 30 at 60 Hz). No tearing: a " +
                "newer frame replaces a waiting one, so some shown frames are skipped. Takes effect at once.",
                "Кадри йдуть на екран, не чекаючи його оновлення. З генерацією кадрів FSR 3 у грі інакше обмеження — " +
                "половина частоти екрана в кадрах гри (60 при 120 Гц, 30 при 60 Гц). Без розривів: новий кадр " +
                "замінює той, що чекає, частина показаних кадрів пропускається. Працює одразу."),
            live.unlockRefresh) { on ->
            live.unlockRefresh = on
            CyPortJni.nativeSetPresentUnlocked(on)
            live.save(activity)
        }
        parent.addView(unlockRow)
    }

    private fun buildAdpf(parent: LinearLayout) {
        section(parent, tr("ADPF (Android performance hints)", "ADPF (підказки Android)"))
        val (seg, _) = ui.segmented(LiveSettings.ADPF_LABELS, live.adpf, Cyber.CYAN) { i ->
            live.adpf = i
            CyPortJni.nativeSetAdpf(i)
            live.save(activity)
        }
        parent.addView(seg, ui.full(seg, 8))
        parent.addView(ui.body(tr("Android learns how much of the frame time the CPU needs and can lower core clocks while the CPU " +
            "keeps up with the GPU: less heat. \"Eco\" also asks Android to save power (Android 15+). Takes " +
            "effect at once; see the \"ADPF\" lines in the log.",
            "Android дізнається, скільки часу кадру потрібно CPU, і може знижувати частоти ядер, поки " +
            "CPU встигає за GPU: менше нагрівання. «Економ» — ще й прохання берегти енергію (Android 15+). " +
            "Працює одразу; у логу рядки «ADPF»."), Cyber.DIM, 10.5f))
    }

    private fun buildCpu(parent: LinearLayout) {
        section(parent, tr("CPU cores for the game", "Ядра CPU для гри"))
        val status = ui.body("", Cyber.MUTED, 11f)
        fun apply() {
            val refused = CyPortJni.nativeSetCpuAffinity(live.effectiveCpuMask())
            live.save(activity)
            status.text = when {
                refused > 0 -> tr("Cores: ${live.cpuSummary()} — the system refused some requests ($refused threads, see the log)",
                    "Ядра: ${live.cpuSummary()} — система відхилила частину запитів ($refused потоків, див. лог)")
                else -> tr("Cores available to the game: ${live.cpuSummary()}", "Грі доступні ядра: ${live.cpuSummary()}")
            }
            status.setTextColor(if (refused > 0) Cyber.YELLOW else Cyber.MUTED)
        }
        status.text = tr("Cores available to the game: ${live.cpuSummary()}", "Грі доступні ядра: ${live.cpuSummary()}")
        parent.addView(status)
        var repaint: () -> Unit = {}
        val (grid, paint) = ui.chips(LiveSettings.coreLabels(), 4, isOn = { live.coreEnabled(it) }) { i ->
            if (live.toggleCore(i)) apply()
            else Toast.makeText(activity, tr("At least one core must stay on", "Повинно залишитися хоча б одне ядро"), Toast.LENGTH_SHORT).show()
        }
        repaint = paint
        parent.addView(grid, ui.full(grid, 8))
        parent.addView(ui.ghost(tr("All cores", "Всі ядра"), Cyber.CYAN) {
            live.cpuMask = 0L
            apply()
            repaint()
        }, ui.full(grid, 8))
        parent.addView(ui.body(tr("The clock shown is the core's maximum (big cores are faster and hotter). Applies to all game " +
            "threads at once.",
            "Частота — максимум ядра (великі ядра швидші й гарячіші). Діє одразу на всі " +
            "потоки гри."), Cyber.DIM, 10.5f))
    }

    private fun buildPad(parent: LinearLayout) {
        section(parent, tr("Touch controls", "Сенсорне керування"))
        parent.addView(ui.label(tr("Scheme", "Схема"), top = 4))
        val schemeHint = ui.body("", Cyber.MUTED, 11f)
        fun hint() {
            schemeHint.text = if (live.controlScheme == LiveSettings.SCHEME_TOUCH)
                tr("Touches act as mouse and keyboard: stick = WASD, swipe = look, in menus a tap clicks.",
                    "Дотики працюють як миша та клавіатура: стік = WASD, свайп = огляд, у меню дотик = клік.")
            else tr("A virtual Xbox controller.", "Віртуальний геймпад Xbox.")
        }
        hint()
        val (scheme, _) = ui.segmented(LiveSettings.SCHEME_LABELS, live.controlScheme) { i ->
            live.controlScheme = i
            live.save(activity)
            hint()
            onPadChanged()
        }
        parent.addView(scheme)
        parent.addView(schemeHint)
        parent.addView(ui.slider(tr("Look sensitivity (touch)", "Чутливість огляду (дотики)"),
            LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.lookSens, { "$it %" },
            onChange = { v ->
                live.lookSens = v
                onPadChanged()
            },
            onDone = { live.save(activity) },
            step = 10,
        ).first)
        parent.addView(ui.ghost(tr("Edit layout", "Змінити розкладку"), Cyber.YELLOW) { onEditLayout() },
            ui.full(View(activity), top = 8))
        parent.addView(ui.toggle(tr("Show", "Показувати"), tr("Off: only the gear button stays on screen.", "Вимк — на екрані залишається лише шестірня."), live.padEnabled) { on ->
            live.padEnabled = on
            live.save(activity)
            onPadChanged()
        }.first)
        parent.addView(ui.label(tr("Auto-hide when not touched", "Автоприховування без дотиків"), top = 6))
        val (hide, _) = ui.segmented(LiveSettings.AUTO_HIDE_LABELS,
            LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0)) { i ->
            live.padAutoHideSec = LiveSettings.AUTO_HIDE_SECONDS[i]
            live.save(activity)
            onPadChanged()
        }
        parent.addView(hide)
        parent.addView(ui.slider(tr("Opacity", "Непрозорість"), 20, 100, live.padOpacity, { "$it %" },
            onChange = { v ->
                live.padOpacity = v
                onPadChanged()
            },
            onDone = { live.save(activity) },
            step = 5,
        ).first)
    }

    private fun buildHud(parent: LinearLayout) {
        section(parent, tr("HUD over the game", "HUD поверх гри"))
        val (seg, _) = ui.segmented(LiveSettings.HUD_LABELS, live.hudMode) { i ->
            live.hudMode = i
            live.save(activity)
            onHudChanged()
        }
        parent.addView(seg, ui.full(seg, 8))
    }

    // ---------------------------------------------------------------- the game's graphics groups

    private fun buildGraphics(parent: LinearLayout) {
        gfxStatus = ui.body("", Cyber.MUTED, 11f)
        parent.addView(gfxStatus)
        parent.addView(ui.body(tr("The game engine's own switches; they change on the fly and are remembered.",
            "Перемикачі самого рушія гри, змінюються на льоту й запам’ятовуються."),
            Cyber.DIM, 10.5f))
        for (g in GameGraphics.groups) {
            section(parent, g.title)
            val hint = ui.body("", Cyber.MUTED, 10.5f)
            val (seg, select) = ui.segmented(g.levels.map { it.label }, live.gfxLevel(g), Cyber.CYAN) { i ->
                live.setGfxLevel(g, i)
                live.save(activity)
                applyGroup(g)
            }
            gfxSelectors[g.id] = select
            gfxHints[g.id] = hint
            parent.addView(seg, ui.full(seg, 6))
            parent.addView(hint)
        }
        section(parent, tr("Crowds and traffic", "Натовп і транспорт"))
        parent.addView(ui.slider(tr("Population", "Населення"), 0, 100, live.population, { if (it == 0) tr("off", "вимк") else "$it %" },
            onChange = { v -> live.population = v },
            onDone = {
                live.save(activity)
                GameGraphics.applyPopulation(live.population)
            },
            step = 5,
        ).first)
        parent.addView(ui.body(tr("0 %: no pedestrians or cars; 100 %: as the game set it. In between, the share of parked cars and " +
            "the spawn limit shrink; how noticeable the limit is has not been checked. Affects people and " +
            "cars that spawn anew, not those already there.",
            "0 % — перехожих і машин немає; 100 % — як задала гра. Між ними зменшується частка " +
            "припаркованих машин і ліміт появи; наскільки ліміт помітний, не перевірено. Діє на тих, хто " +
            "з’являється заново, а не на тих, хто вже стоїть."), Cyber.DIM, 10.5f))
    }

    private fun applyGroup(g: GameGraphics.Group) {
        val level = live.gfxLevel(g)
        val missing = GameGraphics.apply(g, level)
        val lv = g.levels[level]
        gfxHints[g.id]?.apply {
            text = when {
                missing < 0 -> tr("${lv.hint} — applies once the game has loaded", "${lv.hint} — застосується, коли гра завантажиться")
                missing > 0 -> tr("${lv.hint} — the game did not let $missing variable(s) change (see the log)",
                    "${lv.hint} — $missing змін. гра не дала змінити (див. лог)")
                else -> lv.hint
            }
            setTextColor(if (missing > 0) Cyber.RED else Cyber.MUTED)
        }
    }

    private fun refreshGraphics() {
        val ready = CyPortJni.nativeGameVarsReady()
        gfxStatus.text = if (ready) tr("Game ready: changes apply at once", "Гра доступна: зміни застосовуються одразу")
        else tr("The game has not created its settings yet: the choice applies after loading",
            "Гра ще не створила свої налаштування — вибір застосується після завантаження")
        gfxStatus.setTextColor(if (ready) Cyber.GREEN else Cyber.MUTED)
        for (g in GameGraphics.groups) {
            gfxSelectors[g.id]?.invoke(live.gfxLevel(g))
            gfxHints[g.id]?.text = g.levels[live.gfxLevel(g)].hint
        }
    }

    private fun buildActions(parent: LinearLayout) {
        parent.addView(ui.divider())
        exitBtn = ui.ghost(tr("Quit to launcher", "Вийти в лаунчер"), Cyber.RED) {
            // Two taps within 3 s: the game is not saved by this.
            val now = SystemClock.elapsedRealtime()
            if (now - exitArmedMs < 3000L) {
                onExit()
            } else {
                exitArmedMs = now
                exitBtn.text = tr("PRESS AGAIN — THE GAME WILL CLOSE", "НАСТИСНІТЬ ЩЕ РАЗ — ГРА ЗАКРИЄТЬСЯ")
                handler.postDelayed({ exitBtn.text = tr("QUIT TO LAUNCHER", "ВИЙТИ В ЛАУНЧЕР") }, 3000L)
            }
        }
        parent.addView(ui.row(ui.ghost(tr("Continue", "Продовжити"), Cyber.CYAN) { hide() }, exitBtn))
        parent.addView(ui.body(tr("Quitting saves the shader cache and the log. The game saves your progress itself: save in its " +
            "menu first.",
            "Вихід зберігає кеш шейдерів і лог. Прогрес гри зберігає сама гра — " +
            "спочатку збережіться в її меню."), Cyber.DIM, 10.5f))
    }

    // ---------------------------------------------------------------- state

    private val statusUpdater = object : Runnable {
        override fun run() {
            if (!isShown) return
            refreshStatus()
            handler.postDelayed(this, 500L)
        }
    }

    private fun refreshStatus() {
        CyPortJni.nativeGetMtlfxState(mtlfxState)
        val (mActive, mImpl, mw, mh, mow, moh) = mtlfxState
        val implName = LiveSettings.MTLFX_LABELS[if (mImpl == LiveSettings.MTLFX_SGSR2) 1 else 0]
        mtlfxStatus.text = when {
            mActive == 0 -> tr("Not in use: the game does not upscale with MetalFX right now",
                "Не використовується: гра зараз не масштабує через MetalFX")
            mImpl != live.mtlfxUpscaler -> tr("Now: $implName (SGSR 2 is not possible here, see the log), $mw×$mh → $mow×$moh",
                "Зараз: $implName (SGSR 2 тут неможливий, див. лог), $mw×$mh → $mow×$moh")
            else -> tr("Now: $implName, $mw×$mh → $mow×$moh", "Зараз: $implName, $mw×$mh → $mow×$moh")
        }
        mtlfxStatus.setTextColor(when {
            mActive == 0 -> Cyber.MUTED
            mImpl != live.mtlfxUpscaler -> Cyber.YELLOW
            else -> Cyber.GREEN
        })
        if (frameGenLaunched) {
            val st = CyPortJni.nativeGetFrameGenStatus()
            fgStatus.text = st
            fgStatus.setTextColor(if (st.startsWith("!")) Cyber.RED else Cyber.MUTED)
        }
        val gst = CyPortJni.nativeGetGameFgStatus()
        gameFgStatus.text = gst.ifEmpty { tr("Not active in this run (off in the game, or MetalFX not chosen there)",
            "Не працювала в цьому запуску (у грі вимкнена або не вибрано MetalFX)") }
        // ". <engine>: <why>" = the chosen engine made no frame (game_fg_status_text, metal_runtime_mtlfx.inl).
        val fgWhy = gst.contains("LSFG:")
        gameFgStatus.setTextColor(if (gst.isEmpty()) Cyber.MUTED else if (fgWhy) Cyber.YELLOW else Cyber.GREEN)
    }

    fun show() {
        if (isShown) return
        root.visibility = View.VISIBLE
        root.bringToFront()
        refreshStatus()
        handler.postDelayed(statusUpdater, 500L)
    }

    fun hide() {
        if (!isShown) return
        root.visibility = View.GONE
        handler.removeCallbacks(statusUpdater)
        onClosed()
    }

    // The initializer block is the last thing in the class on purpose: Kotlin runs property initializers and init
    // blocks in the order they are written, so a page built here may use any property declared above. Twice
    // (0.1.107 and 0.1.114) a map declared below this block was still null when a page was built, and the game
    // activity crashed at launch.
    init {
        val content = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(16), dp(12), dp(16), dp(16))
        }
        content.addView(buildTitle())
        // Two pages: the port's own settings and the game's graphics groups.
        val portPage = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        val gfxPage = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL; visibility = View.GONE }
        val (tabs, _) = ui.segmented(listOf(tr("PORT", "ПОРТ"), tr("GRAPHICS", "ГРАФІКА")), 0, Cyber.YELLOW) { i ->
            portPage.visibility = if (i == 0) View.VISIBLE else View.GONE
            gfxPage.visibility = if (i == 1) View.VISIBLE else View.GONE
            if (i == 1) refreshGraphics()
        }
        content.addView(tabs, ui.full(tabs, 8))
        buildMtlfxUpscaler(portPage)
        buildWidescreen(portPage)
        buildFpsLimit(portPage)
        buildLowLatency(portPage)
        buildFrameGen(portPage)
        buildGameFg(portPage)
        buildGpu(portPage)
        buildAdpf(portPage)
        buildCpu(portPage)
        buildPad(portPage)
        buildHud(portPage)
        buildGraphics(gfxPage)
        content.addView(portPage)
        content.addView(gfxPage)
        buildActions(content)

        val scroll = ScrollView(activity).apply {
            isFillViewport = true
            isVerticalScrollBarEnabled = false
            setBackgroundColor(0xF00B0E14.toInt())
            // Swallow touches on the panel's own empty areas (they must not close it through the scrim).
            isClickable = true
            addView(content)
        }
        val screenW = activity.resources.displayMetrics.widthPixels
        val width = minOf(dp(400), (screenW * 0.48f).toInt()).coerceAtLeast(dp(260))
        root.addView(View(activity).apply { setBackgroundColor(Cyber.YELLOW) },
            FrameLayout.LayoutParams(dp(2), FrameLayout.LayoutParams.MATCH_PARENT, Gravity.END).apply {
                rightMargin = width
            })
        root.addView(scroll, FrameLayout.LayoutParams(width, FrameLayout.LayoutParams.MATCH_PARENT, Gravity.END))
    }
}

private operator fun IntArray.component6(): Int = this[5]

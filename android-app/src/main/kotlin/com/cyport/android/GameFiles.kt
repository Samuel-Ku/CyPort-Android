package com.cyport.android

import android.content.Context
import java.io.File

/**
 * Checks the game folder against the list of files a working install has (assets/game_files.tsv, written by
 * tools/game_manifest.py from a complete copy of Cyberpunk 2077 2.5.0 for Mac). The launcher runs it before a start:
 * without the game's archives the game stops itself within a second (friend's log 2026-12-02, cyport_20261202_213057:
 * no archive/mac at all -> the game's own breakpoint, SIGTRAP, 0.8 s after start), which a player cannot read.
 *
 * Only names and sizes are compared (stat of ~90 files, milliseconds), never contents.
 */
object GameFiles {
    private class Entry(val group: String, val sizeCheck: Boolean, val size: Long, val path: String)

    /** A file that blocks the start: missing, or with another size than in a working install. */
    class Problem(val path: String, val expected: Long, val actual: Long) {
        val missing: Boolean get() = actual < 0
    }

    class Result(
        val root: String,
        val problems: List<Problem>,
        /** Voice-over packs found, any language (e.g. archive/mac/content/lang_pl_voice.archive). Never a problem. */
        val voicesInstalled: List<String>,
        /** archive/mac/ep1 exists: Phantom Liberty is checked too. */
        val ep1Installed: Boolean,
        val checkedFiles: Int,
        val checkedBytes: Long,
        /** The list could not be read from the APK (nothing was checked). */
        val noList: Boolean = false,
    ) {
        val ok: Boolean get() = problems.isEmpty()
        val missingCount: Int get() = problems.count { it.missing }
        val wrongSizeCount: Int get() = problems.count { !it.missing }
    }

    const val EXE = "Cyberpunk2077.app/Contents/MacOS/Cyberpunk2077"
    /** A voice-over pack of any language the game ships (`lang_pl_voice.archive`, ...). */
    private val VOICE_ARCHIVE = Regex("^lang_.+_voice\\.archive$", RegexOption.IGNORE_CASE)
    // One entry list per manifest: GOG's game_files.tsv and Steam's game_files_steam.tsv.
    private val entries = HashMap<String, List<Entry>>()

    /** The Steam release of the same build ships Steam's game-services libraries instead of GOG's. */
    const val STEAM_SERVICES = "Cyberpunk2077.app/Contents/Frameworks/libGameServicesSteam.dylib"

    fun isSteam(root: File): Boolean = File(root, STEAM_SERVICES).isFile

    private fun load(ctx: Context, steam: Boolean): List<Entry> {
        val name = if (steam) "game_files_steam.tsv" else "game_files.tsv"
        entries[name]?.let { return it }
        val list = ctx.assets.open(name).bufferedReader().useLines { lines ->
            lines.filter { it.isNotBlank() && !it.startsWith("#") }.mapNotNull { line ->
                val c = line.split('\t')
                if (c.size < 4) null else Entry(c[0], c[1] == "size", c[2].toLongOrNull() ?: -1L, c[3])
            }.toList()
        }
        entries[name] = list
        return list
    }

    /**
     * [rel] under [root] the way the runtime opens game files (darwin_errno_fs.cpp, resolve_ci_path): macOS ignores
     * letter case and the game relies on it (it asks for archive/mac, installs have archive/Mac), while the shared
     * storage of some phones tells case apart. A component that exists as written is kept; a missing one is looked up
     * case-insensitively in its folder. The app bundle is opened by the loader as written, so it is not resolved.
     */
    private class CaseResolver(private val root: File) {
        private val listings = HashMap<String, Array<String>>()

        fun resolve(rel: String): File {
            if (rel.startsWith("Cyberpunk2077.app/")) return File(root, rel)
            var cur = root
            for (part in rel.split('/')) {
                val exact = File(cur, part)
                if (exact.exists()) { cur = exact; continue }
                val names = listings.getOrPut(cur.path) { cur.list() ?: emptyArray() }
                val other = names.firstOrNull { it.equals(part, ignoreCase = true) } ?: return File(root, rel)
                cur = File(cur, other)
            }
            return cur
        }
    }

    /** Checks [root] (the folder with Cyberpunk2077.app). Off the UI thread: it stats every listed file. */
    fun check(ctx: Context, root: File): Result {
        val list = try { load(ctx, isSteam(root)) } catch (_: Exception) {
            return Result(root.absolutePath, emptyList(), emptyList(), false, 0, 0, noList = true)
        }
        val resolver = CaseResolver(root)
        val ep1 = resolver.resolve("archive/mac/ep1").isDirectory
        val problems = ArrayList<Problem>()
        val installedVoices = ArrayList<String>()
        // Archive folders that carry voice packs in the manifest: the installed languages are listed from them.
        val voiceFolders = LinkedHashSet<String>()
        var files = 0
        var bytes = 0L
        for (e in list) {
            if (e.group == "ep1" && !ep1) continue
            val folder = e.path.substringBeforeLast('/')
            if (e.group == "voice" && folder.endsWith("/ep1") && !ep1) continue
            val f = resolver.resolve(e.path)
            val actual = if (f.isFile) f.length() else -1L
            files++
            bytes += if (e.size > 0) e.size else 0
            if (e.group == "voice") {
                // Voice-over is the player's choice and may be any language; a voice pack never blocks a start.
                voiceFolders.add(folder)
                continue
            }
            if (actual < 0 || (e.sizeCheck && actual != e.size)) problems.add(Problem(e.path, e.size, actual))
        }
        // Voice packs are optional: accept every language present in the folder, not only the two the reference copy
        // happened to have (the manifest lists en and ru; a Polish-only install is complete for a Polish player).
        // Listing the folder also sees languages that are not in the manifest at all. Nothing here is a problem.
        for (folder in voiceFolders) {
            val names = resolver.resolve(folder).list()?.filter { VOICE_ARCHIVE.matches(it) }.orEmpty()
            installedVoices += names.sorted().map { "$folder/$it" }
        }
        return Result(root.absolutePath, problems, installedVoices, ep1, files, bytes)
    }

    /** The executable has another size than the supported build: a different game version (or a damaged copy). */
    fun wrongExecutable(r: Result): Boolean = r.problems.any { it.path == EXE && !it.missing }

    /** Only the executable differs, everything else is there: another version of the game rather than a cut copy. */
    fun anotherVersion(r: Result): Boolean = wrongExecutable(r) && r.missingCount == 0

    /** One line for the game's log: what the check that let this start through found. */
    fun logLine(r: Result): String = when {
        r.noList -> "no file list in the APK, nothing checked"
        else -> "${r.checkedFiles} files (${gib(r.checkedBytes)}) in ${r.root}: " +
            (if (r.ok) "all present with the expected sizes" else "${r.missingCount} missing, ${r.wrongSizeCount} wrong size") +
            ", Phantom Liberty ${if (r.ep1Installed) "checked" else "not installed (archive/mac/ep1 missing)"}" +
            (if (r.voicesInstalled.isNotEmpty()) ", voice-over: ${voiceLangs(r.voicesInstalled)}"
             else ", no voice-over packs")
    }

    /** The installed voice languages, e.g. `pl` or `en, pl`. */
    private fun voiceLangs(paths: List<String>): String = paths
        .map { it.substringAfterLast('/').removePrefix("lang_").removeSuffix("_voice.archive") }
        .distinct().sorted().joinToString(", ")

    private fun gib(b: Long): String = String.format(java.util.Locale.US, "%.2f GB", b / 1e9)

    private fun size(b: Long): String = when {
        b >= 1_000_000_000L -> gib(b)
        b >= 1_000_000L -> String.format(java.util.Locale.US, "%.1f MB", b / 1e6)
        b >= 1_000L -> String.format(java.util.Locale.US, "%.0f KB", b / 1e3)
        else -> "$b B"
    }

    /** The details for the dialog: what is missing or damaged, and what to do. */
    fun report(r: Result): String {
        val sb = StringBuilder()
        sb.append(tr("Game folder: ${r.root}\n", "Тека гри: ${r.root}\n"))
        if (r.noList) {
            sb.append(tr("The list of game files is missing from the app: nothing was checked.",
                "Списку файлів гри немає в застосунку — нічого не перевірено."))
            return sb.toString()
        }
        sb.append(tr("Checked ${r.checkedFiles} files (${gib(r.checkedBytes)}).\n",
            "Перевірено файлів: ${r.checkedFiles} (${gib(r.checkedBytes)}).\n"))
        if (wrongExecutable(r)) {
            sb.append(tr("\nThe game's executable has another size than the supported build. CyPort runs Cyberpunk 2077 " +
                "2.5.0 for Mac (GOG or Steam); another version or a damaged copy does not start.\n",
                "\nВиконуваний файл гри іншого розміру, ніж у підтримуваної збірки. CyPort запускає Cyberpunk 2077 " +
                    "2.5.0 для Mac (GOG або Steam); інша версія або пошкоджена копія не запуститься.\n"))
        }
        val missing = r.problems.filter { it.missing }
        if (missing.isNotEmpty()) {
            sb.append(tr("\nMISSING (${missing.size}):\n", "\nВІДСУТНІ (${missing.size}):\n"))
            missing.groupBy { it.path.substringBeforeLast('/', "") }.forEach { (dir, items) ->
                sb.append("  ${if (dir.isEmpty()) "." else dir}/\n")
                items.forEach { p ->
                    val name = p.path.substringAfterLast('/')
                    val note = if (p.expected > 0) "  (${size(p.expected)})" else ""
                    sb.append("    $name$note\n")
                }
            }
        }
        val damaged = r.problems.filter { !it.missing }
        if (damaged.isNotEmpty()) {
            sb.append(tr("\nWRONG SIZE - copied incompletely or another version (${damaged.size}):\n",
                "\nНЕПРАВИЛЬНИЙ РОЗМІР — скопійовано не повністю або інша версія (${damaged.size}):\n"))
            damaged.forEach { p ->
                // Rounded sizes, or the exact bytes when rounding hides the difference.
                val (a, e) = size(p.actual).let { a -> val e = size(p.expected)
                    if (a != e) a to e else tr("${p.actual} B", "${p.actual} Б") to tr("${p.expected} B", "${p.expected} Б") }
                sb.append(tr("  ${p.path}\n    is $a, must be $e\n", "  ${p.path}\n    зараз $a, має бути $e\n"))
            }
        }
        if (!r.ok) {
            sb.append(tr("\nCopy the game folder again, completely: the paths above are inside the game folder " +
                "(the one with Cyberpunk2077.app), e.g. ${r.root}/archive/mac/content/*.archive.\n",
                "\nСкопіюйте теку гри заново й повністю: шляхи вище — всередині теки гри (тієї, де " +
                    "Cyberpunk2077.app), наприклад ${r.root}/archive/mac/content/*.archive.\n"))
        }
        if (!r.ep1Installed) {
            sb.append(tr("\nPhantom Liberty (archive/mac/ep1) is not installed: the base game starts without it.\n",
                "\nPhantom Liberty (archive/mac/ep1) не встановлено — базова гра запуститься без нього.\n"))
        }
        if (r.voicesInstalled.isNotEmpty()) {
            sb.append(tr("\nVoice-over packs found: ${voiceLangs(r.voicesInstalled)} (any language works).\n",
                "\nЗнайдено пакети озвучення: ${voiceLangs(r.voicesInstalled)} (підходить будь-яка мова).\n"))
        } else {
            sb.append(tr("\nNo voice-over pack (lang_*_voice.archive) found: the start is not blocked, the game may " +
                "run without speech.\n",
                "\nПакетів озвучення (lang_*_voice.archive) немає: запуск не блокується, гра може працювати без голосу.\n"))
        }
        return sb.toString()
    }
}

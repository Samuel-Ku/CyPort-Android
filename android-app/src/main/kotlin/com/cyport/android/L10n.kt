package com.cyport.android

import android.content.Context

/**
 * Interface language of the launcher and the in-game panel: English unless the player picked Ukrainian in the
 * launcher ("Language" on the Settings tab). Texts are written where they are used, as tr("English", "Українська"):
 * one place to read both, no resource ids to keep in step.
 *
 * Each process (launcher, ":game") calls [load] when it starts; the in-game panel is built after that, so it shows
 * the language the launcher had when the game was started.
 */
object L10n {
    private const val KEY_LANGUAGE = "ui_language"  // "en" (default) or "uk"

    @Volatile
    var ukrainian: Boolean = false
        private set

    fun load(ctx: Context) {
        val saved = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
            .getString(KEY_LANGUAGE, "en")
        // "ru" is what builds with the Russian interface saved; those players get Ukrainian after this update.
        ukrainian = saved == "uk" || saved == "ru"
    }

    fun setUkrainian(ctx: Context, uk: Boolean) {
        ukrainian = uk
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit()
            .putString(KEY_LANGUAGE, if (uk) "uk" else "en").apply()
    }
}

/** The text in the interface language: [en] by default, [uk] when the player chose Ukrainian. */
fun tr(en: String, uk: String): String = if (L10n.ukrainian) uk else en

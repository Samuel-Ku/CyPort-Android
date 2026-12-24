# Installing PC mods on the macOS game under CyPort-Android

These notes summarize what was actually placed on the POCO for the mod-stack lab and what each file
type needs. Paths on the device in the lab were under the game root (`/sdcard/Download/games/CP2077`
on that test setup; stock CyPort uses the folder selected in the launcher).

## File types and layouts

| Mod content | Where it goes | Loader needed |
|---|---|---|
| `.archive` asset/body/clothing pack | `<game_root>/archive/Mac/mod/<name>.archive` | CyPort archive loader only; restart the game |
| `.xl` ArchiveXL extension | `<game_root>/archive/Mac/mod/<name>.xl` | ArchiveXL plugin through RED4ext |
| TweakXL `.yaml` tweaks | `<game_root>/r6/tweaks/<author>/<file>.yaml` | TweakXL plugin through RED4ext |
| `.reds` scripts | compiled cache / script pack, not dropped raw | Codeware/redscript pipeline; see CyPort's offline pack tools |
| CET Lua mods (`init.lua`, AMM collabs) | `<game_root>/red4ext/plugins/cyber_engine_tweaks/mods/<mod>/` | CET plugin through RED4ext |
| Optional CET/AMM helper files inside a Nexus ZIP | same as above | skipped for an archive-only install if CET is not being used |

The launcher/archive list printed by CyPort may show the folder as `archive/mac/mod` because the
loader lower-cases paths; creating `archive/Mac/mod` on the device works in the lab.

## What was tested on the POCO

The lab stack (RED4ext + GOG-patched TweakXL 1.11.4, ArchiveXL 1.27.4, Codeware 1.21.2) loaded
against the GOG 2.5.0 executable. Observed loader behavior:

- Loose `.archive` mods were listed by the game's archive manager without conversion. A smoke test
  with the `PokesOut` archive placed a file in `archive/Mac/mod` and the game rendered frames for the
  lab window before being stopped and the test file removed.
- *After Dark Lingerie* (Nola Dreamer, Nexus mod 19459, file version 1.3) installed three files:
  - `archive/Mac/mod/ND_After_Dark_Lingerie_FemV.archive`
  - `archive/Mac/mod/ND_After_Dark_Lingerie_FemV.xl`
  - `r6/tweaks/nola_dreamer/ND_After_Dark_Lingerie_FemV.yaml`

  In the lab run TweakXL read the YAML and imported it in memory (`213779 records / 3443468 flats`);
  ArchiveXL loaded the `.xl`, enumerated 22 `.archive` entries and printed three
  `OutfitSlots.*` warnings because Equipment-EX is not installed. The game reached rendered frames
  and ran for about 15 seconds without a crash. In-world visible placement was **not** checked in
  that run.

Other adult mods were staged later while the game was closed:

- **Panam Body Enhanced** (Nexus 4843, 2.21) and **Judy Enhanced Body** (Nexus 10150, 1.0.5):
  archive-only installs of `Panam_Enhanced_Hyst_Body.archive` and
  `Judy_Enhanced_Hyst_Body.archive`. The ZIPs also contain optional CET/AMM Lua appearance files;
  those were skipped until CET is validated on device. These body replacements can load without
  those Lua files, but the AMM menus for switching custom appearances will not exist without CET/AMM.
- **NPCs Enhancement - Hyst Bodies** (Nexus 9887, 1.0.4): single archive
  `0_Hyst_NPCs_Enhancement.archive`.
- **Nola Romantic Lingerie Set NSFW** (Nexus 15933, 1.3): `.archive` + `.xl` in `archive/Mac/mod`
  and YAML in `r6/tweaks/nola_dreamer/`.

The archive manager verified 24 managed files after those installs. `UserSettings.json` and the
126-file save aggregate were unchanged across the install (the game was not launched by the install
step). In-game visual checks for the body/romantic mods remain pending.

## CET status for optional files

CET 1.38.0 was validated on the POCO at boot/Lua level: the Lua VM loads mods and fires `onInit`,
`TweakDBLoad` fires `onTweak`, and the GOG hooks chain through ArchiveXL/Codeware. The optional CET
Lua appearance/menu files skipped in the archive-only installs can therefore be tried next, but
overlay rendering and in-world item/spawner behavior were not yet verified when these notes were
written. Keep them separate from archive-only installs while testing.

## Practical gotchas

- **One variable at a time.** Add one mod group (archive-only, then YAML, then `.xl`) and check the
  log before adding the next. On the lab stack TweakXL reports warnings for missing records/flats;
  ArchiveXL reports missing hooks; the game may still run.
- **Equipment-EX is not installed.** Nola outfit tweaks emit `OutfitSlots.*` warnings, and outfit
  systems that depend on Equipment-EX will not work. Upstream notes that Equipment-EX needs
  Codeware's unported `WidgetSpawningService` GOG hooks.
- **Virtual Atelier** also depends on unported GOG Codeware/ArchiveXL pieces in the upstream port;
  do not expect its shop UI to work until those hooks are ported and tested.
- **Archives are read at startup.** Adding or removing `.archive` files requires restarting the
  game, and the game must not be running while changing `archive/Mac/mod` (the archive manager in
  the lab refused to modify files while the game process existed).
- **Save metadata is rewritten by the game.** Starting the game can regenerate files such as
  `saves/EnabledMods.json` and `saves/HDRUserSettings.json`; hash the whole save tree and
  `UserSettings.json` before and after, but do not treat generated-file changes as save corruption.
  Never overwrite a player's real saves with a copied backup; keep restore copies on the device or
  in a lab-only location, and never copy save bytes to another machine.
- **CET Lua optional files are not harmless when CET is absent.** They are simply ignored if CET is
  not installed, but leaving them in a `mods/` tree does nothing until CET loads. The archive-only
  installs above intentionally omit them so that the on-disk layout matches what is actually active.
- **No game files in this repository.** Mods and the game itself must be obtained by the user under
  their own accounts/licenses. Nexus downloads require the user's own session and must not be
  committed or redistributed here.

## Rollback checklist

1. Stop the game (force-stop if it is a lab run).
2. Restore the original `red4ext/` tree (or remove the lab-only `red4ext` additions) and the
   original launcher APK if a lab APK was installed.
3. Remove only the mod files you added from `archive/Mac/mod` and `r6/tweaks/`; keep any pre-existing
   owner mods.
4. Verify `UserSettings.json`, the save tree, and the restored `red4ext/` file hashes against the
   pre-test records.

#pragma once

#include <string>

// A mobile profile for the game's own hidden settings (cp2077_mobile_profile): Cyberpunk keeps several options that the
// graphics menu never shows - crowd density, HDD streaming mode, motion blur, anisotropy - and those are exactly the
// expensive ones on a phone. The port already serves a patched options.json to the game, so changing the saved values
// here is the same mechanism, applied to the player's file instead of the option lists.
//
// Opt-in through the cyport_mobile_profile marker. The first application backs the original file up next to it
// (UserSettings.json.cyport_orig), so the player's own settings can be restored by copying it back.
namespace cyport::game {

// Returns the number of values changed (0 when the marker is off, the file is absent or nothing needed changing).
int apply_mobile_profile(const std::string& data_dir, bool enabled);

}  // namespace cyport::game

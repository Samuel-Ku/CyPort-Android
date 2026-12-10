#include "cp2077_mobile_profile.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "../core/logger.hpp"

namespace cyport::game {
namespace {

constexpr const char* kTag = "MOBILE";

struct Setting {
    const char* name;
    const char* value;  // JSON literal, quotes included for strings
    int index;          // position in the option's value list (the game stores it next to the value)
};

// The profile: only settings that are cheap to lose on a phone. Textures, colour precision and the MetalFX quality stay
// as the player set them - those are the picture, and the phone has the memory for them.
constexpr Setting kSettings[] = {
    {"CrowdDensity", "\"Medium\"", 1},   // crowds cost CPU and draw calls; Medium keeps the city alive
    {"MotionBlur", "\"Off\"", 0},        // a full-screen pass that a 60 Hz presented stream does not need
    {"Anisotropy", "8", 2},              // free on Adreno, sharper roads; the game caps at 16
    {"HDDMode", "\"Auto\"", 2},          // stream instead of holding the whole district in memory
};

std::string user_settings_path(const std::string& data_dir) {
    return data_dir + "/home/Library/Application Support/CD Projekt Red/Cyberpunk 2077/UserSettings.json";
}

bool read_file(const std::string& path, std::string* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool write_file(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

// Replaces the "value" (and "index") of every option object named `name` in the text. The game writes one object per
// option with the name first, so the search is a plain find plus the fields that follow it.
int replace_option(std::string* text, const Setting& s) {
    int changed = 0;
    const std::string needle = std::string("\"name\": \"") + s.name + "\"";
    size_t pos = 0;
    while ((pos = text->find(needle, pos)) != std::string::npos) {
        // The object ends at the first closing brace after the name.
        const size_t end = text->find('}', pos);
        if (end == std::string::npos) break;
        size_t pos_after = pos + needle.size();

        const size_t v = text->find("\"value\":", pos_after);
        if (v != std::string::npos && v < end) {
            size_t vs = v + 8;
            while (vs < end && ((*text)[vs] == ' ' || (*text)[vs] == '\t')) ++vs;
            size_t ve = vs;
            while (ve < end && (*text)[ve] != ',' && (*text)[ve] != '\n' && (*text)[ve] != '}') ++ve;
            while (ve > vs && ((*text)[ve - 1] == ' ' || (*text)[ve - 1] == '\t')) --ve;
            const std::string current = text->substr(vs, ve - vs);
            if (current != s.value) {
                text->replace(vs, ve - vs, s.value);
                // The replaced text can differ in length: recompute the end of the object and the search position.
                const size_t end2 = text->find('}', pos);
                const size_t idx = text->find("\"index\":", pos_after);
                if (idx != std::string::npos && idx < end2) {
                    size_t is = idx + 8;
                    while (is < end2 && ((*text)[is] == ' ' || (*text)[is] == '\t')) ++is;
                    size_t ie = is;
                    while (ie < end2 && (*text)[ie] >= '0' && (*text)[ie] <= '9') ++ie;
                    if (ie > is) {
                        const int now = std::atoi(text->substr(is, ie - is).c_str());
                        if (now != s.index) text->replace(is, ie - is, std::to_string(s.index));
                    }
                }
                ++changed;
                pos = end2;
                continue;
            }
        }
        pos = end + 1;
    }
    return changed;
}

}  // namespace

int apply_mobile_profile(const std::string& data_dir, bool enabled) {
    if (!enabled) return 0;
    const std::string path = user_settings_path(data_dir);
    std::string text;
    if (!read_file(path, &text)) {
        CYP_LOGW(kTag, "mobile profile: %s is not there yet (the game has not saved its settings), nothing applied",
                 path.c_str());
        return 0;
    }
    // One backup, made before the first change ever; the player can restore it by copying it over UserSettings.json.
    const std::string backup = path + ".cyport_orig";
    if (::access(backup.c_str(), F_OK) != 0) {
        if (!write_file(backup, text)) {
            CYP_LOGW(kTag, "mobile profile: could not write the backup '%s', settings left untouched", backup.c_str());
            return 0;
        }
        CYP_LOGI(kTag, "mobile profile: original settings saved to '%s'", backup.c_str());
    }
    int changed = 0;
    for (const Setting& s : kSettings) changed += replace_option(&text, s);
    if (changed == 0) {
        CYP_LOGI(kTag, "mobile profile: already applied (nothing to change)");
        return 0;
    }
    if (!write_file(path, text)) {
        CYP_LOGW(kTag, "mobile profile: could not write '%s'", path.c_str());
        return 0;
    }
    CYP_LOGI(kTag, "mobile profile applied: %d value(s) changed in the game's saved settings", changed);
    return changed;
}

}  // namespace cyport::game

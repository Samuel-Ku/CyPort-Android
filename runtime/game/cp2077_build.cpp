#include "game/cp2077_build.hpp"

#include <atomic>

namespace cp2077::build {
namespace {

std::atomic<Kind> g_kind{Kind::Gog};

// GOG -> Steam: whole functions moved by one offset each (found by their instruction words, the PC-relative fields
// masked), so a range of GOG offsets maps by adding its delta. Data addresses and single sites map one to one.
struct Range {
    uint64_t lo, hi;
    int64_t delta;
};
constexpr Range kSteamRanges[] = {
    {0x0000ee00ULL, 0x0000ef00ULL, 0x20},          // memory-pool sizes (pool_*_to_4gb)
    {0x03a71c00ULL, 0x03a73700ULL, 0xf06754},      // device capability function, frame-generation accessor
    {0x043959f0ULL, 0x04397900ULL, -0x31734b8},    // FSR 3 manager Upscale / PrepareFrameGeneration
    {0x0458c600ULL, 0x0458c900ULL, -0x316cfd8},    // renderer: FSR 3 frame-generation start-up check
    {0x04606c60ULL, 0x04606c80ULL, -0x316af98},    // frame-generation state accessor
    {0x047bd400ULL, 0x047c2d00ULL, 0x8187d8},      // graphics settings: upscaler list, presets, first-run defaults
    {0x047d4600ULL, 0x047d7500ULL, 0x8187dc},      // SelectTextureQualityLevel, MapRenderingSettingsToInGameSettings
    {0x00498f00ULL, 0x00499100ULL, 0x7ee6a8},      // Wwise AkAVAudioEngineSink spatial gate
    {0x012be4a4ULL, 0x012be4c0ULL, 0x3c628f0},     // config variable base constructor
};
struct Site {
    uint64_t gog, steam;
};
constexpr Site kSteamSites[] = {
    {0x03c567ecULL, 0x04d868ccULL},  // engine watchdog: the timeout report ("!!! EngineWatchdog timeout!")
    {0x09d239a8ULL, 0x09d231f0ULL},  // global: the renderer
    {0x09a281a8ULL, 0x09d0be60ULL},  // global: the device pointer the frame-generation accessor reads
    {0x077a6a08ULL, 0x077a2a08ULL},  // GOT slot of the global that holds the config system
    {0x0781ce78ULL, 0x07827400ULL},  // vtable: config variable, bool
    {0x0781cdf8ULL, 0x07838b80ULL},  // vtable: config variable, float
    {0x078278c8ULL, 0x07829f20ULL},  // vtable: config variable, int
    {0x00f9654cULL, 0x00ff6cf0ULL},  // vtable slot 4 of the bool variable
    {0x00f9163cULL, 0x0121ecb0ULL},  // vtable slot 4 of the float variable
    {0x0104e490ULL, 0x0100e0c8ULL},  // vtable slot 4 of the int variable
};
// Words that differ at the mapped address: PC-relative instructions (ADRP / ADD of a global, BL) and a store whose
// offset into a global differs. Everything else is the same word.
struct Word {
    uint64_t gog;
    uint32_t gog_word, steam_word;
};
constexpr Word kSteamWords[] = {
    {0x012be4a4ULL, 0xd0032de8u, 0xd0016e68u},  // adrp x8, <variable vtable page>
    {0x012be4a8ULL, 0x91066108u, 0x91242108u},  // add x8, x8, #<vtable>
    {0x03a73618ULL, 0xb002fda8u, 0xd0029c88u},  // adrp x8, <device pointer page>
    {0x03a7361cULL, 0xf940d508u, 0xf9473108u},  // ldr x8, [x8, #<device pointer>]
    {0x03c567ecULL, 0xf001cc61u, 0xf00145a1u},  // adrp x1, <"!!! EngineWatchdog timeout!" page>
    {0x0458c6b4ULL, 0xf002bcb7u, 0x90044837u},  // adrp x23, <renderer page>
    {0x0458c6b8ULL, 0x9126a2f7u, 0x9107c2f7u},  // add x23, x23, #<renderer>
    {0x0458c88cULL, 0x9401e8f7u, 0x9401f107u},  // bl
    {0x047bf864ULL, 0x94005a64u, 0x94005a65u},  // bl
    {0x047d46dcULL, 0x9002aa49u, 0x90026989u},  // adrp x9, <texture settings page>
    {0x047d46e0ULL, 0x791b613fu, 0x790bf13fu},  // strh wzr, [x9, #<field>]
    {0x047d4750ULL, 0x9002aa4au, 0x9002698au},  // adrp x10, <texture settings page>
    {0x047d4754ULL, 0x791b6149u, 0x790bf149u},  // strh w9, [x10, #<field>]
    {0x047d73ecULL, 0x972bb6f4u, 0x97fcdc6cu},  // bl
    {0x047d7410ULL, 0x972bf073u, 0x9712bbd0u},  // bl
};

uint32_t read(uintptr_t base, uint64_t off) { return *reinterpret_cast<const uint32_t*>(base + off); }

}  // namespace

std::atomic<uintptr_t> g_detected_base{0};

Kind detect(uintptr_t image_base) {
    // Once per image: the patches rewrite words of both builds, so a later look could not tell them apart.
    if (g_detected_base.load(std::memory_order_acquire) == image_base) return kind();
    // Steam: the config variable base constructor (nothing patches it) where Steam has it, with Steam's own
    // vtable address in its first two words.
    static constexpr uint32_t kSteamCtor[7] = {0xd0016e68u, 0x91242108u, 0xa9000808u, 0xa901fc1fu,
                                               0xf9000801u, 0x3900a003u, 0xd65f03c0u};
    bool steam = true;
    for (size_t i = 0; steam && i < 7; ++i) steam = read(image_base, 0x04f20d94ULL + 4 * i) == kSteamCtor[i];
    const Kind k = steam ? Kind::Steam : Kind::Gog;
    g_kind.store(k, std::memory_order_relaxed);
    g_detected_base.store(image_base, std::memory_order_release);
    return k;
}

Kind kind() { return g_kind.load(std::memory_order_relaxed); }
const char* name() { return kind() == Kind::Steam ? "Steam" : "GOG"; }

uint64_t at(uint64_t gog_off) {
    if (kind() != Kind::Steam) return gog_off;
    for (const Site& s : kSteamSites) {
        if (s.gog == gog_off) return s.steam;
    }
    for (const Range& r : kSteamRanges) {
        if (gog_off >= r.lo && gog_off < r.hi) return static_cast<uint64_t>(static_cast<int64_t>(gog_off) + r.delta);
    }
    return gog_off;
}

uint32_t word(uint64_t gog_off, uint32_t gog_word) {
    if (kind() != Kind::Steam) return gog_word;
    for (const Word& w : kSteamWords) {
        if (w.gog == gog_off && w.gog_word == gog_word) return w.steam_word;
    }
    return gog_word;
}

}  // namespace cp2077::build

#pragma once

#include <cstddef>
#include <cstdint>

// The two releases of Cyberpunk 2077 2.5.0 for Mac the runtime knows: GOG's (the one every address in the runtime is
// written for) and Steam's. Steam's is the same code linked in another order: functions sit at other addresses, and
// instructions that address code or data relative to themselves (ADRP / ADD of a global, BL) encode other values.
// Every fixed address and expected instruction word in the runtime is written as the GOG build's and goes through
// here, so a patch checks and writes the right words on either build, and an unknown build keeps the GOG values (where
// the checks fail and nothing is patched).
namespace cp2077::build {

enum class Kind { Gog, Steam };

// Recognises the build from instruction words at its known addresses. Cheap; every entry point calls it.
Kind detect(uintptr_t image_base);
Kind kind();
const char* name();

// Image offset (vmaddr - 0x100000000) in the running build of what is at `gog_off` in the GOG build.
uint64_t at(uint64_t gog_off);
// The instruction word the running build has where the GOG build has `gog_word` at `gog_off`.
uint32_t word(uint64_t gog_off, uint32_t gog_word);

}  // namespace cp2077::build

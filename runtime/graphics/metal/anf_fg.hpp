#pragma once

#include <cstdint>
#include <string>

// Adreno Neural Fusion frame generation: Qualcomm's own temporal frame generator, loaded from libanf.so next to the
// runtime's libraries.
//
// Why this and not the upscaler: the device measurements showed the GPU upscaler losing ~7 fps against the renderer's
// own TAAU, while ANF's FG technique is accepted by this driver (CreateTechnique and DispatchTechnique both succeed on
// the POCO F8 Ultra). Frame generation does not compete with whatever upscaler runs - it inserts frames between the
// rendered ones - so it is the lever that raises the perceived frame rate and smooths the dips.
//
// The SR technique of the same SDK is refused by this driver ("Driver does not support SR technique"), so only FG is
// wired here. Everything optional: when libanf.so is missing or the technique is unavailable, the module logs one line
// and the game runs exactly as before.
namespace cyport::gfx::metal::anf_fg {

// Loads libanf.so, creates the ANF instance and queries the FG technique requirements. Call from the runner (the
// Vulkan device is not needed for this step).
void configure(bool enabled);
bool configured();  // the feature flag, the library and the ANF instance are in place
std::string status_text();

}  // namespace cyport::gfx::metal::anf_fg

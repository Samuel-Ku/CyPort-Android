#pragma once

#include "../vulkan/vk_context.hpp"  // VK_NO_PROTOTYPES: never <vulkan/vulkan.h> in this port

// INT8 dot-product check (shaders/dp4a_probe.comp): dispatches dotPacked4x8EXT on the driver the game runs on and
// compares the result with the CPU. VK_KHR_shader_integer_dot_product is what a quantized neural upscaler or a neural
// frame interpolator on Adreno would be built on, and the extension list alone does not prove the driver implements
// it - this does, on the device, in one dispatch.
namespace cyport::gfx::metal::dp4a {

// Returns true when the GPU result matches the CPU reference; logs the verdict either way.
bool run_check(VkDevice device, VkPhysicalDevice physical);

}  // namespace cyport::gfx::metal::dp4a

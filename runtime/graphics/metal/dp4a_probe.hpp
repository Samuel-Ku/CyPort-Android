#pragma once

#include "../vulkan/vk_context.hpp"  // VK_NO_PROTOTYPES: never <vulkan/vulkan.h> in this port

// Optional INT8 dot-product probe: compare GPU packed and scalar results with the CPU on identical inputs and
// measure the two GPU kernels separately from the host submission/readback.
namespace cyport::gfx::metal::dp4a {

// Returns true when both GPU paths match the CPU reference; logs GPU-only timings if supported.
bool run_check(vk::VkContext& ctx);

}  // namespace cyport::gfx::metal::dp4a

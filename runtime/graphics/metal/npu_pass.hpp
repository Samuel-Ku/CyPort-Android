#pragma once

#include "../vulkan/vk_context.hpp"  // VK_NO_PROTOTYPES: calls go through the port's dispatch pointers

#include <cstdint>

// The NPU composite pass: takes the residual map the Hexagon wrote and folds it into the output frame
// (shaders/npu_composite.comp). Its own pipeline, descriptor sets and samplers; the texture objects and the command
// buffer belong to the renderer.
//
// The pass is written so that it is correct before the residual path is live: with no ready slot it runs the same
// pipeline with has_residual = 0 and outputs the plain bilinear base frame. That is exactly the first frame after the
// upscaler is switched on, so the switch never shows a black frame, and it is also the fallback when the NPU is late.
namespace cyport::gfx::metal::npu_pass {

// Creates the pipeline for the output format. Safe to call repeatedly; recreates when the format changes.
bool ensure(VkDevice device, VkFormat color_format, VkFormat output_format);
void destroy();
bool ready();

// What the pass needs from the renderer for one frame.
struct Frame {
    VkImageView color_view = VK_NULL_HANDLE;  // the frame as rendered, sampled as the bilinear base
    VkImage color_image = VK_NULL_HANDLE;     // for the layout transition around the sampling
    uint32_t color_w = 0;
    uint32_t color_h = 0;
    VkImage output_image = VK_NULL_HANDLE;
    VkImageView output_view = VK_NULL_HANDLE;  // a storage view the compute shader can write
    uint32_t output_w = 0;
    uint32_t output_h = 0;
    VkImageView residual_view = VK_NULL_HANDLE;  // the ready slot's residual, or VK_NULL_HANDLE for the base frame
    VkImage residual_image = VK_NULL_HANDLE;
    float residual_scale = 1.0f;
};

// Records the composite into `cmd`. Returns false when the pass is not ready (the caller then keeps its own upscaler).
bool record(VkCommandBuffer cmd, const Frame& frame);

}  // namespace cyport::gfx::metal::npu_pass

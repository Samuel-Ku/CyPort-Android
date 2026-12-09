#pragma once

#include "../vulkan/vk_context.hpp"  // VK_NO_PROTOTYPES: calls go through the port's dispatch pointers

#include <cstdint>
#include <string>

// The GPU upscaler: the same compact CNN the Hexagon path runs, executed on the Adreno in half precision through
// Vulkan compute (shaders/gpu_upload.comp, npu_conv3x3.comp, gpu_store.comp).
//
// Why it exists: on the POCO F8 Ultra's firmware the cDSP refuses the app as a QNN client (the DSP process-domain
// policy), and this path has no such gate - it is the renderer's own GPU, in the renderer's own command buffer, with no
// DMA-BUF handoff, no SYNC_FD fence and no one-frame lag.
//
// Shape of one frame:
//
//   colour image  --gpu_upload-->  [W x H x 4] half buffer
//                                   |  one dispatch per layer, [W x H x 16] ping-pong buffers
//                                   v
//                    --gpu_store-->  residual image, the layout npu_pass already reads
//                                   (2W x 2H RGBA, zero residual 128/255)
//
// The last step deliberately writes the residual image the NPU path writes, so the composite pass is shared and the
// two paths differ only in who fills the residual.
namespace cyport::gfx::metal::gpu_upscale {

struct Config {
    std::string lib_dir;  // holds weights.bin (tools/npu_weights.py --export-fp16) and its .json
    bool enabled = false;
};

// Reads the weights and records whether the path is usable. Safe to call from the game thread before the device exists:
// the Vulkan objects are created later, by ensure().
void configure(const Config& cfg);
// The runner's variant: finds this library's directory the same way the NPU module does and looks for weights.bin there.
void configure_from_environment(bool enable);
bool configured();       // the feature flag and the weights are in place
// True when the renderer's current implementation choice is this path (the present thread uses it to set up early).
bool impl_wanted();
// The renderer reports its choice here when it switches implementations.
void set_wanted(bool wanted);
bool available();        // ensure() has created the pipelines
std::string status_text();

// What the renderer hands over for one frame. The residual image must be a colour attachment/storage image the
// composite pass can sample (VK_FORMAT_R16G16B16A16_SFLOAT, storage + sampled), 2W x 2H.
struct Frame {
    VkImageView color_view = VK_NULL_HANDLE;  // the frame as rendered
    VkImage color_image = VK_NULL_HANDLE;     // for the layout transition around the upload
    uint32_t color_w = 0;
    uint32_t color_h = 0;
    VkImage residual_image = VK_NULL_HANDLE;   // written by gpu_store, read by npu_pass
    VkImageView residual_view = VK_NULL_HANDLE;
    uint32_t residual_w = 0;  // 2 * color_w
    uint32_t residual_h = 0;  // 2 * color_h
    float residual_scale = 1.0f;
};

// Creates (or reuses) the pipelines, buffers and descriptor sets. The renderer calls it after the device is up and
// passes both handles: buffer allocation needs the physical device's memory types, and taking it here keeps the module
// free of a "find the physical device from a logical one" hack.
bool ensure(VkDevice device, VkPhysicalDevice physical);
void destroy();

// Records upload + the layer chain + store into `cmd`. Returns false when the path is not ready, and the caller then
// falls back to its own upscaler; it never leaves the frame in a broken state.
bool record(VkCommandBuffer cmd, const Frame& frame);

// Folds the residual into the frame at the drawable-sized output extent (shaders/gpu_composite.comp). Separate from
// record() because the output target is not part of the upscale request: MetalFX asks for a logical out size while the
// renderer's output image is the drawable.
struct Composite {
    VkImageView color_view = VK_NULL_HANDLE;
    uint32_t color_w = 0;
    uint32_t color_h = 0;
    VkImageView residual_view = VK_NULL_HANDLE;
    VkImage residual_image = VK_NULL_HANDLE;
    uint32_t residual_written_w = 0;  // 2 * colour width: the region written this frame
    uint32_t residual_written_h = 0;
    uint32_t residual_alloc_w = 0;    // the image's own size (it is kept across resolution changes)
    uint32_t residual_alloc_h = 0;
    VkImageView output_view = VK_NULL_HANDLE;  // a storage view of the renderer's output image
    VkImage output_image = VK_NULL_HANDLE;
    uint32_t output_w = 0;
    uint32_t output_h = 0;
    float residual_scale = 1.0f;
    bool has_residual = true;
};
bool composite(VkCommandBuffer cmd, VkDevice device, const Composite& frame);

}  // namespace cyport::gfx::metal::gpu_upscale

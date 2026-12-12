#pragma once

#include "../vulkan/vk_context.hpp"  // VK_NO_PROTOTYPES: calls go through the port's dispatch pointers

#include <cstdint>

// The NPU FSR4 upscaler, port side.
//
// One frame: the GPU feature pass builds the model's int8 input tensor (history gather, mu-law, chroma distance and
// the network's first convolution with quantization), the shell-domain daemon runs the HTP model, the GPU post pass
// decodes the result and blends it with the rectified history, RCAS sharpens. The shaders are the Vulkan ports of the
// reference implementation (runtime/graphics/metal/shaders/fsr4_*.comp); the tensor layouts are the ones
// libfsr4_model*.so declares (NHWC int8).
//
// The cross-engine tensors are host-visible storage buffers in a small ring. SELinux forbids the app a unix socket
// into the shell domain (threads/polling in the reference implementation use the same fallback), so the tensors are
// copied over loopback TCP to the daemon that owns the DSP. The caller records the feature pass into its own command
// buffer; a worker thread stamps, sends and marks slots ready, and the post pass of a later frame consumes them -
// one frame of added latency, no submit or wait on the caller's thread (the synchronous version deadlocked against
// the runtime's queue synchronisation on the device).
namespace cyport::gfx::metal::fsr4 {

// The two models that exist: 540p -> 1080p and 360p -> 720p (the network is fully convolutional, each is its own
// quantized build - see tools/npu_fsr4_test.sh).
enum class Arm { Arm1080p, Arm720p };

struct Init {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    Arm arm = Arm::Arm1080p;
};

// Creates the state, the compute pipelines and the two AHardwareBuffers. Returns false (with a logged reason) when
// the driver refuses something - AHB buffer import, the shaders, the descriptor limits.
bool init(const Init& cfg);
void shutdown();
bool ready();

// True when the initialised arm produces exactly this upscale (the seam only routes matching requests).
bool matches(uint32_t lr_w, uint32_t lr_h, uint32_t out_w, uint32_t out_h);

// Self-test for the device run: a synthetic LR frame through feature -> daemon -> post -> RCAS, with the outputs read
// back and summarised. This is what proves the whole chain before the MetalFX seam is touched.
bool run_selftest();

// One real frame. `lr_color` is a sampled image holding the low-resolution colour (the feature pass samples it as the
// reference pipeline's raw R11G11B10F LR frame); `motion` is a sampled image with the frame's velocity in RG/BA as
// fp16 pairs. The output is written to `out_image` (rgba8 storage image, output resolution).
struct Frame {
    VkImageView lr_color = VK_NULL_HANDLE;   // sampled, lr resolution
    VkImageView motion = VK_NULL_HANDLE;     // sampled, lr resolution, velocity as fp16 pairs
    // The seam's textures carry 2D-array views; the module makes cached plain 2D views of these images. The layouts
    // are the textures' home layouts (the seam's tex_home_layout): descriptors must name the layout the image rests
    // in, and this module never transitions the seam's textures.
    VkImage lr_color_image = VK_NULL_HANDLE;
    VkFormat lr_color_format = VK_FORMAT_UNDEFINED;
    VkImageLayout lr_color_layout = VK_IMAGE_LAYOUT_GENERAL;
    VkImage motion_image = VK_NULL_HANDLE;
    VkFormat motion_format = VK_FORMAT_UNDEFINED;
    VkImageLayout motion_layout = VK_IMAGE_LAYOUT_GENERAL;
    // Velocity scale in the feature shader's units: texture value * scale = UV displacement (the seam converts its
    // pixel-space motionVectorScale by dividing by the content size).
    float mv_scale_x = 0.0f, mv_scale_y = 0.0f;
    VkImage out_image = VK_NULL_HANDLE;      // the seam's output image (the module makes its own plain 2D view of it)
    VkFormat out_format = VK_FORMAT_UNDEFINED;  // the output image's format (selects the present pass variant)
    VkImageView out_view = VK_NULL_HANDLE;   // the seam's MetalFX output storage view (written by the present pass)
    float jitter_x = 0.0f, jitter_y = 0.0f;
    bool reset = false;
    float exposure = 1.0f;
    float sharpness = 0.35f;
};
bool run_frame(VkCommandBuffer cmd, const Frame& frame);

// Diagnostics from the last frame (the in-game panel reads them).
struct Stats {
    uint64_t frames = 0;      // NPU round trips completed by the worker
    uint64_t presented = 0;   // frames whose post pass was recorded from a ready slot
    uint64_t held_presented = 0;  // of those, re-presentations of the held result (no new NPU result that frame)
    uint64_t regressions = 0;     // post source generations that did not increase (out-of-order presentation)
    double last_npu_us = 0.0;
    double avg_npu_us = 0.0;
    uint32_t bridge_failures = 0;
};
Stats stats();

}  // namespace cyport::gfx::metal::fsr4

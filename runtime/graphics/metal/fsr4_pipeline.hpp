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
    bool rcas_direct = false;  // RCAS writes the seam output image directly (skips the present copy pass)
    bool compact = false;      // daemon replies with channels 0-3 only (013): half the output transfer
    bool gather = false;       // history gather on (025 device MV test): feature reset=0, full post+reply
    float gather_scale = 1.0f; // MV displacement multiplier on top of history age (sign/units diagnosis)
    bool gpu_timing = false;   // 007: per-pass GPU timestamps in run_frame (off unless profiled)
    bool file_transport = false;  // file-mediated doorbell transport (034): slots as shared-storage files
                                  // instead of the TCP bridge; daemon must run --file-serve
    bool rpj = false;             // MV-ring reprojection feeds the feature gather (037); requires gather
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
    // Applicability proof, not a view the module uses: the seam passes its storage_view only when the output has
    // storage usage, and run_frame rejects a null here - that is what keeps the present pass's imageStore off
    // non-storage outputs (the blit-dst-only case falls back to the seam's own upscaler). The present pass writes
    // through its OWN cached 2D view of out_image; do not "clean up" this field without keeping the null check.
    VkImageView out_view = VK_NULL_HANDLE;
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
    // Worker-side wall clock (021): the round trip the worker sees (dequeue -> tensor back), and the part of it
    // spent waiting for the GPU to stamp the input tensor. Distinct from npu_us, which the daemon measures.
    double last_rtt_us = 0.0;
    double avg_rtt_us = 0.0;
    double max_rtt_us = 0.0;
    double avg_stamp_wait_us = 0.0;
    double max_stamp_wait_us = 0.0;
    // Liveness of the asynchronous pipeline (012-lite): how long the oldest presented source had been in flight,
    // and how many consecutive frames re-presented the held result. Render-thread values, published under the
    // stats lock. Recorded posts, not display presents - SurfaceFlinger stays the ground truth for pacing.
    double max_source_age_ms = 0.0;
    uint64_t held_streak = 0;         // current consecutive held re-presentations
    uint64_t max_held_streak = 0;
    // Slots quarantined because their stamp never fired (020). Terminal events: four of them leave the ring dead
    // for the rest of the process, so every one of these counts - the <=4 log warnings do not.
    uint32_t stamp_timeouts = 0;
    // Frames the seam handed over without a motion texture (025): run_frame falls back for the whole frame
    // (silently, apart from the first few skip warnings), which can look exactly like an NPU problem in the
    // window numbers unless the missing input is counted separately.
    uint64_t missing_motion = 0;
};
Stats stats();

// The seam changed the active upscaler implementation (016 Problem B): results completed before the switch
// must never be presented after returning to FSR4. Bumps the epoch, drops the held slot; stale Ready slots are
// freed at claim time. Render thread only (called from the seam's history-restart point); safe before init.
void note_impl_switch();

// One diagnostics window (015): counts are deltas since the previous take, averages/peaks cover only this
// window. Cumulative Stats alone cannot express the matrix thresholds (a scene-entry spike would poison every
// later window's max), so the periodic log takes these instead and the take resets the window accumulators.
struct WindowStats {
    uint64_t frames = 0;            // worker round trips completed in the window
    uint64_t presented = 0;         // post passes recorded in the window
    uint64_t held_presented = 0;
    uint64_t regressions = 0;
    uint32_t stamp_timeouts = 0;
    uint32_t bridge_failures = 0;
    uint64_t missing_motion = 0;
    double avg_rtt_us = 0.0;
    double max_rtt_us = 0.0;
    double avg_stamp_wait_us = 0.0;
    double max_stamp_wait_us = 0.0;
    double avg_npu_us = 0.0;
    double max_source_age_ms = 0.0;
    uint64_t max_held_streak = 0;
};
WindowStats take_window_stats();

// The pacer's frame period (present pacing, 0 when unset): the worker scales its stamp deadline with it instead
// of a fixed wall-clock guess, because at scene entry a legitimately executing frame can outlast any fixed bound
// (020). Cheap, atomic, called from the present path.
void note_frame_period_ns(int64_t period_ns);

// The seam retires images (deferred release, after the GPU is done with them): drop this module's cached plain-2D
// views of that image so a reused VkImage handle can never resolve to a stale view (011). Thread-safe against the
// render thread's lookups.
void evict_views(VkImage image);

}  // namespace cyport::gfx::metal::fsr4

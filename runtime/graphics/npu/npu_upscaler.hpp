#pragma once

#include "../vulkan/vk_context.hpp"  // VK_NO_PROTOTYPES: calls go through the port's dispatch pointers

#include <cstdint>
#include <optional>
#include <string>

// NPU upscaler: the HTP side of the upscale pipeline, a sibling of the frame-generation host.
//
// The graph is an Anime4K-class compact CNN built as a QAIRT model library (weights inside), running on the Hexagon
// through libQnnHtp.so. Nothing here links against QAIRT: everything is opened with dlopen and a missing library or
// model means "the upscaler is unavailable in this run", with the reason in the log, never a game that fails to start.
//
// The frame handoff is zero-copy in both directions: each slot owns two AHardwareBuffers (input frame, residual map)
// imported into Vulkan through vk::AhbImage and registered with the HTP backend as DMA-BUF memory handles. The GPU
// renders into the input image, the NPU reads it and writes the residual, and the composite pass samples the residual.
//
// Threading: the render thread owns the slots and the Vulkan objects; a worker thread of this module waits for the
// exported sync fence, runs the graph and marks the slot ready. The two never touch the same slot at the same time -
// the slot state is the handshake.
namespace cyport::gfx::npu {

// Which process domain the DSP should run in. The QAIRT SDK ships only an unsigned skel, so "signed" can only work
// against a signed skel (from the vendor's SDK); "system" leaves ADSP_LIBRARY_PATH alone and lets the driver find the
// device's own skel. The trial script runs all three in one go and the log says which one worked.
enum class PdMode : int {
    Unsigned = 0,  // app directory skel, unsigned process domain (the SDK default)
    Signed = 1,    // signed process domain
    System = 2,    // no ADSP_LIBRARY_PATH of our own: the driver's default paths
};

struct Config {
    std::string lib_dir;     // the app's native library directory: libQnnHtp.so, the HTP skel/stub, libqnn_anime.so
    std::string model_name;  // model library file name inside lib_dir; empty = the upscaler is unavailable this run
    bool enabled = false;    // the feature flag; off means the present path never calls in
    PdMode pd = PdMode::Unsigned;
};

// Before the first frame (the runner). Opens the libraries and builds the context; failure is logged, not fatal.
void configure(const Config& cfg);
// The runner's variant: reads CYPORT_NPU_UPSCALE (0/1) and derives the library directory from this module's location.
// `enable` forces it on for a run where the launcher has no switch yet (the cyport_upscaler marker).
void configure_from_environment(bool enable = false);
// The runner's variant with an explicit process domain (the NPU trial runs the three of them through the marker).
void configure_with_pd(bool enable, int pd_mode);
void shutdown();

// Independent startup-only sidecar: runs the fixed-size graph without presenting its output.
inline constexpr uint32_t kShadowWidth = 640, kShadowHeight = 360;
void configure_shadow(bool enabled, int pd);
bool shadow_ready();  // graph is usable, not necessarily idle
// Takes tightly packed B10G11R11 input until release(slot) runs on the worker; false leaves it with the caller.
// The callback must not throw, and neither it nor the input may depend on a swapchain/device lifetime.
bool submit_shadow(const void* packed_rgb, void (*release)(int), int slot);

bool armed();
bool wanted();
const char* engine_name();
std::string status_text();

// State of one slot, visible to the render thread and the worker.
enum class SlotState : int {
    Free = 0,           // the render thread may render into it
    InFlight = 1,       // the NPU worker owns it (waiting for the fence or executing)
    Ready = 2,          // the residual is written and may be sampled by the composite pass
};

struct RingConfig {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t width = 0;   // input frame (the game's render resolution)
    uint32_t height = 0;
    // AHardwareBuffer usage for both buffers; the CPU bits are required for HTP registration.
    uint64_t usage = 0;
};

// Creates (or recreates, on a resolution change) the two-slot ring: input and residual buffers imported into Vulkan and
// registered with the NPU. Render thread only, and only while no slot is in use. destroy_ring() releases everything in
// the order the device requires (NPU handles, then Vulkan, then the AHardwareBuffers).
bool create_ring(const RingConfig& cfg);
void destroy_ring();

// The slot to render this frame into, or -1 when both are still owned by the NPU. Backpressure: the caller then skips
// the NPU for this frame (base frame only) instead of blocking the GPU.
int acquire_slot();
// Hands a slot to the NPU worker after the submit that signals its fence. `sync_fd` is an exported SYNC_FD from that
// submit and is owned by the worker from here on (it closes it). Vulkan's successful export of -1 means the
// GPU has already finished, not that an export failed.
void submit_slot(int slot, int sync_fd);
// The slot whose residual is ready to be sampled (the previous frame's), or -1 when there is none. The composite pass
// must call release_slot() after consuming it.
int ready_slot();
void release_slot(int slot);

// The fence that tells the NPU worker when the GPU finished writing this frame's input image. Created lazily with the
// ring's device as an exportable SYNC_FD semaphore; the renderer signals it in its own submit and then calls
// take_fence_fd(), which exports the fd and leaves the semaphore unsignaled (Vulkan transfers ownership).
VkSemaphore export_semaphore();
// Exports a SYNC_FD. An empty result is failure; a successful -1 means already signalled.
std::optional<int> take_fence_fd();
// No proof of completion: quarantine the slot rather than racing GPU writes or handing it to HTP.
void abandon_slot(int slot);

// The images of a slot, for the render and composite passes (VK_NULL_HANDLE when out of range or not created).
VkImage slot_input_image(int slot);
VkImageView slot_residual_view(int slot);
bool slot_valid(int slot);

}  // namespace cyport::gfx::npu

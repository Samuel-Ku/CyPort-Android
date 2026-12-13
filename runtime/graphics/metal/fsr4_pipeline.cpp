#include "fsr4_pipeline.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <sys/stat.h>
#if defined(__has_include) && __has_include("QnnInterface.h")
#include <dlfcn.h>
#include "QnnBackend.h"
#include "QnnCommon.h"
#include "QnnContext.h"
#include "QnnDevice.h"
#include "QnnGraph.h"
#include "QnnHtpDevice.h"
#include "QnnInterface.h"
#include "QnnTypes.h"
#define CYP_QNN_PROBE_HEADERS 1
#endif
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <sched.h>
#include <thread>
#include <vector>

#include "../../core/logger.hpp"

namespace cyport::gfx::metal::fsr4 {
namespace {

const uint32_t kFsr4FeaturesSpv[] = {
#include "shaders/fsr4_features_tex.spv.inc"
};
const uint32_t kFsr4MvCopySpv[] = {
#include "shaders/fsr4_mvcopy.spv.inc"
};
const uint32_t kFsr4ReprojectSpv[] = {
#include "shaders/fsr4_reproject.spv.inc"
};
const uint32_t kFsr4PostSpv[] = {
#include "shaders/fsr4_post.spv.inc"
};
const uint32_t kFsr4RcasSpv[] = {
#include "shaders/fsr4_rcas.spv.inc"
};
const uint32_t kFsr4PresentSpv[] = {
#include "shaders/fsr4_present.spv.inc"
};
const uint32_t kFsr4Present16Spv[] = {
#include "shaders/fsr4_present16.spv.inc"
};
const uint32_t kFsr4PostLiteSpv[] = {
#include "shaders/fsr4_post_lite.spv.inc"
};
const uint32_t kFsr4PostCompactSpv[] = {
#include "shaders/fsr4_post_compact.spv.inc"
};
const uint32_t kFsr4RcasDirectSpv[] = {
#include "shaders/fsr4_rcas_direct.spv.inc"
};
const uint32_t kFsr4RcasDirect16Spv[] = {
#include "shaders/fsr4_rcas_direct16.spv.inc"
};
const uint32_t kFsr4StampSpv[] = {
#include "shaders/fsr4_stamp.spv.inc"
};
const uint32_t kFsr4MvStatsSpv[] = {
#include "shaders/fsr4_mvstats.spv.inc"
};


constexpr const char* kTag = "FSR4";
constexpr uint16_t kBridgePort = 47555;  // the daemon's loopback TCP port (--tcp 47555)
const uint32_t kMagic = 0x4E505502;
constexpr uint32_t kMagicCompact = 0x4E505503;  // compact reply (013): output carries channels 0-3 only
constexpr uint32_t kMaxFds = 2;

// ---- shader interfaces -----------------------------------------------------------------------------------------

struct ArmDims {
    uint32_t lr_w, lr_h, out_w, out_h;
};
constexpr ArmDims kDims[2] = {{960, 540, 1920, 1080}, {640, 360, 1280, 720}};

struct FeaturePush {
    float jitter_x, jitter_y;
    float reset;
    float expo;
    float bftau;
    float mv_scale_x, mv_scale_y;
    uint32_t in_w, in_h, lr_w, lr_h;
};
static_assert(sizeof(FeaturePush) == 44, "must match fsr4_features_tex.comp's push block");

struct PostPush {
    float exposure, jitter_x, jitter_y, blend_floor;
    uint32_t os_w, os_h, lr_w, lr_h;
    float rcas;
    float bftau;
    float pad0, pad1;
};
static_assert(sizeof(PostPush) == 48, "must match fsr4_post.comp's push block");

struct RcasPush {
    float expo, sharp, out16;
    uint32_t out_w, out_h;
};
static_assert(sizeof(RcasPush) == 20, "must match fsr4_rcas.comp's push block");

struct Request {
    uint32_t magic;
    uint32_t frame_id;
    uint32_t width;
    uint32_t height;
};
struct Reply {
    uint32_t magic;
    uint32_t frame_id;
    uint64_t latency_us;
    int32_t status;
};

// ---- Vulkan objects ---------------------------------------------------------------------------------------------

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* mapped = nullptr;
};

struct Pipeline {
    VkShaderModule shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
};

struct State {
    std::mutex lock;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    ArmDims dims{};
    bool is_ready = false;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;


    // State across frames (all host-visible: small buffers on a UMA device, and the self-test reads them).
    Buffer weights;  // 264 words: pass-0 conv + bias
    VkImage lr_color = VK_NULL_HANDLE;      // synthetic LR colour for the self-test (the seam provides the real one)
    VkDeviceMemory lr_color_mem = VK_NULL_HANDLE;
    VkImageView lr_color_view = VK_NULL_HANDLE;
    VkImage motion = VK_NULL_HANDLE;        // synthetic zero motion for the self-test
    VkDeviceMemory motion_mem = VK_NULL_HANDLE;
    VkImageView motion_view = VK_NULL_HANDLE;
    Buffer hist;     // mu-law history, 2 words/texel
    Buffer disto;    // compact chroma distance, 1 word/texel
    Buffer outf;     // final colour fp16 RGBA, 2 words/texel
    Buffer out8;     // RGBA8 mirror, 1 word/texel
    VkImage rec_image = VK_NULL_HANDLE;
    VkDeviceMemory rec_memory = VK_NULL_HANDLE;
    VkImageView rec_view = VK_NULL_HANDLE;

    // The cross-engine tensors, in a ring: host-visible, written by the feature pass, copied to the daemon by the
    // worker and read by the post pass of a later frame. Slot 0 doubles as the self-test's buffers.
    static constexpr int kSlots = 4;
    enum class SlotState : int { Free = 0, InFlight = 1, Ready = 2, Dead = 3, InUse = 4, Held = 5 };
    struct Slot {
        Buffer in;   // int8 NHWC lr_w x lr_h x 16
        Buffer out;  // int8 NHWC out_w x out_h x 8
        // Keep feature outputs and reconstruction metadata with the delayed tensor.
        Buffer rpj;   // rectified history, 2 words/texel
        Buffer mulr;  // mu-law'd LR, 2 words/texel
        Buffer post_params;
        VkDescriptorSet feature_set = VK_NULL_HANDLE;
        VkDescriptorSet post_set = VK_NULL_HANDLE;
        VkDescriptorSet post_lite_set = VK_NULL_HANDLE;
        VkDescriptorSet post_compact_set = VK_NULL_HANDLE;
        std::atomic<int> state{static_cast<int>(SlotState::Free)};
        uint32_t counter = 0;  // stamp value of the last job recorded into this slot (render thread only)
        uint64_t source_seq = 0;  // global source-frame sequence of this slot's feature (render thread only)
        uint32_t epoch = 0;       // impl epoch at feature record (016B: stale results are never presented)
        int64_t source_time_ns = 0;  // steady-clock capture of the feature record (render thread only, 012-lite)
        // rpj reprojection (037): per-slot history snapshot taken at feature time + rectified output.
        Buffer hist_snap;
        Buffer rect;
        VkDescriptorSet reproject_set = VK_NULL_HANDLE;
        // File transport (034): mmap of the shared slot file; header page [seq@0 done@4 status@8], then in/out tensors.
        char* file_base = nullptr;
        uint8_t* file_in = nullptr;
        uint8_t* file_out = nullptr;
        size_t file_bytes = 0;
        int file_fd = -1;
    };
    Slot slots[kSlots];
    Buffer stamp_buf;  // one word per slot: the feature pass's completion stamp, polled by the worker
    // MV dump diagnostics (048 candidate 2): staging for a whole-texture motion copy every 120th gather
    // frame; stats are read back on a later run_frame (one dump of lag is fine for one-off diagnostics).
    Buffer mv_dump_buf;  // MV stats counters (8 ints), written by the mvstats pass under gather
    VkDescriptorSet mvstats_set = VK_NULL_HANDLE;
    bool mv_stats_valid = false;  // a stats dispatch has completed into mv_dump_buf at least once
    uint64_t mv_dump_tick = 0;    // gather frames since the last summary log
    // The slot whose result is re-presented on frames with no newly ready result. Alternating between this
    // pipeline's output and the seam's fallback upscaler strobed badly on the device, so once primed the pipeline
    // presents its own last result every frame and the seam fallback is used only for the first frames.
    int held_idx = -1;  // render thread only
    uint64_t next_source_seq = 0;   // render thread only
    uint64_t hist_source_seq = 0;   // source seq whose post last wrote g.hist (render thread only)
    uint64_t last_posted_seq = 0;   // newest source generation actually presented (render thread only)
    uint32_t epoch = 1;             // bumped on every seam impl switch (016B); render thread only
    // Present descriptor sets rotate (8 per format variant): updating a set another frame's command buffer may
    // still be using is forbidden, and the rotation depth is the slack against the in_flight escape (a commit that
    // times out its wait can run several frames ahead; 8 keeps a set's rewrite far past any measured queue depth).
    static constexpr int kPresentSets = 8;
    VkDescriptorSet present_sets[2][kPresentSets] = {};
    uint32_t present_seq = 0;  // render thread only
    VkDescriptorSet rcas_direct_sets[2][kPresentSets] = {};  // [format variant][ring], like present_sets
    uint32_t rcas_direct_seq = 0;  // render thread only

    Pipeline feature, post, post_lite, post_compact, rcas, rcas_direct, rcas_direct16, present, present16, stamp,
        mvstats, mvcopy, reproject;
    bool direct_rcas = false;  // from Init: RCAS writes the output image directly, skipping present
    bool compact = false;      // from Init: daemon replies with channels 0-3 only (013)
    bool gather = false;       // from Init: history gather enabled (025 device MV test); implies full reply+post
    bool file_transport = false;  // from Init: shared-file doorbell transport instead of the TCP bridge (034)
    bool rpj = false;             // from Init: MV-ring reprojection feeds the feature gather (037); needs gather
    Buffer mv_ring;               // 8 ring slots of packed velocities (037), one buffer with word stride
    VkDescriptorSet mvcopy_set = VK_NULL_HANDLE;
    float gather_scale = 1.0f; // from Init: MV displacement multiplier on top of history age

    // The bridge worker: waits for stamped slots, polls the stamp word, does the TCP round trip, marks slots ready.
    struct Job {
        int slot = -1;
        uint32_t counter = 0;
        bool recovery_trial = false;  // slot was Dead (quarantined); stamp success re-admits it
    };
    std::mutex jobs_mtx;
    std::condition_variable jobs_cv;
    std::deque<Job> jobs;
    std::atomic<bool> worker_stop{false};
    std::thread worker_thread;
    std::mutex bridge_mtx;  // serialises the socket between the worker and the self-test

    // Scratch submission for the feature pass (the bridge needs the tensor on the host before the game's command
    // buffer is submitted, so the feature pass runs on its own queue submission and is waited on).
    VkCommandPool scratch_pool = VK_NULL_HANDLE;
    VkCommandBuffer scratch_cmd = VK_NULL_HANDLE;
    VkFence scratch_fence = VK_NULL_HANDLE;
    // The seam's textures expose 2D-array views; the feature pass samples a plain 2D view, cached per image.
    // Guarded by view2d_mtx (insert/evict; the render thread's lookup is one lock per texture per frame).
    std::mutex view2d_mtx;
    std::unordered_map<VkImage, VkImageView> view2d_cache;

    // Bridge.
    int sock = -1;
    uint32_t frame_id = 0;
    Stats st{};
    int64_t npu_us_sum = 0;
    // Worker-side wall-clock sums for Stats::avg_rtt_us / avg_stamp_wait_us (021), under jobs_mtx with st.
    int64_t rtt_sum_us = 0;
    int64_t stamp_wait_sum_us = 0;
    uint64_t rtt_n = 0;
    // Per-window accumulators for take_window_stats() (015): sums/peaks reset on each take, win_prev anchors
    // the count deltas. All updated under jobs_mtx alongside the cumulative Stats.
    Stats win_prev{};
    int64_t win_rtt_sum_us = 0, win_stamp_sum_us = 0, win_npu_sum_us = 0;
    uint64_t win_rtt_n = 0;
    double win_max_rtt_us = 0.0, win_max_stamp_us = 0.0, win_max_age_ms = 0.0;
    uint64_t win_max_held_streak = 0;
    // The pacer's present period (020): the stamp deadline scales with it so a legitimately slow frame at scene
    // entry does not quarantine its slot. 0 until the first present.
    std::atomic<int64_t> frame_period_ns{0};

    // 007 GPU stage timestamps (opt-in): ring of query slots recorded into the game's CB, read back
    // non-blocking on the render thread once available. Boundaries: start, after feature+stamp, after post,
    // after RCAS, after present/direct. A slot is reused only after its results were collected or dropped.
    static constexpr uint32_t kTsSlots = 32;
    static constexpr uint32_t kTsPerFrame = 5;
    bool timing_enabled = false;
    VkQueryPool ts_pool = VK_NULL_HANDLE;
    double ts_period_ns = 0.0;
    struct TsSlot {
        bool valid = false;
        uint32_t tries = 0;
        uint64_t armed = 0;  // arm sequence number (stale-availability guard in collect_ts)
    };
    TsSlot ts_ring[kTsSlots]{};
    uint32_t ts_next = 0;
    uint64_t ts_arm_count = 0;
    double ts_sum_us[4] = {};
    uint64_t ts_count = 0;
};

State g;
using Slot = State::Slot;

// ---- helpers ----------------------------------------------------------------------------------------------------

uint32_t find_memory_type(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return UINT32_MAX;
}

void destroy_buffer(Buffer& b) {
    if (b.mapped) {
        vkUnmapMemory(g.device, b.memory);
        b.mapped = nullptr;
    }
    if (b.buffer != VK_NULL_HANDLE) vkDestroyBuffer(g.device, b.buffer, nullptr);
    if (b.memory != VK_NULL_HANDLE) vkFreeMemory(g.device, b.memory, nullptr);
    b = Buffer{};
}

bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer& out) {
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g.device, &ci, nullptr, &out.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(g.device, out.buffer, &req);
    const uint32_t type = find_memory_type(g.physical, req.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(g.device, &ai, nullptr, &out.memory) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(g.device, out.buffer, out.memory, 0) != VK_SUCCESS) return false;
    if (vkMapMemory(g.device, out.memory, 0, size, 0, &out.mapped) != VK_SUCCESS) return false;
    out.size = size;
    return true;
}

// Defined further down (submission helpers); declared here because the upload path uses them.
bool submit_and_wait(VkCommandBuffer cmd);
bool begin_cmd(VkCommandPool pool, VkCommandBuffer* out);

bool make_upload_image(uint32_t w, uint32_t h, VkFormat format, const void* pixels, VkImage& image,
                       VkDeviceMemory& memory, VkImageView& view) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g.device, &ci, nullptr, &image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g.device, image, &req);
    const uint32_t type = find_memory_type(g.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(g.device, &ai, nullptr, &memory) != VK_SUCCESS) return false;
    if (vkBindImageMemory(g.device, image, memory, 0) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(g.device, &vi, nullptr, &view) != VK_SUCCESS) return false;

    // Upload through a host-visible staging buffer.
    Buffer staging;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;
    if (!make_buffer(bytes, 0, staging)) return false;
    std::memcpy(staging.mapped, pixels, static_cast<size_t>(bytes));
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = g.queue_family;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkCreateCommandPool(g.device, &pci, nullptr, &pool) != VK_SUCCESS || !begin_cmd(pool, &cmd)) return false;
    VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = image;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_dst);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, staging.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    VkImageMemoryBarrier to_read = to_dst;
    to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_read);
    const bool ok = submit_and_wait(cmd);
    vkFreeCommandBuffers(g.device, pool, 1, &cmd);
    vkDestroyCommandPool(g.device, pool, nullptr);
    if (staging.mapped) vkUnmapMemory(g.device, staging.memory);
    if (staging.buffer) vkDestroyBuffer(g.device, staging.buffer, nullptr);
    if (staging.memory) vkFreeMemory(g.device, staging.memory, nullptr);
    return ok;
}

bool make_storage_image(uint32_t w, uint32_t h, VkImage& image, VkDeviceMemory& memory, VkImageView& view) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g.device, &ci, nullptr, &image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g.device, image, &req);
    const uint32_t type = find_memory_type(g.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(g.device, &ai, nullptr, &memory) != VK_SUCCESS) return false;
    if (vkBindImageMemory(g.device, image, memory, 0) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vkCreateImageView(g.device, &vi, nullptr, &view) == VK_SUCCESS;
}

// A plain 2D view of layer 0 of an image (the seam's textures only carry 2D-array views). Cached per image; the
// cache mutex guards insert/evict so a retired-and-reused VkImage handle can never resolve to a stale view (011).
VkImageView view_2d(VkImage image, VkFormat format) {
    // The lock spans create+insert, not just the map ops: releasing it between lookup and insert would let a
    // concurrent evict_views() (011) pass before the insert and resurrect a view for an already-retired image.
    // Cache misses are per-texture (first use), so driver-call latency under the lock is not a frame-path cost.
    std::lock_guard<std::mutex> lk(g.view2d_mtx);
    const auto it = g.view2d_cache.find(image);
    if (it != g.view2d_cache.end()) return it->second;
    VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ci.image = image;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ci.format = format;
    ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(g.device, &ci, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    g.view2d_cache[image] = view;
    return view;
}

// ---- pipelines --------------------------------------------------------------------------------------------------

bool create_pipeline(const uint32_t* spv, size_t spv_bytes, const std::vector<VkDescriptorType>& types,
                     uint32_t push_size, Pipeline& out) {
    VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = spv_bytes;
    sm.pCode = spv;
    if (vkCreateShaderModule(g.device, &sm, nullptr, &out.shader) != VK_SUCCESS) return false;

    std::vector<VkDescriptorSetLayoutBinding> bindings(types.size());
    for (size_t i = 0; i < types.size(); ++i) {
        bindings[i].binding = static_cast<uint32_t>(i);
        bindings[i].descriptorType = types[i];
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = static_cast<uint32_t>(bindings.size());
    dsl.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(g.device, &dsl, nullptr, &out.set_layout) != VK_SUCCESS) return false;

    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &out.set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(g.device, &pl, nullptr, &out.layout) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cp.stage.module = out.shader;
    cp.stage.pName = "main";
    cp.layout = out.layout;
    return vkCreateComputePipelines(g.device, VK_NULL_HANDLE, 1, &cp, nullptr, &out.pipeline) == VK_SUCCESS;
}

void bind_storage(VkDescriptorSet set, uint32_t binding, const Buffer& b) {
    VkDescriptorBufferInfo info{b.buffer, 0, b.size};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &info;
    vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
}

// ---- the bridge -------------------------------------------------------------------------------------------------

bool bridge_connect() {
    if (g.sock >= 0) return true;
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        CYP_LOGW(kTag, "bridge: socket() failed errno=%d (%s)", errno, std::strerror(errno));
        return false;
    }
    // 25 MB per round trip crosses this socket: Nagle plus delayed ACK turned that into ~300 ms of stalls on the
    // device (measured), so disable Nagle and widen the buffers.
    const int one = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    const int buf = 4 * 1024 * 1024;
    ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    // Bound every wait: a daemon running the other arm (or a wedged one) must fail the slot, not park the worker.
    timeval io_timeout{};
    io_timeout.tv_sec = 2;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout));
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(kBridgePort));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        CYP_LOGW(kTag, "bridge: connect(127.0.0.1:%d) failed errno=%d (%s)", kBridgePort, errno,
                 std::strerror(errno));
        ::close(s);
        return false;
    }
    g.sock = s;
    return true;
}

bool send_all(int fd, const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < size) {
        const ssize_t n = ::send(fd, p + sent, size - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_all(int fd, void* data, size_t size) {
    auto* p = static_cast<uint8_t*>(data);
    size_t got = 0;
    while (got < size) {
        const ssize_t n = ::recv(fd, p + got, size - got, 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

// One frame: header, the input tensor, the daemon's reply, the output tensor. The buffers are host-visible, so the
// copies are memcpy over loopback (the port measures the cost; the reference implementation pays the same).
bool bridge_send(const void* input, VkDeviceSize input_size, void* output, VkDeviceSize output_size,
                 uint64_t* latency_us) {
    std::lock_guard<std::mutex> guard(g.bridge_mtx);
    if (!bridge_connect()) return false;
    Request req{g.compact ? kMagicCompact : kMagic, ++g.frame_id, g.dims.lr_w, g.dims.lr_h};
    if (!send_all(g.sock, &req, sizeof(req)) || !send_all(g.sock, input, static_cast<size_t>(input_size))) {
        CYP_LOGW(kTag, "bridge: send failed errno=%d (%s)", errno, std::strerror(errno));
        ::close(g.sock);
        g.sock = -1;
        return false;
    }
    Reply reply{};
    if (!recv_all(g.sock, &reply, sizeof(reply)) || reply.magic != req.magic || reply.status != 0 ||
        reply.frame_id != req.frame_id) {
        CYP_LOGW(kTag, "bridge: reply invalid (status %d, frame %u vs %u; status 12 = daemon arm mismatch)",
                 reply.status, reply.frame_id, req.frame_id);
        ::close(g.sock);
        g.sock = -1;
        return false;
    }
    if (!recv_all(g.sock, output, static_cast<size_t>(output_size))) {
        ::close(g.sock);
        g.sock = -1;
        return false;
    }
    if (latency_us) *latency_us = reply.latency_us;
    return true;
}

// ---- the bridge worker ----------------------------------------------------------------------------------------
// Owns the TCP round trip. A job is enqueued by run_frame right after the stamp dispatch is recorded; the worker
// polls the slot's stamp word (written by the GPU after the feature dispatch in the same command buffer), copies the
// tensor to the daemon and marks the slot ready for a later frame's post pass. Nothing here touches the graphics
// queue, and the render thread never waits.
void worker_run() {
    // Named for M2 "Thread scheduling" (019): an unnamed thread inherits its creator's comm and its core
    // placement / run time cannot be audited from the logs at all.
    ::pthread_setname_np(::pthread_self(), "cyp-fsr4-bridge");
    // Keep off the cores the game renders on: the reference daemon pins its socket/NPU threads to little cores for
    // the same reason (measured there as a large fence-wait win). One quiet core is plenty for a 25 MB copy loop.
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(0, &set);
        ::sched_setaffinity(0, sizeof(set), &set);
    }
    const auto* flags = g.stamp_buf.mapped ? static_cast<const volatile uint32_t*>(g.stamp_buf.mapped) : nullptr;
    while (!g.worker_stop.load(std::memory_order_relaxed)) {
        State::Job job;
        {
            std::unique_lock<std::mutex> lk(g.jobs_mtx);
            g.jobs_cv.wait(lk, [] { return g.worker_stop.load(std::memory_order_relaxed) || !g.jobs.empty(); });
            if (g.worker_stop.load(std::memory_order_relaxed)) break;
            job = g.jobs.front();
            g.jobs.pop_front();
        }
        // Wall clock for the RTT split (021): dequeue -> stamp is the GPU's latency to reach the stamp dispatch,
        // dequeue -> tensor back is the round trip the worker pays. Worker-side numbers; npu_us is the daemon's
        // own graphExecute timing and says nothing about either.
        const auto t_dequeue = std::chrono::steady_clock::now();
        Slot& slot = g.slots[job.slot];
        bool stamped = false;
        int64_t stamp_wait_us = 0;
        if (flags) {
            // The deadline scales with the pacer's frame period (020): a fixed 250 ms bound quarantines slots at
            // scene entry, where measured frames run 100-300 ms and the stamp legitimately lands late. Waiting
            // longer is always safe - the stamp IS the completion proof; the danger was the rush, not the wait.
            const int64_t period = g.frame_period_ns.load(std::memory_order_relaxed);
            // Diagnostic override (039): marker file cyport_fsr4_stamp_scale holds a float multiplier for the
            // deadline, re-read per job so a test can shrink it mid-session to force quarantines, then restore
            // 1.0 (or delete the file) and watch trial-job recovery. Absent file = the production deadline.
            float deadline_scale = 1.0f;
            if (FILE* df = std::fopen("/storage/emulated/0/Download/games/cyport_fsr4_stamp_scale", "r")) {
                float v = 1.0f;
                if (std::fscanf(df, "%f", &v) == 1 && v > 0.0f) {
                    deadline_scale = std::min(4.0f, std::max(0.01f, v));
                }
                std::fclose(df);
            }
            const auto base_span =
                std::chrono::milliseconds(250) + std::chrono::nanoseconds(3 * period);
            const auto deadline = t_dequeue + std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  base_span * static_cast<double>(deadline_scale));
            while (std::chrono::steady_clock::now() < deadline) {
                if (flags[job.slot] == job.counter) {
                    stamped = true;
                    break;
                }
                if (g.worker_stop.load(std::memory_order_relaxed)) break;
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
            stamp_wait_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                                                 t_dequeue)
                                .count();
        }
        if (g.worker_stop.load(std::memory_order_relaxed)) break;
        if (!stamped) {
            // Without completion proof the tensor may be half-written: quarantine the slot instead of sending it.
            slot.state.store(static_cast<int>(State::SlotState::Dead), std::memory_order_release);
            std::lock_guard<std::mutex> lk(g.jobs_mtx);
            ++g.st.bridge_failures;
            // Terminal events (020): four quarantined slots kill the ring for the rest of the process, so the
            // window stats count every one of them - the <=4 log warnings above do not.
            ++g.st.stamp_timeouts;
            static std::atomic<uint32_t> s_stamp_timeouts{0};
            if (s_stamp_timeouts.fetch_add(1, std::memory_order_relaxed) < 4) {
                CYP_LOGW(kTag, "bridge: slot %d never stamped (counter %u); slot quarantined", job.slot, job.counter);
            }
            continue;
        }
        {
            static std::atomic<uint32_t> s_stamps{0};
            if (s_stamps.fetch_add(1, std::memory_order_relaxed) < 3) {
                CYP_LOGI(kTag, "worker: slot %d stamped, sending to daemon", job.slot);
            }
        }
        uint64_t npu_us = 0;
        bool round_trip_ok = false;
        if (g.file_transport) {
            // File doorbell (034): stage the stamped tensor into the slot file, raise seq, poll done.
            // The daemon copies file->its buffers, executes, copies back and raises done=seq.
            const auto ft0 = std::chrono::steady_clock::now();
            std::memcpy(slot.file_in, slot.in.mapped, slot.in.size);
            auto* hdr = reinterpret_cast<volatile uint32_t*>(slot.file_base);
            hdr[0] = job.counter;
            __sync_synchronize();
            const auto deadline = ft0 + std::chrono::milliseconds(2000);
            while (std::chrono::steady_clock::now() < deadline) {
                if (hdr[1] == job.counter) {
                    round_trip_ok = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            if (round_trip_ok) {
                std::memcpy(slot.out.mapped, slot.file_out, slot.out.size);
                npu_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - ft0)
                        .count());
            }
        } else {
            round_trip_ok = bridge_send(slot.in.mapped, slot.in.size, slot.out.mapped, slot.out.size, &npu_us);
        }
        if (!round_trip_ok) {
            // The stamp proved the input tensor complete, so the slot is reusable: a failed round trip (daemon
            // down, arm mismatch) frees it instead of quarantining it, and the pipeline recovers on its own when
            // the daemon returns. Only a stamp timeout (tensor possibly half-written by the GPU) quarantines.
            slot.state.store(static_cast<int>(State::SlotState::Free), std::memory_order_release);
            std::lock_guard<std::mutex> lk(g.jobs_mtx);
            ++g.st.bridge_failures;
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(g.jobs_mtx);
            g.st.last_npu_us = static_cast<double>(npu_us);
            ++g.st.frames;
            g.npu_us_sum += static_cast<int64_t>(npu_us);
            g.st.avg_npu_us = static_cast<double>(g.npu_us_sum) / static_cast<double>(g.st.frames);
            // RTT split (021): transport = rtt - npu_us; the ceiling for new sources per second is 1/rtt (the
            // worker is serial). Without these clocks that ceiling was unmeasurable in the live path.
            const int64_t rtt_us =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t_dequeue)
                    .count();
            g.st.last_rtt_us = static_cast<double>(rtt_us);
            g.rtt_sum_us += rtt_us;
            g.stamp_wait_sum_us += stamp_wait_us;
            ++g.rtt_n;
            g.st.avg_rtt_us = static_cast<double>(g.rtt_sum_us) / static_cast<double>(g.rtt_n);
            g.st.max_rtt_us = std::max(g.st.max_rtt_us, g.st.last_rtt_us);
            g.st.avg_stamp_wait_us = static_cast<double>(g.stamp_wait_sum_us) / static_cast<double>(g.rtt_n);
            g.st.max_stamp_wait_us = std::max(g.st.max_stamp_wait_us, static_cast<double>(stamp_wait_us));
            g.win_rtt_sum_us += rtt_us;
            g.win_stamp_sum_us += stamp_wait_us;
            g.win_npu_sum_us += static_cast<int64_t>(npu_us);
            ++g.win_rtt_n;
            g.win_max_rtt_us = std::max(g.win_max_rtt_us, g.st.last_rtt_us);
            g.win_max_stamp_us = std::max(g.win_max_stamp_us, static_cast<double>(stamp_wait_us));
        }
        // Post parameters are no longer host-published here: run_frame records them into the command buffer via
        // vkCmdUpdateBuffer when it claims the slot for the post pass (022), so no host write can race a
        // still-executing post dispatch on held re-presentations.
        slot.state.store(static_cast<int>(State::SlotState::Ready), std::memory_order_release);
        if (job.recovery_trial) {
            CYP_LOGI(kTag, "worker: slot %d recovered from quarantine (stamp landed, round trip ok)", job.slot);
        }
        {
            static std::atomic<uint32_t> s_dones{0};
            const uint32_t done = s_dones.fetch_add(1, std::memory_order_relaxed);
            if (done < 3 || (done % 300) == 0) {
                CYP_LOGI(kTag, "worker: slot %d ready (npu %.0f us, rtt %.0f us, round trip %llu)", job.slot,
                         static_cast<double>(npu_us), g.st.last_rtt_us, static_cast<unsigned long long>(done));
            }
        }
    }
}

void start_worker() {
    if (g.worker_thread.joinable()) return;
    CYP_LOGI(kTag, "bridge worker starting");
    g.worker_stop.store(false, std::memory_order_relaxed);
    g.worker_thread = std::thread(worker_run);
}

void enqueue_job(State::Job job) {
    {
        std::lock_guard<std::mutex> lk(g.jobs_mtx);
        g.jobs.push_back(job);
    }
    g.jobs_cv.notify_one();
}

// ---- submission -------------------------------------------------------------------------------------------------

bool submit_and_wait(VkCommandBuffer cmd) {
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(g.device, &fci, nullptr, &fence) != VK_SUCCESS) return false;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    bool ok = vkQueueSubmit(g.queue, 1, &si, fence) == VK_SUCCESS &&
              vkWaitForFences(g.device, 1, &fence, VK_TRUE, 5ull * 1000 * 1000 * 1000) == VK_SUCCESS;
    vkDestroyFence(g.device, fence, nullptr);
    return ok;
}

bool begin_cmd(VkCommandPool pool, VkCommandBuffer* out) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(g.device, &ai, out) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vkBeginCommandBuffer(*out, &bi) == VK_SUCCESS;
}

}  // namespace

// ---- public API -------------------------------------------------------------------------------------------------

bool init(const Init& cfg) {
    std::lock_guard<std::mutex> guard(g.lock);
    if (g.is_ready) return true;
    g.device = cfg.device;
    g.physical = cfg.physical;
    g.queue = cfg.queue;
    g.queue_family = cfg.queue_family;
    g.direct_rcas = cfg.rcas_direct;
    g.compact = cfg.compact && !cfg.gather;  // gather needs the recurrent channels: compact cannot coexist
    g.file_transport = cfg.file_transport && !g.compact;  // file slots carry the full output tensor (034)
    g.rpj = cfg.rpj && cfg.gather;  // reprojection only makes sense feeding an enabled gather (037)
    if (cfg.file_transport && !g.file_transport) {
        CYP_LOGW(kTag, "file transport requested but compact is on; falling back to the TCP bridge");
    }
    g.gather = cfg.gather;
    g.gather_scale = cfg.gather_scale;
    g.timing_enabled = cfg.gpu_timing;
    if (g.timing_enabled) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(g.physical, &props);
        g.ts_period_ns = props.limits.timestampPeriod;
        VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qci.queryCount = State::kTsSlots * State::kTsPerFrame;
        if (g.ts_period_ns <= 0.0 ||
            vkCreateQueryPool(g.device, &qci, nullptr, &g.ts_pool) != VK_SUCCESS) {
            CYP_LOGW(kTag, "gpu timing: query pool unavailable (period %.1f); timing disabled", g.ts_period_ns);
            g.timing_enabled = false;
            g.ts_pool = VK_NULL_HANDLE;
        } else {
            CYP_LOGI(kTag, "gpu timing: on (period %.1f ns/tick, %u ring slots)", g.ts_period_ns, State::kTsSlots);
        }
    }
    g.dims = kDims[cfg.arm == Arm::Arm720p ? 1 : 0];

    const uint32_t lr_w = g.dims.lr_w, lr_h = g.dims.lr_h, out_w = g.dims.out_w, out_h = g.dims.out_h;
    const VkDeviceSize f32 = 4;
    // Buffers. Vector sizes must match what the shaders index: 2 words per texel for RGBA fp16 pairs.
    const bool buffers_ok =
        make_buffer(264 * f32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.weights) &&
        make_buffer(f32 * lr_w * lr_h, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.disto) &&
        make_buffer(f32 * 2 * out_w * out_h, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.hist) &&
        make_buffer(f32 * 2 * out_w * out_h, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.outf) &&
        make_buffer(f32 * out_w * out_h, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.out8);
    if (!buffers_ok) {
        CYP_LOGW(kTag, "buffer allocation failed");
        return false;
    }
    // The model's pass-0 weights (tools/fsr4_gen_weights.py emits pass0_wb.raw, 264 words). They are AMD's weights, so
    // they are not in the repository: the runner drops the file next to the markers.
    {
        std::memset(g.weights.mapped, 0, g.weights.size);
        FILE* wf = std::fopen("/storage/emulated/0/Download/games/pass0_wb.raw", "rb");
        if (wf) {
            const size_t got = std::fread(g.weights.mapped, 1, static_cast<size_t>(g.weights.size), wf);
            std::fclose(wf);
            CYP_LOGI(kTag, "pass-0 weights: %zu of %llu bytes loaded", got,
                     static_cast<unsigned long long>(g.weights.size));
        } else {
            CYP_LOGW(kTag, "pass-0 weights missing (pass0_wb.raw): the feature pass writes zeros");
        }
    }
    std::memset(g.hist.mapped, 0, g.hist.size);
    std::memset(g.outf.mapped, 0, g.outf.size);
    std::memset(g.out8.mapped, 0, g.out8.size);
    std::memset(g.disto.mapped, 0, g.disto.size);

    // Synthetic seam inputs: a colour ramp and zero motion (the self-test path; run_frame() will take real views).
    std::vector<uint8_t> colour(static_cast<size_t>(lr_w) * lr_h * 4);
    for (uint32_t y = 0; y < lr_h; ++y) {
        for (uint32_t x = 0; x < lr_w; ++x) {
            uint8_t* p = &colour[(static_cast<size_t>(y) * lr_w + x) * 4];
            p[0] = static_cast<uint8_t>((x * 255) / (lr_w - 1));
            p[1] = static_cast<uint8_t>((y * 255) / (lr_h - 1));
            p[2] = static_cast<uint8_t>(((x / 16 + y / 16) & 1) ? 200 : 40);
            p[3] = 255;
        }
    }
    std::vector<uint8_t> zeros(static_cast<size_t>(lr_w) * lr_h * 4, 0);
    if (!make_upload_image(lr_w, lr_h, VK_FORMAT_R8G8B8A8_UNORM, colour.data(), g.lr_color, g.lr_color_mem,
                           g.lr_color_view) ||
        !make_upload_image(lr_w, lr_h, VK_FORMAT_R16G16_SFLOAT, zeros.data(), g.motion, g.motion_mem,
                           g.motion_view)) {
        CYP_LOGW(kTag, "synthetic input image creation failed");
        return false;
    }
    if (!make_storage_image(out_w, out_h, g.rec_image, g.rec_memory, g.rec_view)) {
        CYP_LOGW(kTag, "recurrent image creation failed");
        return false;
    }

    {
        bool slots_ok = make_buffer(sizeof(uint32_t) * State::kSlots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.stamp_buf);        for (int i = 0; slots_ok && i < State::kSlots; ++i) {
            slots_ok = make_buffer(static_cast<VkDeviceSize>(lr_w) * lr_h * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                   g.slots[i].in) &&
                       make_buffer(static_cast<VkDeviceSize>(out_w) * out_h * (g.compact ? 4 : 8),
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.slots[i].out) &&
                       make_buffer(f32 * 2 * lr_w * lr_h, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.slots[i].mulr) &&
                       make_buffer(f32 * 2 * out_w * out_h, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.slots[i].rpj) &&
                       make_buffer(sizeof(PostPush),
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   g.slots[i].post_params);
            if (slots_ok) {
                std::memset(g.slots[i].rpj.mapped, 0, g.slots[i].rpj.size);
                std::memset(g.slots[i].mulr.mapped, 0, g.slots[i].mulr.size);
            }
        }
        if (!slots_ok) {
            CYP_LOGW(kTag, "NPU tensor buffers could not be allocated");
            return false;
        }
        constexpr size_t kFileHeader = 4096;
        if (g.file_transport) {
            bool files_ok = true;
            for (int i = 0; files_ok && i < State::kSlots; ++i) {
                Slot& slot = g.slots[i];
                char path[128];
                std::snprintf(path, sizeof(path), "/storage/emulated/0/Download/games/zc_slot%d.bin", i);
                const size_t need = kFileHeader + slot.in.size + slot.out.size;
                const int fd = ::open(path, O_RDWR | O_CREAT, 0664);
                struct stat fst {};
                void* base = MAP_FAILED;
                if (fd >= 0 && ::fstat(fd, &fst) == 0) {
                    if (static_cast<size_t>(fst.st_size) != need && ::ftruncate(fd, static_cast<off_t>(need)) != 0) {
                        files_ok = false;
                    } else {
                        base = ::mmap(nullptr, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                        files_ok = base != MAP_FAILED;
                    }
                } else {
                    files_ok = false;
                }
                if (!files_ok) {
                    CYP_LOGW(kTag, "file transport: slot file %s setup failed errno=%d; falling back to TCP bridge",
                             path, errno);
                    if (fd >= 0) ::close(fd);
                    break;
                }
                slot.file_fd = fd;
                slot.file_base = static_cast<char*>(base);
                slot.file_bytes = need;
                slot.file_in = reinterpret_cast<uint8_t*>(base) + kFileHeader;
                slot.file_out = slot.file_in + slot.in.size;
            }
            if (!files_ok) {
                for (int i = 0; i < State::kSlots; ++i) {
                    Slot& slot = g.slots[i];
                    if (slot.file_base) ::munmap(slot.file_base, slot.file_bytes);
                    if (slot.file_fd >= 0) ::close(slot.file_fd);
                    slot.file_base = nullptr;
                    slot.file_in = slot.file_out = nullptr;
                    slot.file_fd = -1;
                    slot.file_bytes = 0;
                }
                g.file_transport = false;
            } else {
                CYP_LOGI(kTag, "file transport: %d slot files mmap'd (header 4096 + in %zu + out %zu bytes each)",
                         State::kSlots, g.slots[0].in.size, g.slots[0].out.size);
            }
        }
        std::memset(g.stamp_buf.mapped, 0, static_cast<size_t>(g.stamp_buf.size));
        // MV stats counters (048): 8 ints written by the mvstats pass.
        if (!make_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.mv_dump_buf)) {
            CYP_LOGW(kTag, "mv dump buffer could not be allocated");
            return false;
        }
        // rpj reprojection (037): MV ring (8 slots) + per-slot history snapshot/rectified buffers,
        // allocated only when the mode is on (they are tens of MB at 1080p).
        if (g.rpj) {
            bool rpj_ok = make_buffer(static_cast<VkDeviceSize>(8) * lr_w * lr_h * 4,
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.mv_ring);
            for (int i = 0; rpj_ok && i < State::kSlots; ++i) {
                rpj_ok = make_buffer(g.hist.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.slots[i].hist_snap) &&
                         make_buffer(g.hist.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, g.slots[i].rect);
            }
            if (!rpj_ok) {
                CYP_LOGW(kTag, "rpj buffers could not be allocated; falling back to the plain gather");
                g.rpj = false;
            } else {
                CYP_LOGI(kTag, "rpj reprojection armed (ring %zu bytes, hist_snap/rect %zu bytes per slot)",
                         static_cast<size_t>(g.mv_ring.size), static_cast<size_t>(g.hist.size));
            }
        }
    }

    const std::vector<VkDescriptorType> st = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    // Bindings 4 (u_motion) and 5 (u_color) are combined image samplers in the shader (verified against the
    // embedded SPIR-V): declaring them STORAGE_BUFFER here made every per-frame sampler write a type-mismatched
    // descriptor update - UB that Turnip happens to tolerate, but permanently poisoning any validation-layer run
    // of the module (023).
    std::vector<VkDescriptorType> feature_types = {st[0], st[0], st[0], st[0],
                                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, st[0],
                                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, st[0]};
    std::vector<VkDescriptorType> post_types = {st[0], st[0], st[0], st[0], st[0], st[0], st[0],
                                                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, st[0]};
    std::vector<VkDescriptorType> rcas_types = {st[0], st[0], st[0]};
    if (!create_pipeline(kFsr4FeaturesSpv, sizeof(kFsr4FeaturesSpv), feature_types, sizeof(FeaturePush),
                         g.feature) ||
        !create_pipeline(kFsr4PostSpv, sizeof(kFsr4PostSpv), post_types, sizeof(PostPush), g.post) ||
        !create_pipeline(kFsr4PostLiteSpv, sizeof(kFsr4PostLiteSpv), post_types, sizeof(PostPush), g.post_lite) ||
        !create_pipeline(kFsr4PostCompactSpv, sizeof(kFsr4PostCompactSpv), post_types, sizeof(PostPush),
                         g.post_compact) ||
        !create_pipeline(kFsr4RcasSpv, sizeof(kFsr4RcasSpv), rcas_types, sizeof(RcasPush), g.rcas) ||
        !create_pipeline(kFsr4RcasDirectSpv, sizeof(kFsr4RcasDirectSpv),
                         {st[0], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, st[0]}, sizeof(RcasPush), g.rcas_direct) ||
        !create_pipeline(kFsr4RcasDirect16Spv, sizeof(kFsr4RcasDirect16Spv),
                         {st[0], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, st[0]}, sizeof(RcasPush), g.rcas_direct16) ||
        !create_pipeline(kFsr4PresentSpv, sizeof(kFsr4PresentSpv),
                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, 8, g.present) ||
        !create_pipeline(kFsr4Present16Spv, sizeof(kFsr4Present16Spv),
                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, 8, g.present16) ||
        !create_pipeline(kFsr4StampSpv, sizeof(kFsr4StampSpv), {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, 8, g.stamp) ||
        !create_pipeline(kFsr4MvStatsSpv, sizeof(kFsr4MvStatsSpv),
                         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, 12,
                         g.mvstats) ||
        !create_pipeline(kFsr4MvCopySpv, sizeof(kFsr4MvCopySpv),
                         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, 12,
                         g.mvcopy) ||
        !create_pipeline(kFsr4ReprojectSpv, sizeof(kFsr4ReprojectSpv),
                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                          VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
                         36, g.reproject)) {
        CYP_LOGW(kTag, "pipeline creation failed");
        return false;
    }

    // Pool budget with kPresentSets=8 and three sampler bindings per feature set (023/017): feature sets take
    // 3 CIS each (12), present sets take 16 sets x (1 buffer + 1 image), post sets take 1 storage image each (4).
    // Plus post_lite sets (same bindings as post) and, when RCAS-direct output is enabled, its ring sets.
    VkDescriptorPoolSize sizes[4] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 189},
                                     {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 21},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 48},
                                     {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 66;
    pci.poolSizeCount = 4;
    pci.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(g.device, &pci, nullptr, &g.pool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g.pool;
    ai.descriptorSetCount = 1;
    for (int i = 0; i < State::kSlots; ++i) {
        ai.pSetLayouts = &g.feature.set_layout;
        if (vkAllocateDescriptorSets(g.device, &ai, &g.slots[i].feature_set) != VK_SUCCESS) return false;
        ai.pSetLayouts = &g.post.set_layout;
        if (vkAllocateDescriptorSets(g.device, &ai, &g.slots[i].post_set) != VK_SUCCESS) return false;
        ai.pSetLayouts = &g.post_lite.set_layout;
        if (vkAllocateDescriptorSets(g.device, &ai, &g.slots[i].post_lite_set) != VK_SUCCESS) return false;
        ai.pSetLayouts = &g.post_compact.set_layout;
        if (vkAllocateDescriptorSets(g.device, &ai, &g.slots[i].post_compact_set) != VK_SUCCESS) return false;
    }
    ai.pSetLayouts = &g.rcas.set_layout;
    if (vkAllocateDescriptorSets(g.device, &ai, &g.rcas.set) != VK_SUCCESS) return false;
    for (int v = 0; v < 2; ++v) {
        ai.pSetLayouts = &(v == 0 ? g.present.set_layout : g.present16.set_layout);
        for (int i = 0; i < State::kPresentSets; ++i) {
            if (vkAllocateDescriptorSets(g.device, &ai, &g.present_sets[v][i]) != VK_SUCCESS) return false;
        }
    }
    for (int v = 0; v < 2; ++v) {
        ai.pSetLayouts = &(v == 0 ? g.rcas_direct.set_layout : g.rcas_direct16.set_layout);
        for (int i = 0; i < State::kPresentSets; ++i) {
            if (vkAllocateDescriptorSets(g.device, &ai, &g.rcas_direct_sets[v][i]) != VK_SUCCESS) return false;
        }
    }
    ai.pSetLayouts = &g.stamp.set_layout;
    if (vkAllocateDescriptorSets(g.device, &ai, &g.stamp.set) != VK_SUCCESS) return false;
    ai.pSetLayouts = &g.mvstats.set_layout;
    if (vkAllocateDescriptorSets(g.device, &ai, &g.mvstats_set) != VK_SUCCESS) return false;
    bind_storage(g.mvstats_set, 1, g.mv_dump_buf);
    if (g.rpj) {
        ai.pSetLayouts = &g.mvcopy.set_layout;
        if (vkAllocateDescriptorSets(g.device, &ai, &g.mvcopy_set) != VK_SUCCESS) return false;
        bind_storage(g.mvcopy_set, 1, g.mv_ring);
        for (int i = 0; i < State::kSlots; ++i) {
            ai.pSetLayouts = &g.reproject.set_layout;
            if (vkAllocateDescriptorSets(g.device, &ai, &g.slots[i].reproject_set) != VK_SUCCESS) return false;
            bind_storage(g.slots[i].reproject_set, 0, g.slots[i].hist_snap);
            bind_storage(g.slots[i].reproject_set, 1, g.mv_ring);
            bind_storage(g.slots[i].reproject_set, 2, g.slots[i].rect);
        }
    }

    // The recurrent image is sampled by the feature pass and written by the post pass: GENERAL serves both.
    {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = g.queue_family;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (vkCreateCommandPool(g.device, &pci, nullptr, &pool) != VK_SUCCESS) return false;
        if (!begin_cmd(pool, &cmd)) return false;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = g.rec_image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
        const bool transitioned = submit_and_wait(cmd);
        vkFreeCommandBuffers(g.device, pool, 1, &cmd);
        vkDestroyCommandPool(g.device, pool, nullptr);
        if (!transitioned) return false;
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g.device, &sci, nullptr, &g.sampler) != VK_SUCCESS) return false;

    // Each slot pairs its tensor with the same frame's mulr, rpj and post parameters. The sampler
    // bindings (4/5) start on the synthetic self-test images; run_frame rebinds them per frame (the slot is free
    // then, so no in-flight command buffer can still be reading the set).
    for (int i = 0; i < State::kSlots; ++i) {
        Slot& slot = g.slots[i];
        bind_storage(slot.feature_set, 0, slot.in);
        bind_storage(slot.feature_set, 1, g.weights);
        bind_storage(slot.feature_set, 2, slot.rpj);
        bind_storage(slot.feature_set, 3, g.hist);
        {
            VkDescriptorImageInfo info{g.sampler, g.motion_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = slot.feature_set;
            w.dstBinding = 4;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        {
            VkDescriptorImageInfo info{g.sampler, g.lr_color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = slot.feature_set;
            w.dstBinding = 5;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        bind_storage(slot.feature_set, 6, g.disto);
        {
            VkDescriptorImageInfo info{g.sampler, g.rec_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = slot.feature_set;
            w.dstBinding = 7;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        bind_storage(slot.feature_set, 8, slot.mulr);
        // Post: npu output, dist, rpj, outf, hist, out8, mulr, rec storage image.
        bind_storage(slot.post_set, 0, slot.out);
        bind_storage(slot.post_set, 1, g.disto);
        bind_storage(slot.post_set, 2, slot.rpj);
        bind_storage(slot.post_set, 3, g.outf);
        bind_storage(slot.post_set, 4, g.hist);
        bind_storage(slot.post_set, 5, g.out8);
        bind_storage(slot.post_set, 6, slot.mulr);
        {
            VkDescriptorImageInfo info{nullptr, g.rec_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = slot.post_set;
            w.dstBinding = 7;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        bind_storage(slot.post_set, 8, slot.post_params);
        // Post-lite carries the identical bindings (recurrent image bound but never written by its shader).
        bind_storage(slot.post_lite_set, 0, slot.out);
        bind_storage(slot.post_lite_set, 1, g.disto);
        bind_storage(slot.post_lite_set, 2, slot.rpj);
        bind_storage(slot.post_lite_set, 3, g.outf);
        bind_storage(slot.post_lite_set, 4, g.hist);
        bind_storage(slot.post_lite_set, 5, g.out8);
        bind_storage(slot.post_lite_set, 6, slot.mulr);
        {
            VkDescriptorImageInfo info{nullptr, g.rec_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = slot.post_lite_set;
            w.dstBinding = 7;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        bind_storage(slot.post_lite_set, 8, slot.post_params);
        // Post-compact carries the identical bindings (its input tensor is the compact reply).
        bind_storage(slot.post_compact_set, 0, slot.out);
        bind_storage(slot.post_compact_set, 1, g.disto);
        bind_storage(slot.post_compact_set, 2, slot.rpj);
        bind_storage(slot.post_compact_set, 3, g.outf);
        bind_storage(slot.post_compact_set, 4, g.hist);
        bind_storage(slot.post_compact_set, 5, g.out8);
        bind_storage(slot.post_compact_set, 6, slot.mulr);
        {
            VkDescriptorImageInfo info{nullptr, g.rec_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = slot.post_compact_set;
            w.dstBinding = 7;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        bind_storage(slot.post_compact_set, 8, slot.post_params);
    }
    for (int v = 0; v < 2; ++v) {
        for (int i = 0; i < State::kPresentSets; ++i) bind_storage(g.present_sets[v][i], 0, g.out8);
    }
    for (int v = 0; v < 2; ++v) {
        for (int i = 0; i < State::kPresentSets; ++i) {
            bind_storage(g.rcas_direct_sets[v][i], 0, g.hist);
            bind_storage(g.rcas_direct_sets[v][i], 2, g.outf);
        }
    }
    bind_storage(g.stamp.set, 0, g.stamp_buf);
    // RCAS: hist in, out8, outf.
    bind_storage(g.rcas.set, 0, g.hist);
    bind_storage(g.rcas.set, 1, g.out8);
    bind_storage(g.rcas.set, 2, g.outf);

    {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = g.queue_family;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g.scratch_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkCreateCommandPool(g.device, &pci, nullptr, &g.scratch_pool) != VK_SUCCESS ||
            vkCreateFence(g.device, &fci, nullptr, &g.scratch_fence) != VK_SUCCESS) {
            CYP_LOGW(kTag, "scratch submission objects failed");
            return false;
        }
        ai.commandPool = g.scratch_pool;
        if (vkAllocateCommandBuffers(g.device, &ai, &g.scratch_cmd) != VK_SUCCESS) return false;
    }
    // Zero-copy phase-B transport probe (025 follow-up, marker-gated one-off): can this app-domain
    // process connect to a shell-domain unix socket (abstract and filesystem path variants)?
    // The daemon shell server is probes/npu_probe/unix probe (external); results are logged once.
    if (::access("/storage/emulated/0/Download/games/cyport_zc_probe", F_OK) == 0) {
        const auto try_connect = [&](const char* name, const sockaddr_un& addr, socklen_t len) {
            const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd < 0) {
                CYP_LOGW(kTag, "zc-probe %s: socket errno=%d", name, errno);
                return;
            }
            if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), len) != 0) {
                CYP_LOGW(kTag, "zc-probe %s: connect errno=%d (%s)", name, errno, std::strerror(errno));
            } else {
                char buf[64] = {};
                const ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
                CYP_LOGI(kTag, "zc-probe %s: connect OK, greeting %zd bytes: %s", name, n, n > 0 ? buf : "(none)");
            }
            ::close(fd);
        };
        sockaddr_un abstract_addr{};
        abstract_addr.sun_family = AF_UNIX;
        abstract_addr.sun_path[0] = '\0';
        std::strcpy(abstract_addr.sun_path + 1, "cyp_zc_probe");
        try_connect("abstract",
                    abstract_addr,
                    static_cast<socklen_t>(sizeof(sa_family_t) + 1 + std::strlen("cyp_zc_probe")));
        sockaddr_un fs_addr{};
        fs_addr.sun_family = AF_UNIX;
        std::strcpy(fs_addr.sun_path, "/data/local/tmp/cyp_zc_probe.sock");
        try_connect("fs-path", fs_addr, static_cast<socklen_t>(sizeof(sa_family_t) + std::strlen(fs_addr.sun_path)));
        // Reverse direction (026 follow-up): bind abstract listener here, accept a shell-domain
        // connect, receive greeting + one SCM_RIGHTS fd, mmap it and ack. Decides whether
        // daemon-allocated slots can reach the game at all.
        const int lfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (lfd < 0) {
            CYP_LOGW(kTag, "zc-probe listen: socket errno=%d", errno);
        } else {
            sockaddr_un laddr{};
            laddr.sun_family = AF_UNIX;
            laddr.sun_path[0] = '\0';
            std::strcpy(laddr.sun_path + 1, "cyp_zc_probe2");
            const socklen_t llen = static_cast<socklen_t>(sizeof(sa_family_t) + 1 + std::strlen("cyp_zc_probe2"));
            if (::bind(lfd, reinterpret_cast<sockaddr*>(&laddr), llen) != 0 || ::listen(lfd, 1) != 0) {
                CYP_LOGW(kTag, "zc-probe listen: bind/listen errno=%d (%s)", errno, std::strerror(errno));
                ::close(lfd);
            } else {
                CYP_LOGI(kTag, "zc-probe listen: bound abstract cyp_zc_probe2, accepting (60 s window)");
                pollfd pfd{lfd, POLLIN, 0};
                int poll_rc = 0;
                for (int waited_ms = 0; waited_ms < 60000 && poll_rc == 0;) {
                    poll_rc = ::poll(&pfd, 1, 5000);
                    if (poll_rc < 0 && errno == EINTR) poll_rc = 0;  // signals interrupt poll often here
                    waited_ms += 5000;
                }
                if (poll_rc <= 0) {
                    CYP_LOGW(kTag, "zc-probe listen: accept timeout errno=%d", errno);
                } else {
                    const int cfd = ::accept(lfd, nullptr, nullptr);
                    if (cfd < 0) {
                        CYP_LOGW(kTag, "zc-probe listen: accept errno=%d (%s)", errno, std::strerror(errno));
                    } else {
                        char gbuf[128] = {};
                        const ssize_t gn = ::recv(cfd, gbuf, sizeof(gbuf) - 1, 0);
                        CYP_LOGI(kTag, "zc-probe listen: accepted, greeting %zd bytes: %s", gn, gn > 0 ? gbuf : "(none)");
                        // SCM_RIGHTS fd (stream unix: fd arrives with the next byte)
                        char byte = 0;
                        char ctl[CMSG_SPACE(sizeof(int))];
                        iovec iov{&byte, 1};
                        msghdr msg{};
                        msg.msg_iov = &iov;
                        msg.msg_iovlen = 1;
                        msg.msg_control = ctl;
                        msg.msg_controllen = sizeof(ctl);
                        pollfd cfd_poll{cfd, POLLIN, 0};
                        if (::poll(&cfd_poll, 1, 10000) <= 0) {
                            CYP_LOGW(kTag, "zc-probe listen: fd timeout errno=%d", errno);
                        } else if (::recvmsg(cfd, &msg, 0) != 1) {
                            CYP_LOGW(kTag, "zc-probe listen: recvmsg errno=%d (%s)", errno, std::strerror(errno));
                        } else {
                            cmsghdr* c = CMSG_FIRSTHDR(&msg);
                            if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                                int rfd = -1;
                                std::memcpy(&rfd, CMSG_DATA(c), sizeof(int));
                                void* mp = ::mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
                                if (mp == MAP_FAILED) {
                                    CYP_LOGW(kTag, "zc-probe listen: received fd %d but mmap errno=%d (%s)", rfd,
                                             errno, std::strerror(errno));
                                } else {
                                    CYP_LOGI(kTag, "zc-probe listen: fd received+mapped, contents: %.19s",
                                             static_cast<const char*>(mp));
                                    ::munmap(mp, 65536);
                                }
                                const char ack = 42;
                                ::send(cfd, &ack, 1, 0);
                                ::close(rfd);
                            } else {
                                CYP_LOGW(kTag, "zc-probe listen: no SCM_RIGHTS in message");
                            }
                        }
                        ::close(cfd);
                    }
                }
                ::close(lfd);
            }
        }
    }
#ifdef CYP_QNN_PROBE_HEADERS
    // App-domain QNN gate probe (030): can THIS process (untrusted_app) create an HTP backend/device/context?
    // The daemon proves the shell domain can; the historical 0x3f1 wall was measured with an older runtime.
    // Marker-gated one-off; reads the context binary from shared storage.
    if (::access("/storage/emulated/0/Download/games/cyport_qnn_probe", F_OK) == 0) {
        void* htp = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
        if (!htp) htp = ::dlopen("libQairtHtp.so", RTLD_NOW | RTLD_LOCAL);
        if (!htp) {
            CYP_LOGW(kTag, "qnn-probe: dlopen HTP backend failed (%s)", std::strerror(errno));
        } else {
            using GetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);
            auto get_providers = reinterpret_cast<GetProvidersFn>(::dlsym(htp, "QnnInterface_getProviders"));
            const void** providers = nullptr;
            uint32_t count = 0;
            const uint64_t gp_rc = get_providers ? get_providers(&providers, &count) : 1;
            CYP_LOGI(kTag, "qnn-probe: getProviders rc=0x%llx count=%u",
                     static_cast<unsigned long long>(gp_rc), count);
            if (gp_rc == 0 && providers && count > 0) {
                const QNN_INTERFACE_VER_TYPE& api =
                    static_cast<const QnnInterface_t*>(providers[0])->QNN_INTERFACE_VER_NAME;
                Qnn_BackendHandle_t backend = nullptr;
                const uint64_t be_rc = api.backendCreate(nullptr, nullptr, &backend);
                CYP_LOGI(kTag, "qnn-probe: backendCreate rc=0x%llx backend=%p",
                         static_cast<unsigned long long>(be_rc), static_cast<void*>(backend));
                QnnHtpDevice_CustomConfig_t htp_cfg{};
                htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
                htp_cfg.arch.deviceId = 0;
                htp_cfg.arch.arch = QNN_HTP_DEVICE_ARCH_V81;
                QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
                dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
                dev_cfg.customConfig = &htp_cfg;
                const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
                Qnn_DeviceHandle_t device = nullptr;
                const uint64_t dev_rc = backend ? api.deviceCreate(nullptr, dev_cfgs, &device) : 1;
                CYP_LOGI(kTag, "qnn-probe: deviceCreate rc=0x%llx device=%p",
                         static_cast<unsigned long long>(dev_rc), static_cast<void*>(device));
                // Context binary from shared storage (copied there by the operator; app-readable).
                std::vector<uint8_t> binary;
                if (FILE* f = std::fopen("/storage/emulated/0/Download/games/fsr4_720.bin", "rb")) {
                    std::fseek(f, 0, SEEK_END);
                    const long sz = std::ftell(f);
                    std::fseek(f, 0, SEEK_SET);
                    if (sz > 0) {
                        binary.resize(static_cast<size_t>(sz));
                        binary.resize(std::fread(binary.data(), 1, binary.size(), f));
                    }
                    std::fclose(f);
                }
                CYP_LOGI(kTag, "qnn-probe: context binary %zu bytes from shared storage", binary.size());
                Qnn_ContextHandle_t context = nullptr;
                const uint64_t ctx_rc = (device && !binary.empty())
                                            ? api.contextCreateFromBinary(backend, device, nullptr, binary.data(),
                                                                        binary.size(), &context, nullptr)
                                            : 1;
                CYP_LOGI(kTag, "qnn-probe: contextCreateFromBinary rc=0x%llx context=%p",
                         static_cast<unsigned long long>(ctx_rc), static_cast<void*>(context));
                Qnn_GraphHandle_t graph = nullptr;
                const uint64_t gr_rc = context ? api.graphRetrieve(context, "fsr4_model", &graph) : 1;
                CYP_LOGI(kTag, "qnn-probe: graphRetrieve rc=0x%llx graph=%p",
                         static_cast<unsigned long long>(gr_rc), static_cast<void*>(graph));
                CYP_LOGI(kTag, "qnn-probe: VERDICT=%s", (gr_rc == 0 && graph) ? "PASS (app-domain QNN works)"
                                                                             : "FAIL (see rc chain above)");
                // Intentionally leaked (probe-only, marker-gated): freeing mid-session risks destabilizing the
                // game for zero benefit; the process exits with the session anyway.
            }
        }
    }
#endif
    // File-mediated transport probe (033 follow-up, marker-gated): mmap a shared-storage file
    // MAP_SHARED, read the seq word the shell side planted, write seq+1000 as ack. Decides whether
    // the doorbell can live in a regular file (mmap on sdcardfs/FUSE may fail or not be coherent).
    if (::access("/storage/emulated/0/Download/games/cyport_file_probe", F_OK) == 0) {
        const char* path = "/storage/emulated/0/Download/games/zc_shared.bin";
        const int fd = ::open(path, O_RDWR);
        if (fd < 0) {
            CYP_LOGW(kTag, "file-probe: open %s errno=%d (%s)", path, errno, std::strerror(errno));
        } else {
            struct stat st {};
            const size_t bytes = (::fstat(fd, &st) == 0 && st.st_size > 0) ? static_cast<size_t>(st.st_size) : 0;
            void* base = bytes ? ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
            if (base == MAP_FAILED) {
                CYP_LOGW(kTag, "file-probe: mmap %zu bytes errno=%d (%s)", bytes, errno, std::strerror(errno));
            } else {
                const uint32_t seq = *reinterpret_cast<volatile uint32_t*>(base);
                *reinterpret_cast<volatile uint32_t*>(static_cast<char*>(base) + 64) = seq + 1000;
                __sync_synchronize();
                ::msync(base, 4096, MS_SYNC);
                CYP_LOGI(kTag, "file-probe: mmap ok (%zu bytes), seq=%u, ack=%u written at +64", bytes, seq, seq + 1000);
                ::munmap(base, bytes);
            }
            ::close(fd);
        }
    }
    start_worker();
    g.is_ready = true;
    CYP_LOGI(kTag, "pipeline ready: arm %s, %ux%u -> %ux%u, NPU buffers in %.1f MB out %.1f MB (x%d slots)",
             cfg.arm == Arm::Arm720p ? "720p" : "1080p", lr_w, lr_h, out_w, out_h,
             g.slots[0].in.size / 1048576.0, g.slots[0].out.size / 1048576.0, State::kSlots);
    return true;
}

void shutdown() {
    std::lock_guard<std::mutex> guard(g.lock);
    if (!g.is_ready) return;
    // Stop the worker first: shutdown() on the socket wakes a blocked recv, the stop flag wakes the stamp poll and
    // the queue wait, so the join below terminates instead of hanging teardown.
    g.worker_stop.store(true, std::memory_order_relaxed);
    g.jobs_cv.notify_all();
    if (g.sock >= 0) {
        ::shutdown(g.sock, SHUT_RDWR);
        ::close(g.sock);
    }
    g.sock = -1;
    if (g.worker_thread.joinable()) g.worker_thread.join();
    for (int i = 0; i < State::kSlots; ++i) {
        if (g.slots[i].file_base) ::munmap(g.slots[i].file_base, g.slots[i].file_bytes);
        if (g.slots[i].file_fd >= 0) ::close(g.slots[i].file_fd);
        g.slots[i].file_base = nullptr;
        g.slots[i].file_in = g.slots[i].file_out = nullptr;
        g.slots[i].file_fd = -1;
        g.slots[i].file_bytes = 0;
        destroy_buffer(g.slots[i].in);
        destroy_buffer(g.slots[i].out);
        destroy_buffer(g.slots[i].mulr);
        destroy_buffer(g.slots[i].rpj);
        destroy_buffer(g.slots[i].post_params);
        destroy_buffer(g.slots[i].hist_snap);
        destroy_buffer(g.slots[i].rect);
        g.slots[i].state.store(static_cast<int>(State::SlotState::Free), std::memory_order_relaxed);
        g.slots[i].counter = 0;
    }
    destroy_buffer(g.stamp_buf);
    destroy_buffer(g.mv_dump_buf);
    g.mv_stats_valid = false;
    g.mv_dump_tick = 0;
    destroy_buffer(g.weights);
    if (g.lr_color_view) vkDestroyImageView(g.device, g.lr_color_view, nullptr);
    if (g.lr_color) vkDestroyImage(g.device, g.lr_color, nullptr);
    if (g.lr_color_mem) vkFreeMemory(g.device, g.lr_color_mem, nullptr);
    if (g.motion_view) vkDestroyImageView(g.device, g.motion_view, nullptr);
    if (g.motion) vkDestroyImage(g.device, g.motion, nullptr);
    if (g.motion_mem) vkFreeMemory(g.device, g.motion_mem, nullptr);
    destroy_buffer(g.disto);
    destroy_buffer(g.hist);
    destroy_buffer(g.outf);
    destroy_buffer(g.out8);
    if (g.rec_view) vkDestroyImageView(g.device, g.rec_view, nullptr);
    if (g.rec_image) vkDestroyImage(g.device, g.rec_image, nullptr);
    if (g.rec_memory) vkFreeMemory(g.device, g.rec_memory, nullptr);
    for (auto& entry : g.view2d_cache) vkDestroyImageView(g.device, entry.second, nullptr);
    g.view2d_cache.clear();
    if (g.scratch_fence) vkDestroyFence(g.device, g.scratch_fence, nullptr);
    if (g.scratch_pool) vkDestroyCommandPool(g.device, g.scratch_pool, nullptr);
    if (g.sampler) vkDestroySampler(g.device, g.sampler, nullptr);
    for (Pipeline* p : {&g.feature, &g.post, &g.post_lite, &g.post_compact, &g.rcas, &g.rcas_direct, &g.rcas_direct16, &g.present,
                       &g.present16, &g.stamp, &g.mvstats, &g.mvcopy, &g.reproject}) {
        if (p->pipeline) vkDestroyPipeline(g.device, p->pipeline, nullptr);
        if (p->layout) vkDestroyPipelineLayout(g.device, p->layout, nullptr);
        if (p->set_layout) vkDestroyDescriptorSetLayout(g.device, p->set_layout, nullptr);
        if (p->shader) vkDestroyShaderModule(g.device, p->shader, nullptr);
    }
    if (g.pool) vkDestroyDescriptorPool(g.device, g.pool, nullptr);
    if (g.ts_pool) vkDestroyQueryPool(g.device, g.ts_pool, nullptr);
    g.ts_pool = VK_NULL_HANDLE;
    g.timing_enabled = false;
    g.ts_period_ns = 0.0;
    for (auto& s : g.ts_ring) s = State::TsSlot{};
    g.ts_next = 0;
    g.ts_arm_count = 0;
    g.ts_sum_us[0] = g.ts_sum_us[1] = g.ts_sum_us[2] = g.ts_sum_us[3] = 0.0;
    g.ts_count = 0;
    g.is_ready = false;
    g.sock = -1;
    g.dims = ArmDims{};
    g.feature = Pipeline{};
    g.post = Pipeline{};
    g.post_lite = Pipeline{};
    g.post_compact = Pipeline{};
    g.compact = false;
    g.file_transport = false;
    g.rcas = Pipeline{};
    g.rcas_direct = Pipeline{};
    g.rcas_direct16 = Pipeline{};
    g.direct_rcas = false;
    g.rpj = false;
    destroy_buffer(g.mv_ring);
    g.present = Pipeline{};
    g.present16 = Pipeline{};
    g.stamp = Pipeline{};
    for (int v = 0; v < 2; ++v) {
        for (int i = 0; i < State::kPresentSets; ++i) g.present_sets[v][i] = VK_NULL_HANDLE;
    }
    for (int v = 0; v < 2; ++v) {
        for (int i = 0; i < State::kPresentSets; ++i) g.rcas_direct_sets[v][i] = VK_NULL_HANDLE;
    }
    g.rcas_direct_seq = 0;
    g.present_seq = 0;
    g.next_source_seq = 0;
    g.hist_source_seq = 0;
    g.last_posted_seq = 0;
    g.epoch = 1;
    g.st = Stats{};
    g.frame_id = 0;
    g.held_idx = -1;
    g.npu_us_sum = 0;
    g.rtt_sum_us = 0;
    g.stamp_wait_sum_us = 0;
    g.rtt_n = 0;
    g.win_prev = Stats{};
    g.win_rtt_sum_us = g.win_stamp_sum_us = g.win_npu_sum_us = 0;
    g.win_rtt_n = 0;
    g.win_max_rtt_us = g.win_max_stamp_us = g.win_max_age_ms = 0.0;
    g.win_max_held_streak = 0;
    g.frame_period_ns.store(0, std::memory_order_relaxed);
}

bool ready() { return g.is_ready; }

Stats stats() {
    std::lock_guard<std::mutex> lk(g.jobs_mtx);
    return g.st;
}

// 016 Problem B: any seam impl switch invalidates everything this module completed before it. The held slot is
// freed immediately; Ready slots from the old epoch are freed at claim time (the worker no longer touches them).
void note_impl_switch() {
    ++g.epoch;
    if (g.held_idx >= 0) {
        g.slots[g.held_idx].state.store(static_cast<int>(State::SlotState::Free), std::memory_order_release);
        g.held_idx = -1;
    }
}

// Per-window snapshot for the periodic log (015): count deltas since the previous take, window averages and
// peaks, then reset the window accumulators. A counter that went backwards means Stats was reset at shutdown:
// that field's delta is the absolute value, not a huge unsigned wrap.
WindowStats take_window_stats() {
    std::lock_guard<std::mutex> lk(g.jobs_mtx);
    auto delta = [](uint64_t cur, uint64_t prev) { return cur >= prev ? cur - prev : cur; };
    WindowStats w{};
    w.frames = delta(g.st.frames, g.win_prev.frames);
    w.presented = delta(g.st.presented, g.win_prev.presented);
    w.held_presented = delta(g.st.held_presented, g.win_prev.held_presented);
    w.regressions = delta(g.st.regressions, g.win_prev.regressions);
    w.stamp_timeouts =
        g.st.stamp_timeouts >= g.win_prev.stamp_timeouts ? g.st.stamp_timeouts - g.win_prev.stamp_timeouts
                                                         : g.st.stamp_timeouts;
    w.bridge_failures =
        g.st.bridge_failures >= g.win_prev.bridge_failures ? g.st.bridge_failures - g.win_prev.bridge_failures
                                                           : g.st.bridge_failures;
    w.missing_motion = delta(g.st.missing_motion, g.win_prev.missing_motion);
    if (g.win_rtt_n > 0) {
        w.avg_rtt_us = static_cast<double>(g.win_rtt_sum_us) / static_cast<double>(g.win_rtt_n);
        w.avg_stamp_wait_us = static_cast<double>(g.win_stamp_sum_us) / static_cast<double>(g.win_rtt_n);
        w.avg_npu_us = static_cast<double>(g.win_npu_sum_us) / static_cast<double>(g.win_rtt_n);
    }
    w.max_rtt_us = g.win_max_rtt_us;
    w.max_stamp_wait_us = g.win_max_stamp_us;
    w.max_source_age_ms = g.win_max_age_ms;
    w.max_held_streak = g.win_max_held_streak;
    g.win_prev = g.st;
    g.win_rtt_sum_us = g.win_stamp_sum_us = g.win_npu_sum_us = 0;
    g.win_rtt_n = 0;
    g.win_max_rtt_us = g.win_max_stamp_us = g.win_max_age_ms = 0.0;
    g.win_max_held_streak = 0;
    return w;
}

// The seam retires images (011): drop this module's cached views of that image. Called from the seam's deferred
// release path once the GPU is done with the image, before the image handle can be reused. Defined here with the
// other header-visible functions: inside the anonymous namespace above it would get internal linkage and the
// seam's call would stay undefined at link time.
void evict_views(VkImage image) {
    VkImageView stale = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g.view2d_mtx);
        const auto it = g.view2d_cache.find(image);
        if (it != g.view2d_cache.end()) {
            stale = it->second;
            g.view2d_cache.erase(it);
        }
    }
    if (stale) vkDestroyImageView(g.device, stale, nullptr);
}

// The pacer's present period (020): the worker's stamp deadline scales with the real frame pacing. 0 = unset.
void note_frame_period_ns(int64_t period_ns) {
    if (period_ns > 0) g.frame_period_ns.store(period_ns, std::memory_order_relaxed);
}

bool matches(uint32_t lr_w, uint32_t lr_h, uint32_t out_w, uint32_t out_h) {
    // The output must be exactly the arm's (the model is a fixed 2x network); the input may be larger - the feature
    // pass samples it by UV, so the sampler does the downscale to the arm's LR size.
    return g.is_ready && g.dims.out_w == out_w && g.dims.out_h == out_h && lr_w >= g.dims.lr_w &&
           lr_h >= g.dims.lr_h;
}

// The self-test: a synthetic LR frame through the whole chain. Filled by the caller (the runner) so that this file
// stays free of game-state dependencies.
bool run_selftest() {
    if (!g.is_ready) return false;
    // The synthetic inputs were uploaded at init; the feature pass samples them. Rebind them into slot 0's set in
    // case a live frame already pointed it at the seam's textures.
    {
        VkWriteDescriptorSet writes[2] = {};
        VkDescriptorImageInfo infos[2] = {
            {g.sampler, g.motion_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {g.sampler, g.lr_color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        for (int i = 0; i < 2; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = g.slots[0].feature_set;
            writes[i].dstBinding = static_cast<uint32_t>(4 + i);
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(g.device, 2, writes, 0, nullptr);
    }
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = g.queue_family;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(g.device, &pci, nullptr, &pool) != VK_SUCCESS) return false;

    // 1. Feature pass.
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (!begin_cmd(pool, &cmd)) return false;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.feature.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.feature.layout, 0, 1, &g.slots[0].feature_set, 0,
                            nullptr);
    FeaturePush fp{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f, g.dims.out_w, g.dims.out_h, g.dims.lr_w, g.dims.lr_h};
    vkCmdPushConstants(cmd, g.feature.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fp), &fp);
    vkCmdDispatch(cmd, (g.dims.lr_w + 7) / 8, (g.dims.lr_h + 7) / 8, 1);
    if (!submit_and_wait(cmd)) {
        vkFreeCommandBuffers(g.device, pool, 1, &cmd);
        vkDestroyCommandPool(g.device, pool, nullptr);
        return false;
    }
    vkFreeCommandBuffers(g.device, pool, 1, &cmd);

    // 2. What the feature pass produced (the NPU input tensor and the mu-law LR the post pass upsamples).
    {
        const auto* in_bytes = static_cast<const uint8_t*>(g.slots[0].in.mapped);
        const Buffer& mulr = g.slots[0].mulr;
        const auto* mulr_words = static_cast<const uint32_t*>(mulr.mapped);
        uint32_t in_nz = 0, mulr_nz = 0;
        for (size_t i = 0; i < g.slots[0].in.size; i += 4096) in_nz += in_bytes[i] != 0;
        for (size_t i = 0; i < mulr.size / 4; i += 997) mulr_nz += mulr_words[i] != 0;
        CYP_LOGI(kTag, "selftest feature: npu_in %u/%zu nonzero, mulr %u/%zu", in_nz, g.slots[0].in.size / 4096, mulr_nz,
                 mulr.size / 4 / 997);
    }
    // 3. The NPU.
    uint64_t npu_us = 0;
    if (!bridge_send(g.slots[0].in.mapped, g.slots[0].in.size, g.slots[0].out.mapped, g.slots[0].out.size, &npu_us)) {
        CYP_LOGW(kTag, "selftest: the daemon is not reachable (start npu_daemon --tcp 47555 ...)");
        ++g.st.bridge_failures;
        vkDestroyCommandPool(g.device, pool, nullptr);
        return false;
    }
    g.st.last_npu_us = static_cast<double>(npu_us);
    g.st.frames++;
    g.npu_us_sum += static_cast<int64_t>(npu_us);
    g.st.avg_npu_us = static_cast<double>(g.npu_us_sum) / static_cast<double>(g.st.frames);

    // 3. Post pass + RCAS. The output tensor was just written by the host (the TCP receive), so a host->device
    // barrier publishes it to the compute stage before the post pass reads it.
    if (!begin_cmd(pool, &cmd)) return false;
    {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    }
    if (!g.compact) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.post.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.post.layout, 0, 1, &g.slots[0].post_set, 0,
                                nullptr);
    } else {
        // Compact mode: the tensor carries channels 0-3 only, so the full post (2 words/pixel) cannot read it.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.post_compact.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.post_compact.layout, 0, 1,
                                &g.slots[0].post_compact_set, 0, nullptr);
    }
    PostPush pp{1.0f, 0.0f, 0.0f, 0.0f, g.dims.out_w, g.dims.out_h, g.dims.lr_w, g.dims.lr_h, 1.0f, 0.0f, 0.0f, 0.0f};
    std::memcpy(g.slots[0].post_params.mapped, &pp, sizeof(pp));
    {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    }
    vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
    {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &mb, 0, nullptr, 0, nullptr);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.rcas.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.rcas.layout, 0, 1, &g.rcas.set, 0, nullptr);
    RcasPush rp{1.0f, 0.35f, 0.0f, g.dims.out_w, g.dims.out_h};
    vkCmdPushConstants(cmd, g.rcas.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rp), &rp);
    vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
    const bool ok = submit_and_wait(cmd);
    vkFreeCommandBuffers(g.device, pool, 1, &cmd);
    if (!ok) {
        vkDestroyCommandPool(g.device, pool, nullptr);
        CYP_LOGW(kTag, "selftest: post/rcas submission failed");
        return false;
    }

    // 3b. Post-lite equivalence (Machlator-style one-time GPU self-check): rerun the chain through post_lite
    // on the same synthetic tensors/params and compare hist/outf/out8 word-for-word (FNV hash). The lite shader
    // differs only by the recurrent store the forced-reset path never reads, so the outputs must match exactly;
    // a mismatch means the lite pipeline/descriptor wiring, not the math, is wrong on this driver.
    // (In compact mode the full-post equivalence cannot run - the tensor has half the words - so it is
    // skipped explicitly; the compact post above is exercised end to end and its buffers are summarised.)
    if (g.compact) {
        CYP_LOGI(kTag, "selftest compact: post-lite equivalence skipped (compact tensor)");
        // Fall through with the pool destroyed below by the shared cleanup path.
    }
    {
        auto fnv = [](const void* p, size_t bytes) {
            const auto* b = static_cast<const uint8_t*>(p);
            uint64_t h = 1469598103934665603ULL;
            for (size_t i = 0; i < bytes; ++i) {
                h ^= b[i];
                h *= 1099511628211ULL;
            }
            return h;
        };
        const uint64_t h1[3] = {fnv(g.hist.mapped, g.hist.size), fnv(g.outf.mapped, g.outf.size),
                                fnv(g.out8.mapped, g.out8.size)};
        bool lite_ok = false;
        if (!g.compact && begin_cmd(pool, &cmd)) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.post_lite.pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.post_lite.layout, 0, 1,
                                    &g.slots[0].post_lite_set, 0, nullptr);
            vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                                 &mb, 0, nullptr, 0, nullptr);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.rcas.pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.rcas.layout, 0, 1, &g.rcas.set, 0, nullptr);
            vkCmdPushConstants(cmd, g.rcas.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rp), &rp);
            vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
            lite_ok = submit_and_wait(cmd);
            vkFreeCommandBuffers(g.device, pool, 1, &cmd);
        }
        vkDestroyCommandPool(g.device, pool, nullptr);
        const uint64_t h2[3] = {fnv(g.hist.mapped, g.hist.size), fnv(g.outf.mapped, g.outf.size),
                                fnv(g.out8.mapped, g.out8.size)};
        const bool same = g.compact || (lite_ok && h1[0] == h2[0] && h1[1] == h2[1] && h1[2] == h2[2]);
        CYP_LOGI(kTag, "selftest post-lite equivalence: %s (hist %016llx/%016llx, outf %016llx/%016llx, out8 "
                       "%016llx/%016llx)",
                 same ? "PASS" : "FAIL", static_cast<unsigned long long>(h1[0]),
                 static_cast<unsigned long long>(h2[0]), static_cast<unsigned long long>(h1[1]),
                 static_cast<unsigned long long>(h2[1]), static_cast<unsigned long long>(h1[2]),
                 static_cast<unsigned long long>(h2[2]));
        if (!same) return false;
    }

    // 4. Summarise what arrived from the NPU and what the GPU produced.
    {
        const auto* npu_bytes = static_cast<const uint8_t*>(g.slots[0].out.mapped);
        uint32_t npu_nonzero = 0;
        uint64_t npu_sum = 0;
        for (size_t i = 0; i < g.slots[0].out.size; i += 4096) {
            if (npu_bytes[i]) ++npu_nonzero;
            npu_sum += npu_bytes[i];
        }
        CYP_LOGI(kTag, "selftest npu output: %zu bytes, %u/%zu sampled nonzero, sum %llu", g.slots[0].out.size,
                 npu_nonzero, g.slots[0].out.size / 4096, static_cast<unsigned long long>(npu_sum));
    }
    // 4. Summarise the intermediate buffers: hist is written by the post pass before its RCAS early-out, outf only
    // when the post pass converts (rcas <= 0.5), out8 by RCAS.
    {
        const auto* hist = static_cast<const uint32_t*>(g.hist.mapped);
        const auto* outf = static_cast<const uint32_t*>(g.outf.mapped);
        const auto* out8 = static_cast<const uint32_t*>(g.out8.mapped);
        uint32_t hist_nz = 0, outf_nz = 0, out8_nz = 0;
        for (size_t i = 0; i < g.hist.size / 4; i += 997) hist_nz += hist[i] != 0;
        for (size_t i = 0; i < g.outf.size / 4; i += 997) outf_nz += outf[i] != 0;
        for (size_t i = 0; i < g.out8.size / 4; i += 997) out8_nz += out8[i] != 0;
        CYP_LOGI(kTag, "selftest buffers: hist %u/%zu nonzero, outf %u/%zu, out8 %u/%zu", hist_nz, g.hist.size / 4 / 997,
                 outf_nz, g.outf.size / 4 / 997, out8_nz, g.out8.size / 4 / 997);
        CYP_LOGI(kTag, "selftest markers: hist[0..4] = %u %u %u %u %u", hist[0], hist[1], hist[2], hist[3], hist[4]);
    }
    // 4. Summarise the readbacks.
    const auto* out8 = static_cast<const uint32_t*>(g.out8.mapped);
    uint32_t nonzero = 0, distinct = 0, last = 0;
    for (uint32_t i = 0; i < g.dims.out_w * g.dims.out_h; i += 97) {
        const uint32_t v = out8[i] & 0xffffffu;
        if (v) ++nonzero;
        if (v != last) ++distinct;
        last = v;
    }
    CYP_LOGI(kTag, "selftest frame: npu %.0f us (avg %.0f), out8 nonzero %u/%u sampled, %u distinct runs",
             g.st.last_npu_us, g.st.avg_npu_us, nonzero, (g.dims.out_w * g.dims.out_h + 96) / 97, distinct);
    return true;
}

// 007: drain finished timestamp slots without blocking (availability flag per query). Averages print every
// 600 collected frames and reset; slots that never complete are dropped after many polls so the ring cannot wedge.
void collect_ts() {
    if (!g.timing_enabled || g.ts_pool == VK_NULL_HANDLE) return;
    for (uint32_t s = 0; s < State::kTsSlots; ++s) {
        State::TsSlot& slot = g.ts_ring[s];
        if (!slot.valid) continue;
        // A reset recorded but not yet executed leaves the previous availability intact (spec stale-read
        // window); wait at least two arms before trusting the flags, as Machlator's retirement does.
        if (g.ts_arm_count - slot.armed < 2) continue;
        // Layout per spec/Machlator: each query yields (timestamp, availability) as two uint64_t; stride 16.
        uint64_t vals[10] = {};
        const VkResult r = vkGetQueryPoolResults(g.device, g.ts_pool, s * State::kTsPerFrame, State::kTsPerFrame,
                                                 sizeof(vals), vals, 2 * sizeof(uint64_t),
                                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        bool ready = r == VK_SUCCESS;
        for (uint32_t q = 0; ready && q < State::kTsPerFrame; ++q) ready = vals[2 * q + 1] != 0;
        if (!ready) {
            if (++slot.tries > 240) slot.valid = false;
            continue;
        }
        slot.valid = false;
        for (uint32_t i = 0; i < 4; ++i) {
            const uint64_t d = vals[2 * (i + 1)] - vals[2 * i];
            g.ts_sum_us[i] += static_cast<double>(d) * g.ts_period_ns * 1e-3;
        }
        if (++g.ts_count >= 600) {
            const double n = static_cast<double>(g.ts_count);
            CYP_LOGI(kTag, "gpu stages avg us: feature %.0f post %.0f rcas %.0f present %.0f (n=%llu)",
                     g.ts_sum_us[0] / n, g.ts_sum_us[1] / n, g.ts_sum_us[2] / n, g.ts_sum_us[3] / n,
                     static_cast<unsigned long long>(g.ts_count));
            g.ts_sum_us[0] = g.ts_sum_us[1] = g.ts_sum_us[2] = g.ts_sum_us[3] = 0.0;
            g.ts_count = 0;
        }
    }
}

bool run_frame(VkCommandBuffer cmd, const Frame& frame) {
    if (!g.is_ready || cmd == VK_NULL_HANDLE) return false;
    // Without a storage output view there is nothing to present into; the seam then falls back to its own upscaler
    // rather than leaving the frame black.
    if (frame.out_view == VK_NULL_HANDLE) return false;
    if (frame.motion_image == VK_NULL_HANDLE) {
        // No motion texture this frame (025's untagged-input case): still a clean fallback, but count it - a
        // run of these otherwise reads exactly like NPU/bridge failure in the window numbers.
        std::lock_guard<std::mutex> lk(g.jobs_mtx);
        ++g.st.missing_motion;
        return false;
    }
    const VkImageView color_view = view_2d(frame.lr_color_image, frame.lr_color_format);
    const VkImageView motion_view = view_2d(frame.motion_image, frame.motion_format);
    if (color_view == VK_NULL_HANDLE || motion_view == VK_NULL_HANDLE) return false;
    // The present target is our own plain 2D view of the seam's output image, in a format one of the two present
    // pipeline variants matches. Anything else falls back before anything is recorded.
    if (frame.out_image == VK_NULL_HANDLE ||
        (frame.out_format != VK_FORMAT_R8G8B8A8_UNORM && frame.out_format != VK_FORMAT_R16G16B16A16_SFLOAT)) {
        return false;
    }
    const VkImageView out_view2d = view_2d(frame.out_image, frame.out_format);
    if (out_view2d == VK_NULL_HANDLE) return false;

    // 1. Claim a ready slot for this frame's post pass FIRST, then acquire a free slot for the feature pass. The
    // order matters: acquiring first deadlocks the ring when every slot is Ready or InFlight, because the ready
    // slot would never be consumed and therefore never freed. The slot's own descriptor set carries its input
    // tensor, so updating the sampler bindings below cannot disturb a command buffer still executing.
    int ready_idx = -1;
    bool from_held = false;
    // Oldest ready result first (FIFO by source generation): picking by slot index can present a newer result and
    // then an older one, i.e. post going backwards in time and rewriting history with a stale frame.
    for (int attempt = 0; attempt < 2 && ready_idx < 0; ++attempt) {
        int best = -1;
        uint64_t best_seq = 0;
        for (int i = 0; i < State::kSlots; ++i) {
            if (g.slots[i].state.load(std::memory_order_acquire) != static_cast<int>(State::SlotState::Ready)) {
                continue;
            }
            if (g.slots[i].epoch != g.epoch) {  // completed before an impl switch: never present it (016B)
                g.slots[i].state.store(static_cast<int>(State::SlotState::Free), std::memory_order_release);
                continue;
            }
            if (best < 0 || g.slots[i].source_seq < best_seq) {
                best = i;
                best_seq = g.slots[i].source_seq;
            }
        }
        if (best < 0) break;
        int expected = static_cast<int>(State::SlotState::Ready);
        if (g.slots[best].state.compare_exchange_strong(expected, static_cast<int>(State::SlotState::InUse),
                                                        std::memory_order_acquire)) {
            ready_idx = best;
        }
    }
    if (ready_idx < 0 && g.held_idx >= 0 && g.slots[g.held_idx].epoch == g.epoch) {
        int expected = static_cast<int>(State::SlotState::Held);
        if (g.slots[g.held_idx].state.compare_exchange_strong(expected, static_cast<int>(State::SlotState::InUse),
                                                              std::memory_order_acquire)) {
            ready_idx = g.held_idx;
            from_held = true;
        }
    }
    int slot_idx = -1;
    bool slot_recovery_trial = false;
    for (int i = 0; i < State::kSlots; ++i) {
        int expected = static_cast<int>(State::SlotState::Free);
        if (g.slots[i].state.compare_exchange_strong(expected, static_cast<int>(State::SlotState::InFlight),
                                                     std::memory_order_acquire)) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0) {
        // Quarantine recovery (029): a Dead slot re-enters only as a trial job. Safe because the worker
        // sends the tensor solely after this job's own stamp lands, and same-queue CB ordering means the
        // timed-out dispatch that quarantined it has long completed before this feature dispatch runs.
        // A trial that times out again simply re-quarantines (worker's stamp path is state-agnostic).
        for (int i = 0; i < State::kSlots; ++i) {
            int expected = static_cast<int>(State::SlotState::Dead);
            if (g.slots[i].state.compare_exchange_strong(expected, static_cast<int>(State::SlotState::InFlight),
                                                         std::memory_order_acquire)) {
                slot_idx = i;
                slot_recovery_trial = true;
                break;
            }
        }
    }
    if (slot_idx < 0 && ready_idx < 0) {
        static std::atomic<uint32_t> s_no_slot{0};
        if (s_no_slot.fetch_add(1, std::memory_order_relaxed) < 4) {
            CYP_LOGW(kTag, "run_frame: no free slot (worker behind or slots quarantined); ours runs this frame");
        }
        return false;
    }
    // 007 timestamps: drain finished slots first, then arm a free ring slot for this frame's boundaries.
    collect_ts();
    uint32_t ts_base = 0;
    bool ts_on = false;
    bool ts_feature_done = false;
    if (g.timing_enabled && g.ts_pool != VK_NULL_HANDLE) {
        for (uint32_t k = 0; k < State::kTsSlots; ++k) {
            const uint32_t cand = (g.ts_next + k) % State::kTsSlots;
            if (!g.ts_ring[cand].valid) {
                ts_base = cand * State::kTsPerFrame;
                g.ts_ring[cand] = State::TsSlot{true, 0, ++g.ts_arm_count};
                g.ts_next = cand + 1;
                ts_on = true;
                break;
            }
        }
        if (ts_on) {
            vkCmdResetQueryPool(cmd, g.ts_pool, ts_base, State::kTsPerFrame);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g.ts_pool, ts_base);
        }
    }
    auto ts_write = [&](uint32_t q) {
        if (ts_on) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g.ts_pool, ts_base + q);
    };
    // The feature pass runs only when a slot was acquired. With the worker behind the frame rate, this frame still
    // presents the claimed ready result (the post pass then reuses the last feature outputs) instead of stalling
    // the ring: consumption is what frees slots.
    if (slot_idx >= 0) {
    Slot& slot = g.slots[slot_idx];
    slot.source_seq = ++g.next_source_seq;
    slot.epoch = g.epoch;
    // 012-lite: the source's steady-clock capture, for the window stats' max_source_age_ms.
    slot.source_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    uint32_t counter = ++slot.counter;
    if (counter == 0) counter = ++slot.counter;  // 0 is the stamp buffer's initial value

    {
        VkWriteDescriptorSet writes[2] = {};
        VkDescriptorImageInfo infos[2] = {{g.sampler, motion_view, frame.motion_layout},
                                          {g.sampler, color_view, frame.lr_color_layout}};
        for (int i = 0; i < 2; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = slot.feature_set;
            writes[i].dstBinding = static_cast<uint32_t>(4 + i);
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(g.device, 2, writes, 0, nullptr);
    }
    {
        // The renderer wrote colour/motion earlier in this command buffer: order those writes before our reads
        // (the same barrier the seam's own upscale pass records).
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_HOST_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    // rpj reprojection (037): snapshot the history this slot will gather from, warp it into the current
    // frame's geometry through the MV ring, and point the feature gather at the rectified buffer with
    // identity MV. The mvcopy runs on every gather frame (the ring must stay complete); the warp only
    // when a usable history exists (content seq known, age within the ring).
    const bool use_rpj = g.rpj && g.gather && g.hist_source_seq > 0 && slot.source_seq > g.hist_source_seq &&
                         (slot.source_seq - g.hist_source_seq) <= 8 && motion_view != VK_NULL_HANDLE;
    if (g.rpj && g.gather && motion_view != VK_NULL_HANDLE) {
        {
            VkDescriptorImageInfo info{g.sampler, motion_view, frame.motion_layout};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g.mvcopy_set;
            w.dstBinding = 0;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.mvcopy.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.mvcopy.layout, 0, 1, &g.mvcopy_set, 0,
                                nullptr);
        struct {
            uint32_t w, h, word_base;
        } mvp{g.dims.lr_w, g.dims.lr_h, static_cast<uint32_t>((slot.source_seq & 7u) * g.dims.lr_w * g.dims.lr_h)};
        vkCmdPushConstants(cmd, g.mvcopy.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mvp), &mvp);
        vkCmdDispatch(cmd, (g.dims.lr_w + 7) / 8, (g.dims.lr_h + 7) / 8, 1);
    }
    if (use_rpj) {
        VkBufferCopy region{0, 0, g.hist.size};
        vkCmdCopyBuffer(cmd, g.hist.buffer, slot.hist_snap.buffer, 1, &region);
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        {
            VkDescriptorImageInfo info{g.sampler, color_view, frame.lr_color_layout};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = slot.reproject_set;
            w.dstBinding = 3;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.reproject.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.reproject.layout, 0, 1,
                                &slot.reproject_set, 0, nullptr);
        struct {
            uint32_t in_w, in_h, lr_w, lr_h, seq_from, seq_to;
            float mv_scale_x, mv_scale_y, expo;
        } rp{g.dims.out_w, g.dims.out_h, g.dims.lr_w, g.dims.lr_h,
             static_cast<uint32_t>(g.hist_source_seq), static_cast<uint32_t>(slot.source_seq),
             frame.mv_scale_x, frame.mv_scale_y, frame.exposure};
        vkCmdPushConstants(cmd, g.reproject.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rp), &rp);
        vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
    }
    if (use_rpj) {
        // rpj diagnostic (037 bring-up): throttled host readback of a few rectified words (lag is fine).
        static uint32_t s_rpj_tick = 0;
        if (++s_rpj_tick >= 600) {
            s_rpj_tick = 0;
            auto nonzero = [](const void* p, size_t words) {
                const auto* w = static_cast<const volatile uint32_t*>(p);
                size_t n = 0;
                for (size_t i = 0; i < words; ++i)
                    if (w[i] != 0) ++n;
                return n;
            };
            const size_t scan = 8192;
            CYP_LOGI(kTag,
                     "rpj-diag: seq %llu <- hist %llu | nonzero/%zu: rect %zu snap %zu hist %zu slot_in %zu",
                     static_cast<unsigned long long>(slot.source_seq),
                     static_cast<unsigned long long>(g.hist_source_seq), scan,
                     nonzero(slot.rect.mapped, scan), nonzero(slot.hist_snap.mapped, scan),
                     nonzero(g.hist.mapped, scan), nonzero(slot.in.mapped, scan));
        }
    }
    if (g.rpj) {
        // Feature binding 3 follows the mode: rectified buffer under rpj, the global history otherwise
        // (it may still point at a rect from an earlier rpj frame).
        VkDescriptorBufferInfo binf{use_rpj ? slot.rect.buffer : g.hist.buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = slot.feature_set;
        w.dstBinding = 3;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &binf;
        vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.feature.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.feature.layout, 0, 1, &slot.feature_set, 0, nullptr);
    // History gather stays off until the reprojection pass lands: measured on the device, gathering from the raw
    // post history with the seam's motion vectors speckles the whole frame, while skipping it is clean. Note the
    // forced reset also disables the recurrent feedback (feat_px then uses rec=0), so under this mode the model
    // output above is computed and written by post but read by nobody - re-enabling gather needs MV calibration
    // and a source-age check first, not just flipping this.
    // Gather displacement must be scaled by the HISTORY AGE (052fe63 mirror): the async ring posts sources
    // 2-3 frames behind, so g.hist belongs to an older source than the previous frame; an unscaled
    // gather under-displaces by (age-1)*MV and smears (device-verified speckle, 015-result). Age is in
    // source-frame units between the hist writer and this feature's source (assigned just below).
    const float hist_age = g.gather ? static_cast<float>(std::clamp<int64_t>(
                                          static_cast<int64_t>(g.next_source_seq + 1) - static_cast<int64_t>(g.hist_source_seq),
                                          1, 8))
                                    : 1.0f;
    // MV dump (048 candidate 2, gather diagnostics only): a tiny stats pass reduces the raw motion field
    // the feature pass is about to sample (same sampler binding update pattern as feature bindings 4/5).
    // Summaries are read back from a previous frame's counters - lag is fine for one-off diagnostics.
    if (g.gather && g.mv_dump_buf.mapped && motion_view != VK_NULL_HANDLE) {
        if (g.mv_stats_valid && ++g.mv_dump_tick >= 120) {
            g.mv_dump_tick = 0;
            const auto* v = static_cast<const volatile int32_t*>(g.mv_dump_buf.mapped);
            auto bits_to_float = [](int32_t b) {
                const uint32_t u = static_cast<uint32_t>(b);
                float f;
                std::memcpy(&f, &u, 4);
                return f;
            };
            const auto mag = [&](int32_t bits) {
                const uint32_t u = static_cast<uint32_t>(bits) & 0x7fffffffu;
                float f;
                std::memcpy(&f, &u, 4);
                return f;
            };
            const int32_t nonzero = v[4], count = v[5];
            CYP_LOGI(kTag,
                     "mvstats: lr %ux%u max|x| %.5f max|y| %.5f negx %.1f%% negy %.1f%% nonzero %.1f%% centre (%.5f, %.5f) mv_scale (%.4f, %.4f) age %.0f",
                     g.dims.lr_w, g.dims.lr_h, mag(v[0]), mag(v[1]),
                     count > 0 ? 100.0 * static_cast<double>(v[2]) / static_cast<double>(count) : 0.0,
                     count > 0 ? 100.0 * static_cast<double>(v[3]) / static_cast<double>(count) : 0.0,
                     count > 0 ? 100.0 * static_cast<double>(nonzero) / static_cast<double>(count) : 0.0,
                     bits_to_float(v[6]), bits_to_float(v[7]), frame.mv_scale_x, frame.mv_scale_y, hist_age);
        }
        {
            VkDescriptorImageInfo info{g.sampler, motion_view, frame.motion_layout};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g.mvstats_set;
            w.dstBinding = 0;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &info;
            vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.mvstats.pipeline);
        struct {
            uint32_t w, h, clear;
        } mvp{g.dims.lr_w, g.dims.lr_h, 1};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.mvstats.layout, 0, 1, &g.mvstats_set, 0,
                                nullptr);
        vkCmdPushConstants(cmd, g.mvstats.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mvp), &mvp);
        vkCmdDispatch(cmd, 1, 1, 1);
        mvp.clear = 0;
        vkCmdPushConstants(cmd, g.mvstats.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mvp), &mvp);
        vkCmdDispatch(cmd, (g.dims.lr_w + 7) / 8, (g.dims.lr_h + 7) / 8, 1);
        g.mv_stats_valid = true;
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                 1, &mb, 0, nullptr, 0, nullptr);
        }
    }
    // The mvstats block above rebinds pipeline+set to its own; restore the feature pair before dispatch
    // (without this, gather-mode frames dispatched the mvstats shader with the feature set - slot.in was
    // never written and the model consumed stale zeros: black frames, 037 bring-up find).
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.feature.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.feature.layout, 0, 1, &slot.feature_set, 0, nullptr);
    FeaturePush fp{frame.jitter_x, frame.jitter_y, g.gather ? 0.0f : 1.0f, frame.exposure, 0.0f,
                   use_rpj ? 0.0f : frame.mv_scale_x * hist_age * (g.gather ? g.gather_scale : 1.0f),
                   use_rpj ? 0.0f : frame.mv_scale_y * hist_age * (g.gather ? g.gather_scale : 1.0f),
                   g.dims.out_w, g.dims.out_h, g.dims.lr_w, g.dims.lr_h};
    vkCmdPushConstants(cmd, g.feature.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fp), &fp);
    vkCmdDispatch(cmd, (g.dims.lr_w + 7) / 8, (g.dims.lr_h + 7) / 8, 1);
    {
        // The stamp dispatch runs only after every feature texel is written (same queue, barrier between them); the
        // worker polls the stamp word and copies the tensor out.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &mb, 0, nullptr, 0, nullptr);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.stamp.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.stamp.layout, 0, 1, &g.stamp.set, 0, nullptr);
    struct {
        uint32_t value, slot;
    } stamp{counter, static_cast<uint32_t>(slot_idx)};
    vkCmdPushConstants(cmd, g.stamp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(stamp), &stamp);
    vkCmdDispatch(cmd, 1, 1, 1);
    ts_write(1);
    ts_feature_done = true;
    enqueue_job({slot_idx, counter, slot_recovery_trial});
    }  // slot acquired

    // 2. Post + RCAS + present from the claimed ready slot (an earlier frame's NPU result). With none ready yet the
    // seam falls back to its own upscaler for this frame; the feature dispatch recorded above still feeds the
    // pipeline, so the next frames have results to present.
    if (!ts_feature_done) ts_write(1);
    if (ready_idx < 0) {
        if (ts_on) g.ts_ring[ts_base / State::kTsPerFrame].valid = false;
        return false;
    }
    Slot& ready = g.slots[ready_idx];
    {
        // Refresh the parameters for THIS frame (jitter rotates per frame; a held result re-presented with its
        // original frame's jitter swims by a subpixel). Recorded INTO THE COMMAND BUFFER via vkCmdUpdateBuffer
        // (022): the data is captured at record time, so no later host write can race a still-executing post
        // dispatch - the old host memcpy raced exactly that on held re-presentations, where in_flight keeps the
        // previous frame's post executing while this one records.
        PostPush pp{frame.exposure, frame.jitter_x, frame.jitter_y, 0.0f, g.dims.out_w, g.dims.out_h, g.dims.lr_w,
                    g.dims.lr_h, 1.0f, 0.0f, 0.0f, 0.0f};
        vkCmdUpdateBuffer(cmd, ready.post_params.buffer, 0, sizeof(PostPush), &pp);
        VkMemoryBarrier pb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        pb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        pb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &pb, 0,
                             nullptr, 0, nullptr);
    }

    {
        // Publish the worker's tensor and parameters and the earlier feature writes.
        // A post-only frame cannot rely on the optional feature barrier above.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    // Live path post: full post when gathering (it must write the recurrent state the feature reads back),
    // compact variant when the daemon replies compact (013), else lite (no recurrent write: the
    // forced-reset feature never reads it back). Compact and lite read channels 0-3 only.
    {
        const Pipeline& post_pipe = g.gather ? g.post : (g.compact ? g.post_compact : g.post_lite);
        const VkDescriptorSet post_set =
            g.gather ? ready.post_set : (g.compact ? ready.post_compact_set : ready.post_lite_set);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, post_pipe.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, post_pipe.layout, 0, 1, &post_set, 0, nullptr);
    }
    vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
    g.hist_source_seq = ready.source_seq;  // this post rewrites g.hist from that source (age tracking above)
    ts_write(2);
    {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &mb, 0, nullptr, 0, nullptr);
    }
    RcasPush rp{frame.exposure, frame.sharpness, 0.0f, g.dims.out_w, g.dims.out_h};
    if (g.direct_rcas) {
        // RCAS writes the seam's output image directly (same quantization/exposure as the out8 path), which
        // removes the present pass and its SSBO round trip. Sets rotate like the present sets.
        const int variant = frame.out_format == VK_FORMAT_R16G16B16A16_SFLOAT ? 1 : 0;
        const Pipeline& pipe = variant ? g.rcas_direct16 : g.rcas_direct;
        VkDescriptorSet rcas_direct_set = g.rcas_direct_sets[variant][g.rcas_direct_seq % State::kPresentSets];
        ++g.rcas_direct_seq;
        VkDescriptorImageInfo info{nullptr, out_view2d, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = rcas_direct_set;
        w.dstBinding = 1;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.layout, 0, 1, &rcas_direct_set, 0, nullptr);
        vkCmdPushConstants(cmd, pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rp), &rp);
        vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
        ts_write(3);
        ts_write(4);
    } else {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.rcas.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.rcas.layout, 0, 1, &g.rcas.set, 0, nullptr);
    vkCmdPushConstants(cmd, g.rcas.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rp), &rp);
    vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
    ts_write(3);

    // The seam expects the scaler's output texture to be written: present the finished RGBA8 frame into it, through
    // a rotating descriptor set (rewriting the binding of a set a previous command buffer may still be using is
    // forbidden; the 4-deep rotation rewrites a set only long after its last use retired).
    {
        const int variant = frame.out_format == VK_FORMAT_R16G16B16A16_SFLOAT ? 1 : 0;
        const Pipeline& present_pipe = variant ? g.present16 : g.present;
        VkDescriptorSet present_set = g.present_sets[variant][g.present_seq % State::kPresentSets];
        VkDescriptorImageInfo info{nullptr, out_view2d, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = present_set;
        w.dstBinding = 1;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);
        ++g.present_seq;
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                 1, &mb, 0, nullptr, 0, nullptr);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, present_pipe.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, present_pipe.layout, 0, 1, &present_set, 0,
                                nullptr);
        struct {
            uint32_t w, h;
        } present_push{g.dims.out_w, g.dims.out_h};
        vkCmdPushConstants(cmd, present_pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(present_push),
                           &present_push);
        vkCmdDispatch(cmd, (g.dims.out_w + 7) / 8, (g.dims.out_h + 7) / 8, 1);
        ts_write(4);
    }
    }  // direct_rcas / present

    // Keep this result as the held one for frames with no newly ready result (see held_idx). A newer ready result
    // replaces it: the previous held slot returns to the ring only now, after its last post was recorded frames
    // ago, and the feature barrier + stamp order any reuse.
    if (!from_held) {
        if (g.held_idx >= 0 && g.held_idx != ready_idx) {
            g.slots[g.held_idx].state.store(static_cast<int>(State::SlotState::Free), std::memory_order_release);
        }
        g.held_idx = ready_idx;
    }
    ready.state.store(static_cast<int>(State::SlotState::Held), std::memory_order_release);
    {
        bool regressed = false;
        std::lock_guard<std::mutex> lk(g.jobs_mtx);
        ++g.st.presented;
        // 012-lite: how stale the asynchronous pipeline actually ran. Age is measured from the FEATURE record of
        // the source whose result this post presents (a held re-presentation ages the same source again), so a
        // long held streak shows up as a growing age - the visible symptom before any policy change is considered.
        const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
        const double age_ms =
            ready.source_time_ns > 0 ? static_cast<double>(now_ns - ready.source_time_ns) * 1e-6 : 0.0;
        g.st.max_source_age_ms = std::max(g.st.max_source_age_ms, age_ms);
        g.win_max_age_ms = std::max(g.win_max_age_ms, age_ms);
        if (from_held) {
            ++g.st.held_presented;
            ++g.st.held_streak;
            g.st.max_held_streak = std::max(g.st.max_held_streak, g.st.held_streak);
            g.win_max_held_streak = std::max(g.win_max_held_streak, g.st.held_streak);
        } else {
            g.st.held_streak = 0;
            regressed = ready.source_seq <= g.last_posted_seq;
            if (regressed) ++g.st.regressions;
            if (ready.source_seq > g.last_posted_seq) g.last_posted_seq = ready.source_seq;
        }
        if (regressed) {
            static std::atomic<uint32_t> s_regressions{0};
            if (s_regressions.fetch_add(1, std::memory_order_relaxed) < 4) {
                CYP_LOGW(kTag, "post source regression: presented source %llu after %llu (slot %d)",
                         static_cast<unsigned long long>(ready.source_seq),
                         static_cast<unsigned long long>(g.last_posted_seq), ready_idx);
            }
        }
    }
    return true;
}

}  // namespace cyport::gfx::metal::fsr4

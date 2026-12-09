#include "gpu_upscale.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

#include "../../core/logger.hpp"

namespace cyport::gfx::metal::gpu_upscale {
namespace {

constexpr const char* kTag = "GPUUp";
constexpr uint32_t kMaxConvSets = 8;

// SPIR-V of shaders/gpu_upload.comp, shaders/npu_conv3x3.comp and shaders/gpu_store.comp
// (glslangValidator -V; the .spv.inc files are generated with the shaders).
const uint32_t kUploadSpv[] = {
#include "shaders/gpu_upload.spv.inc"
};
const uint32_t kConvSpv[] = {
#include "shaders/npu_conv3x3.spv.inc"
};
const uint32_t kStoreSpv[] = {
#include "shaders/gpu_store.spv.inc"
};
const uint32_t kCompositeSpv[] = {
#include "shaders/gpu_composite.spv.inc"
};

struct UploadPush {
    int32_t width;
    int32_t height;
};
struct ConvPush {
    int32_t in_channels;
    int32_t out_channels;
    int32_t width;
    int32_t height;
    int32_t has_relu;
};
struct StorePush {
    int32_t width;
    int32_t height;
    float scale;
};
struct CompositePush {
    int32_t out_w;
    int32_t out_h;
    float residual_scale;
    int32_t has_residual;
    float residual_uv_scale[2];
    float pad[2];
};
static_assert(sizeof(UploadPush) == 8, "push block must match gpu_upload.comp");
static_assert(sizeof(ConvPush) == 20, "push block must match npu_conv3x3.comp");
static_assert(sizeof(StorePush) == 12, "push block must match gpu_store.comp");
static_assert(sizeof(CompositePush) == 32, "push block must match gpu_composite.comp");

// One convolution layer as weights.bin stores it: half values, [out][in][3][3].
struct Layer {
    uint32_t in_channels = 0;
    uint32_t out_channels = 0;
    bool relu = false;
    size_t offset_bytes = 0;
    size_t bytes = 0;
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

struct Pipeline {
    VkShaderModule shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

struct State {
    std::mutex lock;
    Config cfg;
    std::vector<uint8_t> weights;
    std::vector<Layer> layers;
    std::string reason;

    // Vulkan side (render thread).
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    Pipeline upload;
    Pipeline conv;
    Pipeline store;
    Pipeline composite;
    VkDescriptorSet composite_set = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet upload_set = VK_NULL_HANDLE;
    VkDescriptorSet conv_set[kMaxConvSets] = {};
    VkDescriptorSet store_set = VK_NULL_HANDLE;
    VkSampler linear = VK_NULL_HANDLE;
    Buffer in_buf;
    Buffer act_buf[2];
    Buffer weights_buf;
    uint32_t width = 0;
    uint32_t height = 0;
    bool ok = false;
};

// Set by the MetalFX scaler when this implementation is chosen; the present thread reads it to set the path up before
// any encoding happens.
std::atomic<bool> g_impl_wanted{false};

State& state() {
    static State s;
    return s;
}

uint32_t find_memory_type(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return UINT32_MAX;
}

void destroy_buffer(VkDevice device, Buffer& b) {
    if (b.buffer != VK_NULL_HANDLE) vkDestroyBuffer(device, b.buffer, nullptr);
    if (b.memory != VK_NULL_HANDLE) vkFreeMemory(device, b.memory, nullptr);
    b = Buffer{};
}

bool make_buffer(VkDevice device, VkPhysicalDevice physical, VkDeviceSize size, VkBufferUsageFlags usage,
                 VkMemoryPropertyFlags props, const void* init, size_t init_size, Buffer& out) {
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &ci, nullptr, &out.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, out.buffer, &req);
    const uint32_t type = find_memory_type(physical, req.memoryTypeBits, props);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(device, &ai, nullptr, &out.memory) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(device, out.buffer, out.memory, 0) != VK_SUCCESS) return false;
    out.size = size;
    if (init != nullptr && init_size > 0 && init_size <= size &&
        (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
        void* mapped = nullptr;
        if (vkMapMemory(device, out.memory, 0, size, 0, &mapped) != VK_SUCCESS) return false;
        std::memcpy(mapped, init, init_size);
        // The allocation asks for HOST_COHERENT, so no flush is needed - and the port's Vulkan dispatch does not carry
        // vkFlushMappedMemoryRanges anyway (the link fails without --no-undefined).
        vkUnmapMemory(device, out.memory);
    }
    return true;
}

// Weights for the GPU path: embedded by the build (tools/npu_weights.py --emit-inc) because the Android installer
// extracts only .so files from lib/<abi>/ - a weights.bin placed there never reaches the device. The file path is kept as
// a developer convenience for probe runs.
#if __has_include("gpu_weights.inc")
#include "gpu_weights.inc"
#define CYPORT_GPU_WEIGHTS_EMBEDDED 1
#else
#define CYPORT_GPU_WEIGHTS_EMBEDDED 0
#endif

bool load_weights(State& s) {
#if CYPORT_GPU_WEIGHTS_EMBEDDED
    s.weights.assign(kGpuWeightsBytes, kGpuWeightsBytes + kGpuWeightsBytesCount);
    s.layers.clear();
    for (unsigned i = 0; i < kGpuLayerCount; ++i) {
        Layer layer;
        layer.out_channels = kGpuLayerDescs[i].out_channels;
        layer.in_channels = kGpuLayerDescs[i].in_channels;
        layer.bytes = kGpuLayerDescs[i].bytes;
        layer.relu = i + 1 != kGpuLayerCount;
        s.layers.push_back(layer);
    }
    size_t offset = 0;
    for (auto& layer : s.layers) {
        layer.offset_bytes = offset;
        offset += layer.bytes;
    }
    CYP_LOGI(kTag, "weights: %zu bytes embedded, %zu layer(s)", s.weights.size(), s.layers.size());
    return true;
#else
    const std::string dir = s.cfg.lib_dir.empty() ? std::string() : s.cfg.lib_dir + "/";
    std::ifstream bin(dir + "weights.bin", std::ios::binary);
    if (!bin) {
        s.reason = "no weights.bin next to the libraries";
        return false;
    }
    s.weights.assign(std::istreambuf_iterator<char>(bin), std::istreambuf_iterator<char>());

    std::ifstream json(dir + "weights.bin.json");
    if (!json) {
        s.reason = "weights.bin without its .json sidecar";
        return false;
    }
    std::stringstream text;
    text << json.rdbuf();
    const std::string body = text.str();

    std::vector<std::pair<uint32_t, uint32_t>> shapes;
    size_t pos = 0;
    while ((pos = body.find("\"in_channels\"", pos)) != std::string::npos) {
        const size_t in_colon = body.find(':', pos);
        const size_t out_key = body.find("\"out_channels\"", in_colon);
        if (in_colon == std::string::npos || out_key == std::string::npos) break;
        const uint32_t in_ch = static_cast<uint32_t>(std::strtoul(body.c_str() + in_colon + 1, nullptr, 10));
        const size_t out_colon = body.find(':', out_key);
        const uint32_t out_ch = static_cast<uint32_t>(std::strtoul(body.c_str() + out_colon + 1, nullptr, 10));
        shapes.emplace_back(out_ch, in_ch);
        pos = out_colon + 1;
    }
    if (shapes.empty()) {
        s.reason = "no layer shapes in weights.bin.json";
        return false;
    }

    size_t offset = 0;
    for (size_t i = 0; i < shapes.size(); ++i) {
        Layer layer;
        layer.out_channels = shapes[i].first;
        layer.in_channels = shapes[i].second;
        layer.relu = i + 1 != shapes.size();  // the last layer writes the signed residual
        layer.bytes = static_cast<size_t>(layer.out_channels) * layer.in_channels * 9 * 2;
        layer.offset_bytes = offset;
        if (offset + layer.bytes > s.weights.size()) {
            s.reason = "weights.bin is shorter than its .json describes";
            return false;
        }
        offset += layer.bytes;
        s.layers.push_back(layer);
    }
    if (s.layers.size() > kMaxConvSets) {
        s.reason = "more layers than the descriptor budget";
        return false;
    }
    CYP_LOGI(kTag, "weights: %zu bytes, %zu layer(s)", s.weights.size(), s.layers.size());
    return true;
#endif
}

bool create_pipeline(State& s, const uint32_t* spv, size_t spv_bytes, uint32_t push_size, int buffers, int sampled,
                     int storage_images, Pipeline& out) {
    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = spv_bytes;
    sm.pCode = spv;
    if (vkCreateShaderModule(s.device, &sm, nullptr, &out.shader) != VK_SUCCESS) return false;

    std::vector<VkDescriptorSetLayoutBinding> bindings;
    auto add = [&](VkDescriptorType type) {
        VkDescriptorSetLayoutBinding b{};
        b.binding = static_cast<uint32_t>(bindings.size());
        b.descriptorType = type;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings.push_back(b);
    };
    for (int i = 0; i < sampled; ++i) add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    for (int i = 0; i < buffers; ++i) add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    for (int i = 0; i < storage_images; ++i) add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);

    VkDescriptorSetLayoutCreateInfo dsl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = static_cast<uint32_t>(bindings.size());
    dsl.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(s.device, &dsl, nullptr, &out.set_layout) != VK_SUCCESS) return false;

    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &out.set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(s.device, &pl, nullptr, &out.layout) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cp.stage.module = out.shader;
    cp.stage.pName = "main";
    cp.layout = out.layout;
    return vkCreateComputePipelines(s.device, VK_NULL_HANDLE, 1, &cp, nullptr, &out.pipeline) == VK_SUCCESS;
}

void destroy_pipeline(State& s, Pipeline& p) {
    if (s.device == VK_NULL_HANDLE) return;
    if (p.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(s.device, p.pipeline, nullptr);
    if (p.layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(s.device, p.layout, nullptr);
    if (p.set_layout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(s.device, p.set_layout, nullptr);
    if (p.shader != VK_NULL_HANDLE) vkDestroyShaderModule(s.device, p.shader, nullptr);
    p = Pipeline{};
}

void barrier_buffer(VkCommandBuffer cmd, VkBuffer buffer, VkAccessFlags src, VkAccessFlags dst) {
    VkBufferMemoryBarrier b = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer = buffer;
    b.offset = 0;
    b.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 1, &b, 0, nullptr);
}

void barrier_image(VkCommandBuffer cmd, VkImage image, VkAccessFlags src, VkAccessFlags dst) {
    // The residual image stays in GENERAL: that is the layout the NPU path hands to the composite pass, so this module
    // writes the same layout and npu_pass can consume either producer without a branch.
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
}

void update_buffer(VkDevice device, VkDescriptorSet set, uint32_t binding, VkBuffer buffer, VkDeviceSize size) {
    VkDescriptorBufferInfo info{buffer, 0, size};
    VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

void update_image(VkDevice device, VkDescriptorSet set, uint32_t binding, VkDescriptorType type, VkImageView view,
                  VkSampler sampler, VkImageLayout layout) {
    VkDescriptorImageInfo info{};
    info.sampler = sampler;
    info.imageView = view;
    info.imageLayout = layout;
    VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    write.descriptorType = type;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

// Device-local buffers for the ping-pong; recreated when the frame size changes.
bool ensure_buffers(State& s, uint32_t width, uint32_t height) {
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    const uint64_t capacity = static_cast<uint64_t>(s.width) * s.height;
    if (s.in_buf.buffer != VK_NULL_HANDLE && pixels <= capacity) {
        // The dynamic-resolution scaler moves between sizes every few frames; reuse the larger buffers and just tell the
        // shaders the current size. Allocating per change stalled the GPU and showed up as micro-stutter.
        s.width = width;
        s.height = height;
        return true;
    }
    s.width = width;
    s.height = height;
    // Allocate for the size seen so far rather than the exact current size: the buffers are only ever indexed up to the
    // current width/height, so extra room is free and saves a reallocation on the next resolution step.
    const uint32_t cap_w = width;
    const uint32_t cap_h = height;
    destroy_buffer(s.device, s.in_buf);
    destroy_buffer(s.device, s.act_buf[0]);
    destroy_buffer(s.device, s.act_buf[1]);
    const VkDeviceSize in_bytes = static_cast<VkDeviceSize>(cap_w) * cap_h * 4 * 2;
    const VkDeviceSize act_bytes = static_cast<VkDeviceSize>(cap_w) * cap_h * 16 * 2;
    const VkMemoryPropertyFlags local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (!make_buffer(s.device, s.physical, in_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, local, nullptr, 0, s.in_buf))
        return false;
    for (auto& b : s.act_buf) {
        if (!make_buffer(s.device, s.physical, act_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, local, nullptr, 0, b))
            return false;
    }
    s.width = width;
    s.height = height;
    CYP_LOGI(kTag, "activation buffers %ux%u: in %llu B, activation %llu B each", width, height,
             static_cast<unsigned long long>(in_bytes), static_cast<unsigned long long>(act_bytes));
    return true;
}

}  // namespace

void set_wanted(bool wanted) {
    g_impl_wanted.store(wanted, std::memory_order_relaxed);
}

void configure(const Config& cfg) {
    State& s = state();
    std::lock_guard<std::mutex> guard(s.lock);
    s.cfg = cfg;
    s.weights.clear();
    s.layers.clear();
    s.reason.clear();
    if (!cfg.enabled) {
        s.reason = "disabled by config";
        return;
    }
    if (load_weights(s)) {
        CYP_LOGI(kTag, "configured: %zu layer(s), weights read from %s", s.layers.size(),
                 cfg.lib_dir.empty() ? "the libraries directory" : cfg.lib_dir.c_str());
    } else {
        CYP_LOGW(kTag, "GPU upscaler unavailable: %s", s.reason.c_str());
    }
}

void configure_from_environment(bool enable) {
    Config cfg;
    cfg.enabled = enable || [] {
        const char* flag = ::getenv("CYPORT_GPU_UPSCALE");
        return flag && flag[0] && flag[0] != '0';
    }();
    Dl_info info = {};
    if (::dladdr(reinterpret_cast<void*>(&configure_from_environment), &info) && info.dli_fname) {
        const std::string path(info.dli_fname);
        const size_t slash = path.rfind('/');
        if (slash != std::string::npos) cfg.lib_dir = path.substr(0, slash);
    }
    configure(cfg);
}

bool configured() {
    State& s = state();
    std::lock_guard<std::mutex> guard(s.lock);
    return s.cfg.enabled && !s.layers.empty();
}

bool impl_wanted() {
    return g_impl_wanted.load(std::memory_order_relaxed);
}

bool available() {
    State& s = state();
    std::lock_guard<std::mutex> guard(s.lock);
    return s.ok;
}

std::string status_text() {
    State& s = state();
    std::lock_guard<std::mutex> guard(s.lock);
    if (!s.cfg.enabled) return "disabled by config";
    if (!s.reason.empty()) return "unavailable: " + s.reason;
    if (!s.ok) return "configured, pipelines not created yet";
    char buffer[128];
    std::snprintf(buffer, sizeof(buffer), "ready: %zu layer(s), Adreno compute, %ux%u", s.layers.size(), s.width,
                  s.height);
    return buffer;
}

bool ensure(VkDevice device, VkPhysicalDevice physical) {
    State& s = state();
    std::lock_guard<std::mutex> guard(s.lock);
    if (!s.cfg.enabled || s.layers.empty()) return false;
    if (s.ok && s.device == device) return true;
    destroy();
    s.device = device;
    s.physical = physical;

    const auto pfn_create_sampler =
        reinterpret_cast<PFN_vkCreateSampler>(vkGetDeviceProcAddr(s.device, "vkCreateSampler"));
    CYP_LOGI(kTag, "vkCreateSampler: global %p, device proc %p", reinterpret_cast<void*>(vkCreateSampler),
             reinterpret_cast<void*>(pfn_create_sampler));
    if (pfn_create_sampler == nullptr) {
        s.reason = "vkCreateSampler is not provided by the device";
        destroy();
        return false;
    }
    VkSamplerCreateInfo sampler_info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.maxLod = 1.0f;
    if (pfn_create_sampler(s.device, &sampler_info, nullptr, &s.linear) != VK_SUCCESS) {
        s.reason = "sampler creation failed";
        destroy();
        return false;
    }

    const bool pipelines =
        create_pipeline(s, kUploadSpv, sizeof(kUploadSpv), sizeof(UploadPush), 1, 1, 0, s.upload) &&
        create_pipeline(s, kConvSpv, sizeof(kConvSpv), sizeof(ConvPush), 2, 0, 0, s.conv) &&
        create_pipeline(s, kStoreSpv, sizeof(kStoreSpv), sizeof(StorePush), 1, 0, 1, s.store) &&
        create_pipeline(s, kCompositeSpv, sizeof(kCompositeSpv), sizeof(CompositePush), 0, 2, 1, s.composite);
    if (!pipelines) {
        s.reason = "pipeline creation failed";
        destroy();
        return false;
    }

    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, static_cast<uint32_t>(2 + 3 * s.layers.size())},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2},
    };
    VkDescriptorPoolCreateInfo dp = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = static_cast<uint32_t>(3 + s.layers.size());
    dp.poolSizeCount = 3;
    dp.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(s.device, &dp, nullptr, &s.pool) != VK_SUCCESS) {
        s.reason = "descriptor pool creation failed";
        destroy();
        return false;
    }
    auto allocate = [&](const Pipeline& p, VkDescriptorSet& set) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = s.pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &p.set_layout;
        return vkAllocateDescriptorSets(s.device, &ai, &set) == VK_SUCCESS;
    };
    if (!allocate(s.upload, s.upload_set) || !allocate(s.store, s.store_set) ||
        !allocate(s.composite, s.composite_set)) {
        s.reason = "descriptor set allocation failed";
        destroy();
        return false;
    }
    for (size_t i = 0; i < s.layers.size(); ++i) {
        if (!allocate(s.conv, s.conv_set[i])) {
            s.reason = "descriptor set allocation failed";
            destroy();
            return false;
        }
    }

    // The weights never change at runtime: upload them once into a host-visible buffer the dispatches bind.
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!make_buffer(s.device, s.physical, s.weights.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host,
                     s.weights.data(), s.weights.size(), s.weights_buf)) {
        s.reason = "weight buffer upload failed";
        destroy();
        return false;
    }

    s.ok = true;
    s.reason.clear();
    CYP_LOGI(kTag, "ready: %zu layer(s), %zu weights bytes", s.layers.size(), s.weights.size());
    return true;
}

void destroy() {
    State& s = state();
    if (s.device == VK_NULL_HANDLE) return;
    destroy_pipeline(s, s.upload);
    destroy_pipeline(s, s.conv);
    destroy_pipeline(s, s.store);
    destroy_pipeline(s, s.composite);
    if (s.pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(s.device, s.pool, nullptr);
    if (s.linear != VK_NULL_HANDLE) vkDestroySampler(s.device, s.linear, nullptr);
    destroy_buffer(s.device, s.in_buf);
    destroy_buffer(s.device, s.act_buf[0]);
    destroy_buffer(s.device, s.act_buf[1]);
    destroy_buffer(s.device, s.weights_buf);
    s.pool = VK_NULL_HANDLE;
    s.upload_set = VK_NULL_HANDLE;
    s.store_set = VK_NULL_HANDLE;
    s.composite_set = VK_NULL_HANDLE;
    for (auto& set : s.conv_set) set = VK_NULL_HANDLE;
    s.linear = VK_NULL_HANDLE;
    s.width = s.height = 0;
    s.ok = false;
    s.device = VK_NULL_HANDLE;
}

bool record(VkCommandBuffer cmd, const Frame& frame) {
    State& s = state();
    if (!s.ok || cmd == VK_NULL_HANDLE || frame.color_view == VK_NULL_HANDLE || frame.residual_view == VK_NULL_HANDLE) {
        return false;
    }
    if (!ensure_buffers(s, frame.color_w, frame.color_h)) return false;

    // Upload: colour image -> half buffer. The caller keeps the colour image in SHADER_READ_ONLY_OPTIMAL around this.
    update_image(s.device, s.upload_set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, frame.color_view, s.linear,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    update_buffer(s.device, s.upload_set, 1, s.in_buf.buffer, s.in_buf.size);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.upload.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.upload.layout, 0, 1, &s.upload_set, 0, nullptr);
    UploadPush up{static_cast<int32_t>(frame.color_w), static_cast<int32_t>(frame.color_h)};
    vkCmdPushConstants(cmd, s.upload.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(up), &up);
    vkCmdDispatch(cmd, (frame.color_w + 7) / 8, (frame.color_h + 7) / 8, 1);
    barrier_buffer(cmd, s.in_buf.buffer, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    // The layer chain: in_buf -> act0 -> act1 -> ... and the last output is what the store pass reads.
    VkBuffer current = s.in_buf.buffer;
    VkDeviceSize current_size = s.in_buf.size;
    uint32_t current_channels = 4;
    for (size_t i = 0; i < s.layers.size(); ++i) {
        const Layer& layer = s.layers[i];
        VkBuffer out = (current == s.act_buf[0].buffer) ? s.act_buf[1].buffer : s.act_buf[0].buffer;
        const VkDeviceSize out_size = (out == s.act_buf[0].buffer) ? s.act_buf[0].size : s.act_buf[1].size;
        update_buffer(s.device, s.conv_set[i], 0, current, current_size);
        // The weights buffer holds every layer's weights: bind the layer's slice through a range offset.
        VkDescriptorBufferInfo winfo{s.weights_buf.buffer, layer.offset_bytes, layer.bytes};
        VkWriteDescriptorSet wwrite = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wwrite.dstSet = s.conv_set[i];
        wwrite.dstBinding = 1;
        wwrite.descriptorCount = 1;
        wwrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wwrite.pBufferInfo = &winfo;
        vkUpdateDescriptorSets(s.device, 1, &wwrite, 0, nullptr);
        update_buffer(s.device, s.conv_set[i], 2, out, out_size);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.conv.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.conv.layout, 0, 1, &s.conv_set[i], 0, nullptr);
        ConvPush cp{static_cast<int32_t>(layer.in_channels), static_cast<int32_t>(layer.out_channels),
                    static_cast<int32_t>(frame.color_w), static_cast<int32_t>(frame.color_h),
                    layer.relu ? 1 : 0};
        vkCmdPushConstants(cmd, s.conv.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cp), &cp);
        vkCmdDispatch(cmd, (frame.color_w + 7) / 8, (frame.color_h + 7) / 8, 1);
        barrier_buffer(cmd, out, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        current = out;
        current_size = out_size;
        current_channels = layer.out_channels;
    }
    (void)current_channels;

    // Store: last activation -> the residual image the composite pass reads.
    update_buffer(s.device, s.store_set, 0, current, current_size);
    VkDescriptorImageInfo rinfo{};
    rinfo.imageView = frame.residual_view;
    rinfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet rwrite = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    rwrite.dstSet = s.store_set;
    rwrite.dstBinding = 1;
    rwrite.descriptorCount = 1;
    rwrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    rwrite.pImageInfo = &rinfo;
    vkUpdateDescriptorSets(s.device, 1, &rwrite, 0, nullptr);
    barrier_image(cmd, frame.residual_image, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.store.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.store.layout, 0, 1, &s.store_set, 0, nullptr);
    StorePush sp{static_cast<int32_t>(frame.color_w), static_cast<int32_t>(frame.color_h), frame.residual_scale};
    vkCmdPushConstants(cmd, s.store.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp), &sp);
    vkCmdDispatch(cmd, (frame.color_w + 7) / 8, (frame.color_h + 7) / 8, 1);
    barrier_image(cmd, frame.residual_image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    return true;
}

bool composite(VkCommandBuffer cmd, VkDevice device, const Composite& frame) {
    State& s = state();
    if (!s.ok || cmd == VK_NULL_HANDLE || device != s.device || frame.color_view == VK_NULL_HANDLE ||
        frame.residual_view == VK_NULL_HANDLE || frame.output_view == VK_NULL_HANDLE) {
        return false;
    }

    VkDescriptorImageInfo color{};
    color.sampler = s.linear;
    color.imageView = frame.color_view;
    color.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo residual{};
    residual.sampler = s.linear;
    residual.imageView = frame.residual_view;
    residual.imageLayout = VK_IMAGE_LAYOUT_GENERAL;  // the store pass leaves it there
    VkDescriptorImageInfo output{};
    output.imageView = frame.output_view;
    output.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet writes[3] = {};
    for (int i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.composite_set;
        writes[i].dstBinding = static_cast<uint32_t>(i);
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &color;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &residual;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[2].pImageInfo = &output;
    vkUpdateDescriptorSets(s.device, 3, writes, 0, nullptr);

    barrier_image(cmd, frame.output_image, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.composite.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.composite.layout, 0, 1, &s.composite_set, 0, nullptr);
    const float uv_scale_x = frame.residual_alloc_w > 0
                                 ? static_cast<float>(frame.residual_written_w) / static_cast<float>(frame.residual_alloc_w)
                                 : 1.0f;
    const float uv_scale_y = frame.residual_alloc_h > 0
                                 ? static_cast<float>(frame.residual_written_h) / static_cast<float>(frame.residual_alloc_h)
                                 : 1.0f;
    CompositePush push{static_cast<int32_t>(frame.output_w), static_cast<int32_t>(frame.output_h),
                       frame.residual_scale, frame.has_residual ? 1 : 0, {uv_scale_x, uv_scale_y}, {0.0f, 0.0f}};
    vkCmdPushConstants(cmd, s.composite.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (frame.output_w + 7) / 8, (frame.output_h + 7) / 8, 1);
    barrier_image(cmd, frame.output_image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    return true;
}

}  // namespace cyport::gfx::metal::gpu_upscale

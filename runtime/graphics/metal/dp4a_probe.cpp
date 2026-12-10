#include "dp4a_probe.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include "../../core/logger.hpp"

namespace cyport::gfx::metal::dp4a {
namespace {

constexpr const char* kTag = "DP4A";
constexpr uint32_t kElements = 16'384;
constexpr uint32_t kWorkgroup = 64;
constexpr uint32_t kTaps = 16;
constexpr VkDeviceSize kBytes = kElements * sizeof(int32_t);
static_assert((kElements & (kElements - 1)) == 0 && kElements % kWorkgroup == 0);

const uint32_t kProbeSpv[] = {
#include "shaders/dp4a_probe.spv.inc"
};

struct Buffer {
    VkBuffer handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct Probe {
    explicit Probe(vk::VkContext& ctx) : vkctx(ctx), device(ctx.device()) {}
    ~Probe() {
        // A timed-out command may still reference these objects. Leave them owned by the VkDevice instead of
        // destroying live resources or blocking the optional startup probe indefinitely.
        if (pending) return;
        if (fence) vkDestroyFence(device, fence, nullptr);
        if (queries) vkDestroyQueryPool(device, queries, nullptr);
        if (commands) vkDestroyCommandPool(device, commands, nullptr);
        if (descriptors) vkDestroyDescriptorPool(device, descriptors, nullptr);
        for (const auto& b : buffers) {
            if (b.handle) vkDestroyBuffer(device, b.handle, nullptr);
            if (b.memory) vkFreeMemory(device, b.memory, nullptr);
        }
        for (auto p : pipelines) if (p) vkDestroyPipeline(device, p, nullptr);
        if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
        if (set_layout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
        if (shader) vkDestroyShaderModule(device, shader, nullptr);
    }

    vk::VkContext& vkctx;
    VkDevice device;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkCommandPool commands = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkQueryPool queries = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::array<Buffer, 3> buffers{};
    std::array<VkPipeline, 2> pipelines{};
    uint32_t timestamp_bits = 0;
    double timestamp_period = 0;
    bool pending = false;

    bool make_buffer(Buffer& b, const VkPhysicalDeviceMemoryProperties& properties) {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = kBytes;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (vkCreateBuffer(device, &info, nullptr, &b.handle) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, b.handle, &req);
        constexpr auto coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u << i)) || (properties.memoryTypes[i].propertyFlags & coherent) != coherent)
                continue;
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = i;
            return vkAllocateMemory(device, &alloc, nullptr, &b.memory) == VK_SUCCESS &&
                   vkBindBufferMemory(device, b.handle, b.memory, 0) == VK_SUCCESS;
        }
        return false;
    }

    bool setup(VkPhysicalDevice physical, uint32_t family) {
        VkShaderModuleCreateInfo sm{};
        sm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        sm.codeSize = sizeof(kProbeSpv);
        sm.pCode = kProbeSpv;
        if (vkCreateShaderModule(device, &sm, nullptr, &shader) != VK_SUCCESS) return false;
        VkDescriptorSetLayoutBinding bindings[3] = {};
        for (uint32_t i = 0; i < 3; ++i) {
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        VkDescriptorSetLayoutCreateInfo ds{};
        ds.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ds.bindingCount = 3;
        ds.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(device, &ds, nullptr, &set_layout) != VK_SUCCESS) return false;
        VkPipelineLayoutCreateInfo pl{};
        pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout;
        if (vkCreatePipelineLayout(device, &pl, nullptr, &layout) != VK_SUCCESS) return false;
        const VkSpecializationMapEntry spec_entry{0, 0, sizeof(uint32_t)};
        for (uint32_t mode = 0; mode < pipelines.size(); ++mode) {
            const VkSpecializationInfo spec{1, &spec_entry, sizeof(mode), &mode};
            VkComputePipelineCreateInfo cp{};
            cp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cp.stage.module = shader;
            cp.stage.pName = "main";
            cp.stage.pSpecializationInfo = &spec;
            cp.layout = layout;
            if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cp, nullptr, &pipelines[mode]) != VK_SUCCESS)
                return false;
        }
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        for (auto& b : buffers) if (!make_buffer(b, memory)) return false;
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
        VkDescriptorPoolCreateInfo dp{};
        dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dp.maxSets = 1;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &size;
        if (vkCreateDescriptorPool(device, &dp, nullptr, &descriptors) != VK_SUCCESS) return false;
        VkDescriptorSetAllocateInfo da{};
        da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        da.descriptorPool = descriptors;
        da.descriptorSetCount = 1;
        da.pSetLayouts = &set_layout;
        if (vkAllocateDescriptorSets(device, &da, &set) != VK_SUCCESS) return false;
        VkDescriptorBufferInfo infos[3]{};
        VkWriteDescriptorSet writes[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            infos[i] = {buffers[i].handle, 0, kBytes};
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
        VkCommandPoolCreateInfo pool{};
        pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool.queueFamilyIndex = family;
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(device, &pool, nullptr, &commands) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ca{};
        ca.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ca.commandPool = commands;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &ca, &cmd) != VK_SUCCESS) return false;
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(device, &fi, nullptr, &fence) != VK_SUCCESS) return false;
        if (timestamp_bits > 0 && timestamp_bits <= 64 && timestamp_period > 0) {
            VkQueryPoolCreateInfo qi{};
            qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = 2;
            if (vkCreateQueryPool(device, &qi, nullptr, &queries) != VK_SUCCESS) queries = VK_NULL_HANDLE;
        }
        return true;
    }

    bool transfer(unsigned index, void* data, bool upload) const {
        void* ptr = nullptr;
        if (vkMapMemory(device, buffers[index].memory, 0, kBytes, 0, &ptr) != VK_SUCCESS) return false;
        if (upload) std::memcpy(ptr, data, kBytes);
        else std::memcpy(data, ptr, kBytes);
        vkUnmapMemory(device, buffers[index].memory);
        return true;
    }

    bool dispatch(unsigned mode, double& elapsed_ms) {
        elapsed_ms = 0;
        if (vkResetFences(device, 1, &fence) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return false;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[mode]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        if (queries) {
            vkCmdResetQueryPool(cmd, queries, 0, 2);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
        }
        vkCmdDispatch(cmd, kElements / kWorkgroup, 1, 1);
        if (queries) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
        VkMemoryBarrier host{};
        host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        host.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host,
                             0, nullptr, 0, nullptr);
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        {
            std::lock_guard lock(vkctx.queue_mutex());
            if (vkQueueSubmit(vkctx.graphics_queue(), 1, &submit, fence) != VK_SUCCESS) return false;
        }
        pending = true;
        const VkResult waited = vkWaitForFences(device, 1, &fence, VK_TRUE, 2'000'000'000ull);
        if (waited != VK_SUCCESS) return false;
        pending = false;
        if (queries) {
            uint64_t ticks[2]{};
            if (vkGetQueryPoolResults(device, queries, 0, 2, sizeof(ticks), ticks, sizeof(uint64_t),
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                const uint64_t mask = timestamp_bits == 64 ? UINT64_MAX : (uint64_t{1} << timestamp_bits) - 1;
                elapsed_ms = static_cast<double>((ticks[1] - ticks[0]) & mask) * timestamp_period * 1e-6;
            }
        }
        return true;
    }
};

uint32_t next_word(uint32_t& x) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

int32_t cpu_dot(uint32_t a, uint32_t b) {
    int32_t dot = 0;
    const auto decode = [](uint32_t x) { return static_cast<int32_t>((x & 0xffu) ^ 0x80u) - 128; };
    for (unsigned i = 0; i < 4; ++i) {
        dot += decode(a) * decode(b);
        a >>= 8;
        b >>= 8;
    }
    return dot;
}

}  // namespace

bool run_check(vk::VkContext& ctx) {
    const VkPhysicalDevice physical = ctx.physical_device();
    if (!ctx.device() || !physical || !ctx.graphics_queue()) return false;
    if (!ctx.shader_integer_dot_product_enabled()) {
        CYP_LOGI(kTag, "probe requires enabled shaderIntegerDotProduct on Vulkan 1.3");
        return false;
    }
    const uint32_t family = ctx.graphics_queue_family();
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    if (family >= count || !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) return false;
    VkPhysicalDeviceShaderIntegerDotProductProperties dp{};
    dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &dp;
    vkGetPhysicalDeviceProperties2(physical, &properties);
    CYP_LOGI(kTag, "driver claims hardware acceleration for packed signed=%u unsigned=%u mixed=%u",
             dp.integerDotProduct4x8BitPackedSignedAccelerated, dp.integerDotProduct4x8BitPackedUnsignedAccelerated,
             dp.integerDotProduct4x8BitPackedMixedSignednessAccelerated);

    Probe probe(ctx);
    probe.timestamp_bits = families[family].timestampValidBits;
    probe.timestamp_period = properties.properties.limits.timestampPeriod;
    if (!probe.setup(physical, family)) {
        CYP_LOGW(kTag, "probe setup failed: no compatible pipeline or host-visible coherent buffers");
        return false;
    }
    std::vector<uint32_t> a(kElements), b(kElements);
    std::vector<int32_t> expected(kElements), got(kElements);
    uint32_t rng = 0x54c2a037u;
    for (uint32_t i = 0; i < kElements; ++i) {
        a[i] = next_word(rng);
        b[i] = next_word(rng);
    }
    for (uint32_t i = 0; i < kElements; ++i) {
        int32_t sum = 0;
        for (uint32_t tap = 0; tap < kTaps; ++tap) {
            const uint32_t j = (i + tap * 4051u) & (kElements - 1);
            sum += cpu_dot(a[j], b[j]);
        }
        expected[i] = sum;
    }
    if (!probe.transfer(0, a.data(), true) || !probe.transfer(1, b.data(), true)) return false;
    for (unsigned mode : {0u, 1u}) {
        // Poison the output before each correctness pass so an unwritten result cannot look like the previous pass.
        std::fill(got.begin(), got.end(), INT32_MIN);
        double ignored;
        if (!probe.transfer(2, got.data(), true) || !probe.dispatch(mode, ignored) ||
            !probe.transfer(2, got.data(), false)) {
            CYP_LOGW(kTag, "%s dispatch/readback failed", mode ? "packed" : "scalar");
            return false;
        }
        const auto mismatch = std::mismatch(expected.begin(), expected.end(), got.begin());
        if (mismatch.first != expected.end()) {
            CYP_LOGW(kTag, "%s mismatch at %zu: got %d expected %d", mode ? "packed" : "scalar",
                     static_cast<size_t>(mismatch.first - expected.begin()), *mismatch.second, *mismatch.first);
            return false;
        }
    }
    CYP_LOGI(kTag, "GPU dotPacked4x8EXT: PASS (packed and scalar both match CPU, %u outputs x %u dots)", kElements, kTaps);
    if (!probe.queries) {
        CYP_LOGI(kTag, "GPU timestamps unavailable; corrected output only, no throughput result");
        return true;
    }
    std::array<std::vector<double>, 2> ms;
    for (unsigned mode : {0u, 1u, 1u, 0u, 1u, 0u, 0u, 1u, 0u, 1u, 1u, 0u, 1u, 0u, 0u, 1u}) {
        double elapsed;
        if (!probe.dispatch(mode, elapsed) || elapsed <= 0) {
            CYP_LOGW(kTag, "GPU timing incomplete; no throughput result");
            return true;
        }
        ms[mode].push_back(elapsed);
    }
    for (auto& samples : ms) std::sort(samples.begin(), samples.end());
    const auto median = [](const auto& samples) { return (samples[3] + samples[4]) * .5; };
    CYP_LOGI(kTag, "GPU-only kernel median (8 per path): scalar %.3f ms, packed %.3f ms, scalar/packed %.2fx; "
                  "max %.3f/%.3f ms. Synthetic dot workload, not game FPS.",
             median(ms[0]), median(ms[1]), median(ms[0]) / median(ms[1]), ms[0].back(), ms[1].back());
    return true;
}

}  // namespace cyport::gfx::metal::dp4a

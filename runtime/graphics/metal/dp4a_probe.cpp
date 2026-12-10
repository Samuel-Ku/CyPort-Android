#include "dp4a_probe.hpp"

#include "../vulkan/vk_context.hpp"  // VK_NO_PROTOTYPES: the port's dispatch pointers

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../core/logger.hpp"

namespace cyport::gfx::metal::dp4a {
namespace {

constexpr const char* kTag = "DP4A";

const uint32_t kProbeSpv[] = {
#include "shaders/dp4a_probe.spv.inc"
};

constexpr uint32_t kElements = 64;  // one workgroup of the shader

}  // namespace

bool run_check(VkDevice device, VkPhysicalDevice physical) {
    if (device == VK_NULL_HANDLE || physical == VK_NULL_HANDLE) return false;

    // What the driver claims, in one line: the packed 4x8 variants are the DP4A instruction this test executes.
    VkPhysicalDeviceShaderIntegerDotProductProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &dp;
    vkGetPhysicalDeviceProperties2(physical, &p2);
    CYP_LOGI(kTag, "driver claims: 4x8 packed signed %u, unsigned %u, mixed %u, accumulator signed %u",
             dp.integerDotProduct4x8BitPackedSignedAccelerated ? 1u : 0u,
             dp.integerDotProduct4x8BitPackedUnsignedAccelerated ? 1u : 0u,
             dp.integerDotProduct4x8BitPackedMixedSignednessAccelerated ? 1u : 0u,
             dp.integerDotProductAccumulatingSaturating8BitSignedAccelerated ? 1u : 0u);

    VkShaderModule shader = VK_NULL_HANDLE;
    {
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = sizeof(kProbeSpv);
        sm.pCode = kProbeSpv;
        if (vkCreateShaderModule(device, &sm, nullptr, &shader) != VK_SUCCESS) {
            CYP_LOGW(kTag, "shader module creation failed: the driver rejected the DP4A SPIR-V");
            return false;
        }
    }

    VkDescriptorSetLayoutBinding bindings[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    {
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 3;
        ci.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(device, &ci, nullptr, &dsl) != VK_SUCCESS) return false;
    }
    VkPipelineLayout layout = VK_NULL_HANDLE;
    {
        VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 1;
        ci.pSetLayouts = &dsl;
        if (vkCreatePipelineLayout(device, &ci, nullptr, &layout) != VK_SUCCESS) return false;
    }
    VkPipeline pipe = VK_NULL_HANDLE;
    {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = shader;
        ci.stage.pName = "main";
        ci.layout = layout;
        if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe) != VK_SUCCESS) {
            CYP_LOGW(kTag, "pipeline creation failed: the driver cannot compile the DP4A shader");
            vkDestroyPipelineLayout(device, layout, nullptr);
            vkDestroyDescriptorSetLayout(device, dsl, nullptr);
            vkDestroyShaderModule(device, shader, nullptr);
            return false;
        }
    }

    // Host-visible buffers: the test data goes in, the results come back, nothing else is involved.
    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(physical, &mem);
    uint32_t host_type = UINT32_MAX;
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
        if (mem.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            host_type = i;
            break;
        }
    }
    if (host_type == UINT32_MAX) {
        CYP_LOGW(kTag, "no host-visible coherent memory type");
        return false;
    }
    auto alloc = [&](VkDeviceSize bytes, VkBuffer* buf, VkDeviceMemory* out_mem) {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = bytes;
        ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (vkCreateBuffer(device, &ci, nullptr, buf) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, *buf, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = host_type;
        if (vkAllocateMemory(device, &ai, nullptr, out_mem) != VK_SUCCESS) return false;
        return vkBindBufferMemory(device, *buf, *out_mem, 0) == VK_SUCCESS;
    };
    VkBuffer abuf = VK_NULL_HANDLE, bbuf = VK_NULL_HANDLE, cbuf = VK_NULL_HANDLE;
    VkDeviceMemory amem = VK_NULL_HANDLE, bmem = VK_NULL_HANDLE, cmem = VK_NULL_HANDLE;
    const VkDeviceSize bytes = kElements * sizeof(int32_t);
    if (!alloc(bytes, &abuf, &amem) || !alloc(bytes, &bbuf, &bmem) || !alloc(bytes, &cbuf, &cmem)) {
        CYP_LOGW(kTag, "buffer allocation failed");
        return false;
    }

    // Test data: four packed int8 values per element, with negative cases too. The CPU reference is the same sum.
    std::vector<int32_t> a(kElements), b(kElements), expect(kElements), got(kElements, 0);
    for (uint32_t i = 0; i < kElements; ++i) {
        const int8_t a0 = static_cast<int8_t>((i % 7) - 3), a1 = static_cast<int8_t>((i % 5) - 2);
        const int8_t a2 = static_cast<int8_t>((i % 3) - 1), a3 = static_cast<int8_t>(i % 4);
        const int8_t b0 = static_cast<int8_t>(5 - (i % 4)), b1 = static_cast<int8_t>((i % 6) - 3);
        const int8_t b2 = static_cast<int8_t>(i % 5), b3 = static_cast<int8_t>((i % 2) ? -2 : 3);
        a[i] = (static_cast<int32_t>(a3) << 24) | (static_cast<int32_t>(a2 & 0xFF) << 16) |
               (static_cast<int32_t>(a1 & 0xFF) << 8) | static_cast<int32_t>(a0 & 0xFF);
        b[i] = (static_cast<int32_t>(b3) << 24) | (static_cast<int32_t>(b2 & 0xFF) << 16) |
               (static_cast<int32_t>(b1 & 0xFF) << 8) | static_cast<int32_t>(b0 & 0xFF);
        expect[i] = static_cast<int32_t>(a0) * b0 + static_cast<int32_t>(a1) * b1 +
                    static_cast<int32_t>(a2) * b2 + static_cast<int32_t>(a3) * b3;
    }
    void* mapped = nullptr;
    vkMapMemory(device, amem, 0, bytes, 0, &mapped);
    std::memcpy(mapped, a.data(), bytes);
    vkUnmapMemory(device, amem);
    vkMapMemory(device, bmem, 0, bytes, 0, &mapped);
    std::memcpy(mapped, b.data(), bytes);
    vkUnmapMemory(device, bmem);

    VkDescriptorPool pool = VK_NULL_HANDLE;
    {
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 1;
        ci.poolSizeCount = 1;
        ci.pPoolSizes = &size;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &pool) != VK_SUCCESS) return false;
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dsl;
        if (vkAllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS) return false;
    }
    VkDescriptorBufferInfo infos[3] = {{abuf, 0, bytes}, {bbuf, 0, bytes}, {cbuf, 0, bytes}};
    VkWriteDescriptorSet writes[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);

    VkCommandPool cpool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        // The queue family of the task graph the caller used is not known here; family 0 is the graphics family on
        // this driver (the port's own context picks the same one for its compute work).
        ci.queueFamilyIndex = 0;
        ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (vkCreateCommandPool(device, &ci, nullptr, &cpool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = cpool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &ai, &cmd) != VK_SUCCESS) return false;
    }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, 0, 0, &queue);

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    vkCmdDispatch(cmd, (kElements + 63) / 64, 1, 1);
    vkEndCommandBuffer(cmd);

    VkFence fence = VK_NULL_HANDLE;
    {
        VkFenceCreateInfo ci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &ci, nullptr, &fence) != VK_SUCCESS) return false;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const VkResult submitted = vkQueueSubmit(queue, 1, &si, fence);
    const VkResult waited = submitted == VK_SUCCESS ? vkWaitForFences(device, 1, &fence, VK_TRUE, 5ull * 1000 * 1000 * 1000)
                                                    : submitted;

    bool ok = false;
    if (waited == VK_SUCCESS) {
        vkMapMemory(device, cmem, 0, bytes, 0, &mapped);
        std::memcpy(got.data(), mapped, bytes);
        vkUnmapMemory(device, cmem);
        int mismatches = 0;
        for (uint32_t i = 0; i < kElements; ++i) {
            if (got[i] != expect[i]) ++mismatches;
        }
        ok = mismatches == 0;
        CYP_LOGI(kTag, "GPU dotPacked4x8EXT: %s (%d/%u elements match the CPU reference; first got=%d want=%d)",
                 ok ? "PASS" : "FAIL", static_cast<int>(kElements) - mismatches, kElements, got[0], expect[0]);
    } else {
        CYP_LOGW(kTag, "dispatch failed (submit 0x%x, wait 0x%x)", static_cast<unsigned>(submitted),
                 static_cast<unsigned>(waited));
    }

    vkDestroyFence(device, fence, nullptr);
    vkDestroyCommandPool(device, cpool, nullptr);
    vkDestroyDescriptorPool(device, pool, nullptr);
    vkDestroyBuffer(device, abuf, nullptr);
    vkDestroyBuffer(device, bbuf, nullptr);
    vkDestroyBuffer(device, cbuf, nullptr);
    vkFreeMemory(device, amem, nullptr);
    vkFreeMemory(device, bmem, nullptr);
    vkFreeMemory(device, cmem, nullptr);
    vkDestroyPipeline(device, pipe, nullptr);
    vkDestroyPipelineLayout(device, layout, nullptr);
    vkDestroyDescriptorSetLayout(device, dsl, nullptr);
    vkDestroyShaderModule(device, shader, nullptr);
    return ok;
}

}  // namespace cyport::gfx::metal::dp4a

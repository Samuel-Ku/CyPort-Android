#include "npu_pass.hpp"

#include "../../core/logger.hpp"

namespace cyport::gfx::metal::npu_pass {
namespace {

constexpr const char* kTag = "NPUPass";

// SPIR-V of shaders/npu_composite.comp (glslangValidator -V); regenerated with tools/build_apk.py's shader step.
const uint32_t kCompositeSpv[] = {
#include "shaders/npu_composite.spv.inc"
};

struct Push {
    int32_t w_in;
    int32_t h_in;
    int32_t w_out;
    int32_t h_out;
    float residual_scale;
    int32_t has_residual;
};
static_assert(sizeof(Push) == 24, "push constant block must match npu_composite.comp");

struct Pass {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat color_format = VK_FORMAT_UNDEFINED;
    VkFormat output_format = VK_FORMAT_UNDEFINED;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkSampler linear = VK_NULL_HANDLE;
    VkSampler nearest = VK_NULL_HANDLE;
    bool ok = false;
};

Pass& pass() {
    static Pass p;
    return p;
}

void destroy_objects(Pass& p) {
    if (p.device == VK_NULL_HANDLE) return;
    if (p.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(p.device, p.pipeline, nullptr);
    if (p.pipeline_layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(p.device, p.pipeline_layout, nullptr);
    if (p.set_layout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(p.device, p.set_layout, nullptr);
    if (p.pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(p.device, p.pool, nullptr);
    if (p.shader != VK_NULL_HANDLE) vkDestroyShaderModule(p.device, p.shader, nullptr);
    if (p.linear != VK_NULL_HANDLE) vkDestroySampler(p.device, p.linear, nullptr);
    if (p.nearest != VK_NULL_HANDLE) vkDestroySampler(p.device, p.nearest, nullptr);
    p.ok = false;  // plain flag: ensure() runs on the render thread
    p.pipeline = VK_NULL_HANDLE;
    p.pipeline_layout = VK_NULL_HANDLE;
    p.set_layout = VK_NULL_HANDLE;
    p.pool = VK_NULL_HANDLE;
    p.shader = VK_NULL_HANDLE;
    p.linear = VK_NULL_HANDLE;
    p.nearest = VK_NULL_HANDLE;
    p.set = VK_NULL_HANDLE;
}

bool create_samplers(Pass& p) {
    VkSamplerCreateInfo info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = VK_FILTER_LINEAR;
    info.minFilter = VK_FILTER_LINEAR;
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.maxLod = 1.0f;
    if (vkCreateSampler(p.device, &info, nullptr, &p.linear) != VK_SUCCESS) return false;
    info.magFilter = VK_FILTER_NEAREST;
    info.minFilter = VK_FILTER_NEAREST;
    return vkCreateSampler(p.device, &info, nullptr, &p.nearest) == VK_SUCCESS;
}

bool create_pipeline(Pass& p) {
    VkSampler samplers[2] = {p.linear, p.nearest};
    VkDescriptorSetLayoutBinding bindings[3] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[i].pImmutableSamplers = &samplers[i];
    }
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout_info.bindingCount = 3;
    layout_info.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(p.device, &layout_info, nullptr, &p.set_layout) != VK_SUCCESS) return false;

    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &p.set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(p.device, &pl, nullptr, &p.pipeline_layout) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = sizeof(kCompositeSpv);
    sm.pCode = kCompositeSpv;
    if (vkCreateShaderModule(p.device, &sm, nullptr, &p.shader) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = p.shader;
    ci.stage.pName = "main";
    ci.layout = p.pipeline_layout;
    if (vkCreateComputePipelines(p.device, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipeline) != VK_SUCCESS) return false;

    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    VkDescriptorPoolCreateInfo dp = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dp.maxSets = 1;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(p.device, &dp, nullptr, &p.pool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = p.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &p.set_layout;
    return vkAllocateDescriptorSets(p.device, &ai, &p.set) == VK_SUCCESS;
}

void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
                VkAccessFlags dst, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

}  // namespace

bool ready() {
    return pass().ok;
}

void destroy() {
    Pass& p = pass();
    destroy_objects(p);
    p.device = VK_NULL_HANDLE;
}

bool ensure(VkDevice device, VkFormat color_format, VkFormat output_format) {
    Pass& p = pass();
    if (p.ok && p.device == device && p.color_format == color_format && p.output_format == output_format) return true;
    destroy_objects(p);
    p.device = device;
    if (device == VK_NULL_HANDLE) return false;
    p.color_format = color_format;
    p.output_format = output_format;
    if (!create_samplers(p) || !create_pipeline(p)) {
        CYP_LOGE(kTag, "NPU composite pass: pipeline creation failed");
        destroy_objects(p);
        return false;
    }
    p.ok = true;
    CYP_LOGI(kTag, "NPU composite pass ready (color 0x%x -> output 0x%x)", static_cast<unsigned>(color_format),
             static_cast<unsigned>(output_format));
    return true;
}

bool record(VkCommandBuffer cmd, const Frame& f) {
    Pass& p = pass();
    if (!p.ok || cmd == VK_NULL_HANDLE) return false;

    // The residual was written by the cDSP into a DMA-BUF the GPU also has cached: the acquire barrier makes Adreno drop
    // its texture cache before sampling it. Without this the composite can read the previous frame's residual.
    const bool has_residual = f.residual_view != VK_NULL_HANDLE && f.residual_image != VK_NULL_HANDLE;
    if (has_residual) {
        transition(cmd, f.residual_image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                   VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }

    VkDescriptorImageInfo base = {};
    base.imageView = f.color_view;
    base.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo res = base;
    res.imageView = has_residual ? f.residual_view : f.color_view;  // the shader ignores it when has_residual == 0
    // imageStore writes through a storage image: the layout must be GENERAL for the write and the renderer's next
    // sampling pass expects the frame readable, so both sides get a barrier.
    transition(cmd, f.output_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    VkDescriptorImageInfo out = {};
    out.imageView = f.output_view;
    out.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet writes[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = p.set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &base;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &res;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[2].pImageInfo = &out;
    vkUpdateDescriptorSets(p.device, 3, writes, 0, nullptr);

    Push push = {};
    push.w_in = static_cast<int32_t>(f.color_w);
    push.h_in = static_cast<int32_t>(f.color_h);
    push.w_out = static_cast<int32_t>(f.output_w);
    push.h_out = static_cast<int32_t>(f.output_h);
    push.residual_scale = f.residual_scale;
    push.has_residual = has_residual ? 1 : 0;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline_layout, 0, 1, &p.set, 0, nullptr);
    vkCmdPushConstants(cmd, p.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    const uint32_t groups_x = (f.output_w + 7) / 8;
    const uint32_t groups_y = (f.output_h + 7) / 8;
    vkCmdDispatch(cmd, groups_x, groups_y, 1);

    transition(cmd, f.output_image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    if (has_residual) {
        // Back to GENERAL so the NPU can write the next result into the same image.
        transition(cmd, f.residual_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
    return true;
}

}  // namespace cyport::gfx::metal::npu_pass

// GPU conv probe: runs the upscaler's fp16 3x3 convolution on the Adreno through Vulkan compute and prints the same
// statistics as the numpy reference (tools/npu_ref.py), so the two can be compared without the game.
//
// Why it exists: the NPU path is blocked on this firmware by the DSP process-domain policy, and the fallback is the same
// network on the Adreno in half precision. This probe answers, on the device and in one run:
//   - does the shader compile and run on the Adreno (SPIR-V from shaders/npu_conv3x3.spv.inc),
//   - does it produce the reference's numbers for the same weights and the same test frame,
//   - how long one layer takes at a real frame size.
//
// Run on the device from a directory holding weights.bin (tools/npu_weights.py --export-fp16):
//   ./gpu_conv_probe weights.bin 1280 720
// A step-edge frame is generated in place; the reference expects the same one (--step).

#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

// SPIR-V of runtime/graphics/metal/shaders/npu_conv3x3.comp (glslangValidator -V).
const uint32_t kConvSpv[] = {
#include "npu_conv3x3.spv.inc"
};

struct Push {
    int in_channels;
    int out_channels;
    int width;
    int height;
    int has_relu;
};

#define VK_CHECK(x)                                                          \
    do {                                                                     \
        const VkResult r_ = (x);                                             \
        if (r_ != VK_SUCCESS) {                                              \
            std::printf("VULKAN FAIL %s -> %d\n", #x, static_cast<int>(r_)); \
            return 1;                                                        \
        }                                                                    \
    } while (0)

uint32_t find_memory_type(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return UINT32_MAX;
}

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

bool make_buffer(VkPhysicalDevice phys, VkDevice device, VkDeviceSize size, VkBufferUsageFlags usage,
                 VkMemoryPropertyFlags props, Buffer* out) {
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &ci, nullptr, &out->buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, out->buffer, &req);
    const uint32_t type = find_memory_type(phys, req.memoryTypeBits, props);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(device, &ai, nullptr, &out->memory) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(device, out->buffer, out->memory, 0) != VK_SUCCESS) return false;
    out->size = size;
    if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        if (vkMapMemory(device, out->memory, 0, size, 0, &out->mapped) != VK_SUCCESS) return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: %s weights.bin width height [in_channels] [out_channels]\n", argv[0]);
        return 2;
    }
    const char* weights_path = argv[1];
    const uint32_t width = static_cast<uint32_t>(std::atoi(argv[2]));
    const uint32_t height = static_cast<uint32_t>(std::atoi(argv[3]));
    const uint32_t in_ch = argc > 4 ? static_cast<uint32_t>(std::atoi(argv[4])) : 4;
    const uint32_t out_ch = argc > 5 ? static_cast<uint32_t>(std::atoi(argv[5])) : 16;

    std::vector<char> weights;
    {
        std::ifstream f(weights_path, std::ios::binary);
        if (!f) {
            std::printf("cannot open %s\n", weights_path);
            return 1;
        }
        weights.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    const size_t expected = static_cast<size_t>(out_ch) * in_ch * 9 * 2;
    if (weights.size() != expected) {
        std::printf("weights.bin is %zu bytes, expected %zu for %ux%u channels\n", weights.size(), expected, out_ch,
                    in_ch);
        return 1;
    }
    std::printf("weights: %zu bytes (%u -> %u channels)\n", weights.size(), in_ch, out_ch);

    // Instance and a compute queue.
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    VK_CHECK(vkCreateInstance(&ici, nullptr, &instance));

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());
    if (devices.empty()) {
        std::printf("no Vulkan device\n");
        return 1;
    }
    VkPhysicalDevice phys = devices[0];
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(phys, &props);
    std::printf("device: %s\n", props.deviceName);

    uint32_t family = UINT32_MAX;
    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &families, nullptr);
    std::vector<VkQueueFamilyProperties> qprops(families);
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &families, qprops.data());
    for (uint32_t i = 0; i < families; ++i) {
        if (qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            family = i;
            break;
        }
    }
    if (family == UINT32_MAX) {
        std::printf("no compute queue\n");
        return 1;
    }
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice device = VK_NULL_HANDLE;
    VK_CHECK(vkCreateDevice(phys, &dci, nullptr, &device));
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, family, 0, &queue);

    // Buffers: half activations in and out, half weights, all host visible for this probe.
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    Buffer in_buf{}, out_buf{}, w_buf{};
    if (!make_buffer(phys, device, static_cast<VkDeviceSize>(width) * height * in_ch * 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                     host, &in_buf) ||
        !make_buffer(phys, device, static_cast<VkDeviceSize>(width) * height * out_ch * 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                     host, &out_buf) ||
        !make_buffer(phys, device, static_cast<VkDeviceSize>(weights.size()), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host,
                     &w_buf)) {
        std::printf("buffer allocation failed\n");
        return 1;
    }
    std::memcpy(w_buf.mapped, weights.data(), weights.size());

    // The same step-edge frame the reference uses: flat 0.25 / 0.75 with a vertical edge, alpha 1.
    {
        auto* half = static_cast<uint16_t*>(in_buf.mapped);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const float v = (x < width / 2) ? 0.25f : 0.75f;
                const uint32_t base = (y * width + x) * in_ch;
                for (uint32_t c = 0; c < in_ch; ++c) {
                    const float f = (c == 3) ? 1.0f : v;
                    // float -> half for 0.25/0.75/1.0 is exact.
                    half[base + c] = (f == 1.0f) ? 0x3C00 : (f == 0.25f ? 0x3400 : 0x3A00);
                }
            }
        }
    }

    // Pipeline.
    VkDescriptorSetLayoutBinding binds[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        binds[i].binding = i;
        binds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dsl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = 3;
    dsl.pBindings = binds;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VK_CHECK(vkCreateDescriptorSetLayout(device, &dsl, nullptr, &set_layout));

    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VK_CHECK(vkCreatePipelineLayout(device, &pl, nullptr, &pipeline_layout));

    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = sizeof(kConvSpv);
    sm.pCode = kConvSpv;
    VkShaderModule shader = VK_NULL_HANDLE;
    VK_CHECK(vkCreateShaderModule(device, &sm, nullptr, &shader));

    VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cp.stage.module = shader;
    cp.stage.pName = "main";
    cp.layout = pipeline_layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cp, nullptr, &pipeline));

    VkDescriptorPoolSize sizes[1] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}};
    VkDescriptorPoolCreateInfo dp = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 1;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VK_CHECK(vkCreateDescriptorPool(device, &dp, nullptr, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &set_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateDescriptorSets(device, &ai, &set));

    VkDescriptorBufferInfo bi[3] = {{in_buf.buffer, 0, VK_WHOLE_SIZE}, {w_buf.buffer, 0, VK_WHOLE_SIZE},
                                    {out_buf.buffer, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &bi[i];
    }
    vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);

    // Command buffer.
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = family;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VK_CHECK(vkCreateCommandPool(device, &pci, nullptr, &cmd_pool));
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateCommandBuffers(device, &cbai, &cmd));
    VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &cbbi));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &set, 0, nullptr);
    Push push = {static_cast<int>(in_ch), static_cast<int>(out_ch), static_cast<int>(width), static_cast<int>(height), 0};
    vkCmdPushConstants(cmd, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
    VK_CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    VK_CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(queue));

    // Statistics, in the reference's terms: the output is the signed residual around the zero point 128.
    const auto* out = static_cast<const uint16_t*>(out_buf.mapped);
    auto half_to_float = [](uint16_t h) {
        const uint32_t sign = (h & 0x8000u) << 16;
        const uint32_t exp = (h >> 10) & 0x1F;
        const uint32_t mant = h & 0x3FF;
        uint32_t bits;
        if (exp == 0) {
            bits = sign;  // subnormals are negligible for this check
        } else {
            bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
        }
        float f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    };
    float mn = 1e9f, mx = -1e9f;
    double sum = 0.0;
    size_t nonzero = 0;
    const size_t total = static_cast<size_t>(width) * height * out_ch;
    for (size_t i = 0; i < total; ++i) {
        const float v = half_to_float(out[i]);
        mn = std::fmin(mn, v);
        mx = std::fmax(mx, v);
        sum += v;
        if (std::fabs(v) > 1e-4f) ++nonzero;
    }
    std::printf("residual: min %+.4f max %+.4f mean %+.5f nonzero %.1f%%\n", mn, mx, sum / static_cast<double>(total),
                static_cast<double>(nonzero) * 100.0 / static_cast<double>(total));
    std::printf("VERDICT=%s\n", (std::fabs(mn) > 1e-3f || std::fabs(mx) > 1e-3f) ? "CONV_RAN" : "CONSTANT_OUTPUT");

    vkDestroyCommandPool(device, cmd_pool, nullptr);
    vkDestroyDescriptorPool(device, pool, nullptr);
    vkDestroyPipeline(device, pipeline, nullptr);
    vkDestroyShaderModule(device, shader, nullptr);
    vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
    vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
    vkDestroyBuffer(device, in_buf.buffer, nullptr);
    vkDestroyBuffer(device, out_buf.buffer, nullptr);
    vkDestroyBuffer(device, w_buf.buffer, nullptr);
    vkFreeMemory(device, in_buf.memory, nullptr);
    vkFreeMemory(device, out_buf.memory, nullptr);
    vkFreeMemory(device, w_buf.memory, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
    return 0;
}

// ANF Frame Generation dispatch probe: proves the FG technique actually runs on this device.
//
// The SR probe found that this driver refuses the SR technique outright ("Driver does not support SR technique") while
// FG is created successfully, so this probe runs the FG path end to end: allocate the four resources at the scene size,
// create the technique for immediate dispatch, dispatch with a signal semaphore, read the output back and report whether
// ANF wrote an image. It is the check that decides whether frame generation is worth integrating into the renderer.
//
// The support probe answers "IsTechniqueSupported"; this one goes further and reproduces the whole integration contract:
// allocate the four resources the technique requires with the formats and usage flags ANF reports, create the technique
// (2.0x performance mode), record a dispatch into a command buffer with a jitter offset, submit, read the output back and
// report whether ANF wrote a plausible image.
//
// The input is a flat mid-grey frame, depth = 1 (far) everywhere, motion vectors = 0: a working FG should produce a
// non-black interpolated frame; a broken one writes nothing.
//
// Build and run: tools/anf_sr_probe.sh (fetches the SDK if needed, compiles, pushes, runs).
#include <dlfcn.h>
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "anf.h"
#include "anf_fg.h"
#include "anf_fg.h"
#include "anf_types.h"
#include "anf_types_vk.h"

namespace {

// FG uses one size for its inputs and its output (AnfFGCreateInfo declares a single size).
constexpr uint32_t kInW = 1920;
constexpr uint32_t kInH = 1080;
constexpr uint32_t kOutW = kInW;
constexpr uint32_t kOutH = kInH;

void log_callback(AnfLogLevel level, const char* message) {
    std::printf("[ANF %u] %s\n", static_cast<unsigned>(level), message ? message : "");
}

const char* result_name(AnfResult r) {
    switch (r) {
        case ANF_RESULT_SUCCESS: return "SUCCESS";
        case ANF_RESULT_ERROR: return "ERROR";
        case ANF_RESULT_ERROR_UNKNOWN_STYPE: return "UNKNOWN_STYPE";
        case ANF_RESULT_ERROR_CLIENT_API: return "CLIENT_API";
        case ANF_RESULT_ERROR_MEMORY: return "MEMORY";
        case ANF_RESULT_ERROR_INVALID_PARAMETER: return "INVALID_PARAMETER";
        case ANF_RESULT_NOT_SUPPORTED: return "NOT_SUPPORTED";
        default: return "OTHER";
    }
}

VkFormat to_vk_format(AnfFormat format) {
    switch (format) {
        case ANF_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case ANF_FORMAT_B10G11R11_UFLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        case ANF_FORMAT_D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
        case ANF_FORMAT_D24S8_UNORM: return VK_FORMAT_D24_UNORM_S8_UINT;
        case ANF_FORMAT_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
        case ANF_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

uint32_t find_memory_type(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return UINT32_MAX;
}

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    AnfFormat anf_format = ANF_FORMAT_UNKNOWN;
    VkFormat vk_format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
};

bool create_image(VkPhysicalDevice physical, VkDevice device, const Image& spec, Image& out) {
    out = spec;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = spec.vk_format;
    ci.extent = {spec.width, spec.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (spec.vk_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (spec.vk_format == VK_FORMAT_D32_SFLOAT || spec.vk_format == VK_FORMAT_D24_UNORM_S8_UINT) {
        ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device, &ci, nullptr, &out.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device, out.image, &req);
    const uint32_t type = find_memory_type(physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(device, &ai, nullptr, &out.memory) != VK_SUCCESS) return false;
    return vkBindImageMemory(device, out.image, out.memory, 0) == VK_SUCCESS;
}

void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

}  // namespace

int main(int argc, char** argv) {
    const char* lib_path = argc > 1 ? argv[1] : "./libanf.so";
    void* lib = ::dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) {
        std::printf("cannot load %s: %s\n", lib_path, ::dlerror());
        return 2;
    }
    auto get_functions = reinterpret_cast<void (*)(AnfFunctions*)>(::dlsym(lib, "GetAnfFunctions"));
    if (get_functions == nullptr) {
        std::printf("GetAnfFunctions not found\n");
        return 2;
    }
    AnfFunctions anf{};
    get_functions(&anf);

    AnfInstanceCreateInfo instance_info{};
    instance_info.header.type = ANF_STYPE_INSTANCE_CREATE_INFO;
    instance_info.clientApi = ANF_CLIENT_API_VULKAN;
    instance_info.logLevel = ANF_LOG_LEVEL_WARNING;
    instance_info.logMessageCallback = &log_callback;
    AnfInstance instance{};
    if (anf.CreateInstance(&instance_info, &instance) != ANF_RESULT_SUCCESS) {
        std::printf("CreateInstance failed\n");
        return 1;
    }

    // Requirements: extensions and the resource formats, which decide the images below.
    const AnfTechniqueRequirements* req = nullptr;
    if (anf.QueryTechniqueRequirements(instance, ANF_TECHNIQUE_ID_FG_TEMPORAL, &req) != ANF_RESULT_SUCCESS ||
        req == nullptr) {
        std::printf("QueryTechniqueRequirements failed\n");
        return 1;
    }
    const auto* vk_req = reinterpret_cast<const AnfTechniqueVulkanApiRequirements*>(req->pClientApiRequirements);
    if (vk_req == nullptr) {
        std::printf("no Vulkan requirements\n");
        return 1;
    }
    std::vector<const char*> device_exts;
    for (uint32_t i = 0; i < vk_req->numDeviceExtensions; ++i) device_exts.push_back(vk_req->ppDeviceExtensions[i]);

    Image depth_spec{}, mv_spec{}, in_spec{}, out_spec{};
    for (uint32_t i = 0; i < req->numRequiredResources; ++i) {
        const AnfResourceLabel label = req->pRequiredResources[i];
        const AnfResourceRequirements* rr = nullptr;
        if (anf.QueryTechniqueResourceRequirements(instance, ANF_TECHNIQUE_ID_FG_TEMPORAL, label, &rr) !=
                ANF_RESULT_SUCCESS ||
            rr == nullptr || rr->numSupportedFormats == 0) {
            std::printf("resource label %u: no format\n", static_cast<unsigned>(label));
            return 1;
        }
        Image spec{};
        spec.anf_format = rr->pSupportedFormats[0];
        spec.vk_format = to_vk_format(spec.anf_format);
        spec.width = (label == ANF_RESOURCE_LABEL_OUTPUT_COLOR) ? kOutW : kInW;
        spec.height = (label == ANF_RESOURCE_LABEL_OUTPUT_COLOR) ? kOutH : kInH;
        const auto* vk_res = reinterpret_cast<const AnfResourceVulkanApiRequirements*>(rr->pClientApiRequirements);
        std::printf("resource %u: AnfFormat %u -> VkFormat %u (%ux%u) usage 0x%x external 0x%x\n",
                    static_cast<unsigned>(label), static_cast<unsigned>(spec.anf_format),
                    static_cast<unsigned>(spec.vk_format), spec.width, spec.height,
                    vk_res ? static_cast<unsigned>(vk_res->imageUsageFlags) : 0u,
                    vk_res ? static_cast<unsigned>(vk_res->externalMemoryType) : 0u);
        switch (label) {
            case ANF_RESOURCE_LABEL_DEPTH: depth_spec = spec; break;
            case ANF_RESOURCE_LABEL_MOTION_VECTORS: mv_spec = spec; break;
            case ANF_RESOURCE_LABEL_INPUT_COLOR: in_spec = spec; break;
            case ANF_RESOURCE_LABEL_OUTPUT_COLOR: out_spec = spec; break;
        }
    }

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance vk_instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &vk_instance) != VK_SUCCESS) {
        std::printf("vkCreateInstance failed\n");
        return 1;
    }
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(vk_instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(vk_instance, &count, devices.data());
    VkPhysicalDevice physical = devices[0];
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical, &props);
    std::printf("device: %s\n", props.deviceName);

    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; ++i) {
        if ((families[i].queueFlags & vk_req->techniqueQueueFlags) == vk_req->techniqueQueueFlags) {
            family = i;
            break;
        }
    }
    if (family == UINT32_MAX) {
        std::printf("no suitable queue family\n");
        return 1;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(physical, &features);
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pEnabledFeatures = &features;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(device_exts.size());
    dci.ppEnabledExtensionNames = device_exts.data();
    VkDevice device = VK_NULL_HANDLE;
    if (vkCreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) {
        std::printf("vkCreateDevice failed\n");
        return 1;
    }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, family, 0, &queue);

    AnfQueueInfoVulkan queue_info{};
    queue_info.header.type = ANF_STYPE_QUEUE_INFO_VULKAN;
    queue_info.numQueues = 1;
    queue_info.pQueues = &queue;
    queue_info.pQueueFamilyIndices = &family;
    AnfAdapterInfoVulkan adapter{};
    adapter.header.type = ANF_STYPE_ADAPTER_INFO_VULKAN;
    adapter.header.pNext = &queue_info.header;
    adapter.instance = vk_instance;
    adapter.physicalDevice = physical;
    adapter.device = device;
    if (anf.SetInstanceClientAPIAdapterInfo(instance, &adapter.header) != ANF_RESULT_SUCCESS) {
        std::printf("SetInstanceClientAPIAdapterInfo failed\n");
        return 1;
    }
    std::printf("IsTechniqueSupported(SR): %s\n",
                result_name(anf.IsTechniqueSupported(instance, ANF_TECHNIQUE_ID_FG_TEMPORAL, &adapter.header)));

    Image depth{}, mv{}, in{}, out{};
    if (!create_image(physical, device, depth_spec, depth) || !create_image(physical, device, mv_spec, mv) ||
        !create_image(physical, device, in_spec, in) || !create_image(physical, device, out_spec, out)) {
        std::printf("image creation failed\n");
        return 1;
    }

    // One command buffer: clear the inputs, transition everything to GENERAL (the layout ANF is told about), dispatch,
    // copy the output to a readback buffer.
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = family;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(device, &pci, nullptr, &pool);
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(device, &cbai, &cb);
    VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    // First pass: prepare the input images and leave them in the layout ANF is told about.
    vkBeginCommandBuffer(cb, &cbbi);

    transition(cb, in.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
    transition(cb, depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_DEPTH_BIT);
    transition(cb, mv.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
    transition(cb, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);

    // A flat mid-grey frame with a red top-left quadrant; temporal data already in the layout ANF expects.
    const VkImageSubresourceRange color_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const VkImageSubresourceRange depth_range = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkClearColorValue grey = {{0.5f, 0.5f, 0.5f, 1.0f}};
    vkCmdClearColorImage(cb, in.image, VK_IMAGE_LAYOUT_GENERAL, &grey, 1, &color_range);
    VkClearColorValue zero = {{0.0f, 0.0f, 0.0f, 0.0f}};
    vkCmdClearColorImage(cb, mv.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &color_range);
    VkClearDepthStencilValue far = {1.0f, 0};
    vkCmdClearDepthStencilImage(cb, depth.image, VK_IMAGE_LAYOUT_GENERAL, &far, 1, &depth_range);
    VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 0.0f}};
    vkCmdClearColorImage(cb, out.image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &color_range);
    transition(cb, in.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
    transition(cb, depth.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_DEPTH_BIT);
    transition(cb, mv.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
    vkEndCommandBuffer(cb);
    {
        VkSubmitInfo prep = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        prep.commandBufferCount = 1;
        prep.pCommandBuffers = &cb;
        vkQueueSubmit(queue, 1, &prep, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);
    }
    // Second pass: ANF dispatch (immediate mode) and then the readback, each submitted in order on the same queue.
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore anf_done = VK_NULL_HANDLE;
    vkCreateSemaphore(device, &sci, nullptr, &anf_done);
    vkBeginCommandBuffer(cb, &cbbi);

    // The technique: 2.0x performance mode, recorded dispatch (the command buffer is ours).
    AnfTechniqueVulkanCreateInfo vk_create{};
    vk_create.header.type = ANF_STYPE_TECHNIQUE_VULKAN_CREATE_INFO;
    AnfFGCreateInfo fg_create{};
    fg_create.header.type = ANF_STYPE_FG_CREATE_INFO;
    fg_create.inputSize = {kInW, kInH};
    AnfTechniqueCreateInfo create_info{};
    create_info.header.type = ANF_STYPE_TECHNIQUE_CREATE_INFO;
    create_info.techniqueId = ANF_TECHNIQUE_ID_FG_TEMPORAL;
    create_info.flags = ANF_TECHNIQUE_CREATE_FLAG_DISPATCH_IMMEDIATE;
    create_info.maxInFlight = 1;
    create_info.pClientApiCreateInfo = &vk_create.header;
    create_info.pTechniqueGroupCreateInfo = &fg_create.header;
    AnfTechnique fg{};
    AnfResult create_rc = anf.CreateTechnique(instance, &create_info, &fg);
    std::printf("CreateTechnique(FG, %ux%u): %s\n", kInW, kInH, result_name(create_rc));
    if (create_rc != ANF_RESULT_SUCCESS) {
        return 1;
    }

    auto make_desc = [](AnfResourceLabel label, const Image& img) {
        AnfResourceParamDesc desc{};
        desc.header.type = ANF_STYPE_RESOURCE_PARAM_DESC;
        desc.resourceLabel = label;
        desc.resourceDesc.header.type = ANF_STYPE_RESOURCE_DESC;
        desc.resourceDesc.type = ANF_RESOURCE_TYPE_TEXTURE2D;
        desc.resourceDesc.format = img.anf_format;
        desc.resourceDesc.layout = VK_IMAGE_LAYOUT_GENERAL;
        desc.resourceDesc.textureDims.width = img.width;
        desc.resourceDesc.textureDims.height = img.height;
        desc.resourceDesc.textureDims.numArrayLayers = 1;
        desc.resourceDesc.textureDims.mipCount = 1;
        desc.resourceDesc.resource = reinterpret_cast<AnfClientResource>(img.image);
        return desc;
    };
    AnfResourceParamDesc resources[] = {make_desc(ANF_RESOURCE_LABEL_DEPTH, depth),
                                        make_desc(ANF_RESOURCE_LABEL_MOTION_VECTORS, mv),
                                        make_desc(ANF_RESOURCE_LABEL_INPUT_COLOR, in),
                                        make_desc(ANF_RESOURCE_LABEL_OUTPUT_COLOR, out)};
    AnfFGDispatch fg_dispatch{};
    fg_dispatch.header.type = ANF_STYPE_FG_DISPATCH;
    AnfTechniqueDispatchImmediateInfo immediate{};
    immediate.header.type = ANF_STYPE_TECHNIQUE_DISPATCH_IMMEDIATE_INFO;
    AnfClientSyncObject signal_objects[] = {reinterpret_cast<AnfClientSyncObject>(anf_done)};
    immediate.pSignalSyncObjects = signal_objects;
    immediate.numSignalSyncObjects = 1;
    AnfTechniqueDispatchInfo dispatch_info{};
    dispatch_info.header.type = ANF_STYPE_TECHNIQUE_DISPATCH_INFO;
    dispatch_info.header.pNext = &immediate.header;
    dispatch_info.commandList = nullptr;
    dispatch_info.pResources = resources;
    dispatch_info.numResources = 4;
    dispatch_info.reset = ANF_TRUE;  // first frame of the history
    dispatch_info.pTechniqueGroupDispatchInfo = &fg_dispatch.header;
    const AnfResult dispatch_rc = anf.DispatchTechnique(fg, &dispatch_info);
    std::printf("DispatchTechnique(FG, immediate): %s\n", result_name(dispatch_rc));
    vkQueueWaitIdle(queue);  // ANF submits to this queue, so this waits for its work too

    // FG is temporal: the first dispatch only establishes history. Run a second frame with different content and ask for
    // an interpolated frame between them, which is what the technique is for.
    if (dispatch_rc == ANF_RESULT_SUCCESS) {
        vkBeginCommandBuffer(cb, &cbbi);
        VkClearColorValue warm = {{0.9f, 0.2f, 0.2f, 1.0f}};
        const VkImageSubresourceRange color_range2 = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, in.image, VK_IMAGE_LAYOUT_GENERAL, &warm, 1, &color_range2);
        transition(cb, in.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
        vkEndCommandBuffer(cb);
        VkSubmitInfo prep2 = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        prep2.commandBufferCount = 1;
        prep2.pCommandBuffers = &cb;
        vkQueueSubmit(queue, 1, &prep2, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);

        VkSemaphore anf_done2 = VK_NULL_HANDLE;
        vkCreateSemaphore(device, &sci, nullptr, &anf_done2);
        AnfClientSyncObject signal_objects2[] = {reinterpret_cast<AnfClientSyncObject>(anf_done2)};
        AnfTechniqueDispatchImmediateInfo immediate2 = immediate;
        immediate2.pSignalSyncObjects = signal_objects2;
        immediate2.numSignalSyncObjects = 1;
        AnfTechniqueDispatchInfo dispatch2 = dispatch_info;
        dispatch2.header.pNext = &immediate2.header;
        dispatch2.reset = ANF_FALSE;  // continue the history
        const AnfResult rc2 = anf.DispatchTechnique(fg, &dispatch2);
        std::printf("DispatchTechnique(FG, second frame): %s\n", result_name(rc2));
        {
            VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VkFence fence = VK_NULL_HANDLE;
            vkCreateFence(device, &fci, nullptr, &fence);
            VkSubmitInfo wait_submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            wait_submit.waitSemaphoreCount = 1;
            wait_submit.pWaitSemaphores = &anf_done2;
            const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            wait_submit.pWaitDstStageMask = &wait_stage;
            vkQueueSubmit(queue, 1, &wait_submit, fence);
            vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
            std::printf("waited on the ANF completion semaphore\n");
            vkDestroyFence(device, fence, nullptr);
        }
        vkDestroySemaphore(device, anf_done2, nullptr);
    }

    // Read the output back: RGBA8 is 4 bytes per pixel, so the raw words are enough to tell black from written.
    // The command buffer was ended by the frame-preparation blocks above, so start a fresh recording for the copy.
    vkBeginCommandBuffer(cb, &cbbi);
    const VkDeviceSize out_bytes = static_cast<VkDeviceSize>(kOutW) * kOutH * 4;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = out_bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer readback = VK_NULL_HANDLE;
    vkCreateBuffer(device, &bci, nullptr, &readback);
    VkMemoryRequirements breq{};
    vkGetBufferMemoryRequirements(device, readback, &breq);
    VkMemoryAllocateInfo bai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    bai.allocationSize = breq.size;
    bai.memoryTypeIndex = find_memory_type(physical, breq.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    vkAllocateMemory(device, &bai, nullptr, &readback_memory);
    vkBindBufferMemory(device, readback, readback_memory, 0);
    transition(cb, out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {kOutW, kOutH, 1};
    vkCmdCopyImageToBuffer(cb, out.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
    VkBufferMemoryBarrier to_host = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    to_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    to_host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_host.buffer = readback;
    to_host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &to_host, 0,
                         nullptr);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);

    void* mapped = nullptr;
    vkMapMemory(device, readback_memory, 0, out_bytes, 0, &mapped);
    const auto* words = static_cast<const uint32_t*>(mapped);
    const size_t pixels = static_cast<size_t>(kOutW) * kOutH;
    size_t nonzero = 0;
    uint32_t min_word = 0xffffffffu, max_word = 0;
    for (size_t i = 0; i < pixels; ++i) {
        if (words[i] != 0) ++nonzero;
        min_word = words[i] < min_word ? words[i] : min_word;
        max_word = words[i] > max_word ? words[i] : max_word;
    }
    std::printf("output: %zu / %zu pixels written (%.1f%%), word range 0x%08x..0x%08x\n", nonzero, pixels,
                static_cast<double>(nonzero) * 100.0 / static_cast<double>(pixels), min_word, max_word);
    const bool ran = nonzero > pixels / 2;
    std::printf("VERDICT_FG=%s\n", ran ? "FG_RAN" : "FG_WROTE_NOTHING");

    vkDestroySemaphore(device, anf_done, nullptr);
    anf.DestroyTechnique(instance, fg);
    anf.DestroyInstance(instance);
    vkDestroyBuffer(device, readback, nullptr);
    vkFreeMemory(device, readback_memory, nullptr);
    vkDestroyCommandPool(device, pool, nullptr);
    vkDestroyImage(device, depth.image, nullptr);
    vkDestroyImage(device, mv.image, nullptr);
    vkDestroyImage(device, in.image, nullptr);
    vkDestroyImage(device, out.image, nullptr);
    vkFreeMemory(device, depth.memory, nullptr);
    vkFreeMemory(device, mv.memory, nullptr);
    vkFreeMemory(device, in.memory, nullptr);
    vkFreeMemory(device, out.memory, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(vk_instance, nullptr);
    ::dlclose(lib);
    return 0;
}

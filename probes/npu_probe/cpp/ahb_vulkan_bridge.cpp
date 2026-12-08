// Vulkan <-> AHardwareBuffer <-> QNN bridge: the piece D4 depends on that the earlier probes did not cover.
//
// What it proves, in one run:
//   1. an AHardwareBuffer can be imported into Vulkan as a VkImage (VK_ANDROID_external_memory_android_hardware_buffer)
//      and written by the GPU (vkCmdClearColorImage),
//   2. the same buffer registers with the HTP backend as a DMA-BUF memory handle and the graph executes on it,
//   3. the result is visible from the CPU through AHardwareBuffer_lock - i.e. all three agents share one allocation.
//
// That is exactly the path the renderer needs: the GPU renders/composites the frame, the NPU reads it and writes the
// residual, and the composite pass samples the residual without a copy through the CPU.
//
// Build (NDK): clang++ -std=c++17 -I qairt/include ahb_vulkan_bridge.cpp -lvulkan -landroid -llog -ldl

#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

#include "QnnBackend.h"
#include "QnnCommon.h"
#include "QnnContext.h"
#include "QnnDevice.h"
#include "QnnGraph.h"
#include "QnnHtpDevice.h"
#include "QnnInterface.h"
#include "QnnMem.h"
#include "QnnTypes.h"

namespace {

constexpr uint32_t kWidth = 512;
constexpr uint32_t kHeight = 512;
constexpr uint32_t kChannels = 4;

#define VK_CHECK(x)                                                       \
    do {                                                                  \
        const VkResult r_ = (x);                                          \
        if (r_ != VK_SUCCESS) {                                           \
            std::printf("VULKAN FAIL %s -> %d\n", #x, static_cast<int>(r_)); \
            return 1;                                                     \
        }                                                                 \
    } while (0)

using GetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);
using GetNativeHandleFn = const struct NativeHandleLayout* (*)(AHardwareBuffer*);
struct NativeHandleLayout {
    int version;
    int numFds;
    int numInts;
    int data[0];
};

struct GraphInfo {
    Qnn_GraphHandle_t graph;
    const char* graphName;
    Qnn_Tensor_t* inputTensors;
    uint32_t numInputTensors;
    Qnn_Tensor_t* outputTensors;
    uint32_t numOutputTensors;
};
using ComposeFn = int (*)(Qnn_BackendHandle_t, QNN_INTERFACE_VER_TYPE, Qnn_ContextHandle_t, const void*, uint32_t,
                          GraphInfo***, uint32_t*, bool, QnnLog_Callback_t, QnnLog_Level_t);

}  // namespace

int main() {
    // --- 1. The shared allocation -------------------------------------------------------------------------------
    AHardwareBuffer_Desc desc = {};
    desc.width = kWidth;
    desc.height = kHeight;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    AHardwareBuffer* ahb = nullptr;
    if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb) {
        std::printf("AHardwareBuffer_allocate failed\n");
        return 1;
    }
    AHardwareBuffer_Desc got = {};
    AHardwareBuffer_describe(ahb, &got);
    std::printf("AHardwareBuffer %ux%u stride=%u format=0x%x\n", got.width, got.height, got.stride, got.format);

    // --- 2. Vulkan instance + device ----------------------------------------------------------------------------
    const char* exts[] = {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = exts;
    VkInstance instance = VK_NULL_HANDLE;
    VK_CHECK(vkCreateInstance(&ici, nullptr, &instance));

    uint32_t dev_count = 0;
    vkEnumeratePhysicalDevices(instance, &dev_count, nullptr);
    std::vector<VkPhysicalDevice> devices(dev_count);
    vkEnumeratePhysicalDevices(instance, &dev_count, devices.data());
    if (devices.empty()) {
        std::printf("no Vulkan device\n");
        return 1;
    }
    VkPhysicalDevice phys = devices[0];
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(phys, &props);
    std::printf("Vulkan device: %s\n", props.deviceName);

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    const char* dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
                              VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2;  // swapchain is not needed; the two that matter
    dci.ppEnabledExtensionNames = dev_exts;
    VkDevice device = VK_NULL_HANDLE;
    if (vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) {
        std::printf("vkCreateDevice failed (driver may lack external memory)\n");
        return 1;
    }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, 0, 0, &queue);

    // --- 3. Import the AHardwareBuffer as a VkImage -------------------------------------------------------------
    auto get_props = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!get_props) {
        std::printf("vkGetAndroidHardwareBufferPropertiesANDROID missing\n");
        return 1;
    }
    VkAndroidHardwareBufferPropertiesANDROID ahb_props = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    VK_CHECK(get_props(device, ahb, &ahb_props));
    std::printf("import: memoryTypeBits=0x%x allocationSize=%llu\n", ahb_props.memoryTypeBits,
                static_cast<unsigned long long>(ahb_props.allocationSize));

    VkExternalMemoryImageCreateInfo ext_img = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext_img.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo img_ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    img_ci.pNext = &ext_img;
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    img_ci.extent = {kWidth, kHeight, 1};
    img_ci.mipLevels = 1;
    img_ci.arrayLayers = 1;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VK_CHECK(vkCreateImage(device, &img_ci, nullptr, &image));

    VkMemoryRequirements mem_req{};
    vkGetImageMemoryRequirements(device, image, &mem_req);
    uint32_t type_index = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        if ((ahb_props.memoryTypeBits & (1u << i)) && (mem_req.memoryTypeBits & (1u << i))) {
            type_index = i;
            break;
        }
    }
    VkImportAndroidHardwareBufferInfoANDROID import_info = {
        VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    import_info.buffer = ahb;
    VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &import_info;
    dedicated.image = image;
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.pNext = &dedicated;
    alloc.allocationSize = mem_req.size;
    alloc.memoryTypeIndex = type_index;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &memory));
    VK_CHECK(vkBindImageMemory(device, image, memory, 0));
    std::printf("VkImage imported from the AHardwareBuffer (type %u, %llu bytes)\n", type_index,
                static_cast<unsigned long long>(mem_req.size));

    // --- 4. GPU writes into the shared buffer -------------------------------------------------------------------
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VK_CHECK(vkCreateCommandPool(device, &pci, nullptr, &pool));
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateCommandBuffers(device, &cbai, &cmd));
    VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &cbbi));
    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &barrier);
    VkClearColorValue clear = {{0.25f, 0.5f, 0.75f, 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    VK_CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(queue));

    void* mapped = nullptr;
    if (AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &mapped) != 0 || !mapped) {
        std::printf("lock failed\n");
        return 1;
    }
    const auto* px = static_cast<const uint8_t*>(mapped);
    std::printf("after GPU clear, first pixel = %u %u %u %u (expect ~64 128 191 255)\n", px[0], px[1], px[2], px[3]);
    AHardwareBuffer_unlock(ahb, nullptr);

    // --- 5. QNN registers the same buffer and executes ----------------------------------------------------------
    void* htp = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
    if (!htp) {
        std::printf("libQnnHtp.so not found (run from the QNN directory)\n");
        return 1;
    }
    auto get_providers = reinterpret_cast<GetProvidersFn>(::dlsym(htp, "QnnInterface_getProviders"));
    const void** providers = nullptr;
    uint32_t provider_count = 0;
    if (get_providers(&providers, &provider_count) != 0 || provider_count == 0) return 1;
    const auto& api = static_cast<const QnnInterface_t*>(providers[0])->QNN_INTERFACE_VER_NAME;
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t qdev = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    if (api.backendCreate(nullptr, nullptr, &backend) != 0) return 1;
    QnnHtpDevice_CustomConfig_t htp_cfg = {};
    htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_SOC;
    htp_cfg.socModel = 88;
    QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
    dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
    dev_cfg.customConfig = &htp_cfg;
    const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
    if (api.deviceCreate(nullptr, dev_cfgs, &qdev) != 0) return 1;

    void* model = ::dlopen("libqnn_mem.so", RTLD_NOW | RTLD_LOCAL);
    if (!model) {
        std::printf("libqnn_mem.so not found\n");
        return 1;
    }
    auto compose = reinterpret_cast<ComposeFn>(::dlsym(model, "QnnModel_composeGraphs"));
    GraphInfo** graphs = nullptr;
    uint32_t num_graphs = 0;
    if (api.contextCreate(backend, qdev, nullptr, &context) != 0) return 1;
    if (compose(backend, api, context, nullptr, 0, &graphs, &num_graphs, true, nullptr, QNN_LOG_LEVEL_ERROR) != 0) {
        std::printf("compose failed\n");
        return 1;
    }
    if (api.graphFinalize(graphs[0]->graph, nullptr, nullptr) != 0) return 1;

    const int fd = [] (AHardwareBuffer* b) {
        void* lib = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        auto fn = lib ? reinterpret_cast<GetNativeHandleFn>(::dlsym(lib, "AHardwareBuffer_getNativeHandle")) : nullptr;
        const NativeHandleLayout* h = fn ? fn(b) : nullptr;
        return (h && h->numFds > 0) ? h->data[0] : -1;
    }(ahb);
    uint32_t dims[4] = {1, kHeight, kWidth, kChannels};
    Qnn_MemDescriptor_t mem = QNN_MEM_DESCRIPTOR_INIT;
    mem.memShape.numDim = 4;
    mem.memShape.dimSize = dims;
    mem.dataType = QNN_DATATYPE_UINT_8;
    mem.memType = QNN_MEM_TYPE_DMA_BUF;
    mem.dmaBufInfo.fd = fd;
    Qnn_MemHandle_t handle = nullptr;
    const uint64_t reg = api.memRegister(context, &mem, 1, &handle);
    std::printf("QNN register of the Vulkan-owned buffer: rc=0x%llx %s\n", static_cast<unsigned long long>(reg),
                reg == 0 ? "OK" : "FAILED");
    if (reg != 0) return 1;

    Qnn_Tensor_t in = graphs[0]->inputTensors[0];
    in.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
    in.v1.memHandle = handle;
    std::vector<uint8_t> out_buf(512 * 512 * 16);
    Qnn_Tensor_t out = graphs[0]->outputTensors[0];
    out.v1.memType = QNN_TENSORMEMTYPE_RAW;
    out.v1.clientBuf.data = out_buf.data();
    out.v1.clientBuf.dataSize = static_cast<uint32_t>(out_buf.size());
    Qnn_Tensor_t ins[1] = {in};
    Qnn_Tensor_t outs[1] = {out};
    const uint64_t exec = api.graphExecute(graphs[0]->graph, ins, 1, outs, 1, nullptr, nullptr);
    std::printf("graphExecute on the Vulkan-owned buffer: rc=0x%llx\n", static_cast<unsigned long long>(exec));

    api.memDeRegister(&handle, 1);
    if (api.contextFree) api.contextFree(context, nullptr);
    if (api.deviceFree) api.deviceFree(qdev);
    if (api.backendFree) api.backendFree(backend);
    vkDestroyCommandPool(device, pool, nullptr);
    vkDestroyImage(device, image, nullptr);
    vkFreeMemory(device, memory, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
    AHardwareBuffer_release(ahb);
    std::printf("VERDICT=%s\n", (exec == 0) ? "BRIDGE_OK" : "EXEC_FAILED");
    std::fflush(stdout);
    return 0;
}

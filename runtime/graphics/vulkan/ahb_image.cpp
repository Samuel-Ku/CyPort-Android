#include "ahb_image.hpp"

#include <android/hardware_buffer.h>
#include <dlfcn.h>

#include <cstring>

#include "../../core/logger.hpp"

namespace cyport::gfx::vk {
namespace {

constexpr const char* kTag = "AhbImage";

struct NativeHandleLayout {
    int version;
    int numFds;
    int numInts;
    int data[0];
};
using GetNativeHandleFn = const NativeHandleLayout* (*)(AHardwareBuffer*);

int native_fd(AHardwareBuffer* buffer) {
    // AHardwareBuffer_getNativeHandle is not in the NDK headers: it is resolved from libandroid at run time.
    static GetNativeHandleFn fn = [] {
        void* lib = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        return lib ? reinterpret_cast<GetNativeHandleFn>(::dlsym(lib, "AHardwareBuffer_getNativeHandle")) : nullptr;
    }();
    if (!fn) return -1;
    const NativeHandleLayout* h = fn(buffer);
    return (h && h->numFds > 0) ? h->data[0] : -1;
}

}  // namespace

AhbImage::~AhbImage() {
    destroy();
}

bool AhbImage::create(VkPhysicalDevice physical, VkDevice device, const Desc& desc) {
    destroy();
    if (!device || desc.width == 0 || desc.height == 0) return false;

    AHardwareBuffer_Desc ahb_desc = {};
    ahb_desc.width = desc.width;
    ahb_desc.height = desc.height;
    ahb_desc.layers = 1;
    ahb_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    ahb_desc.usage = desc.usage;
    AHardwareBuffer* ahb = nullptr;
    if (AHardwareBuffer_allocate(&ahb_desc, &ahb) != 0 || !ahb) {
        CYP_LOGW(kTag, "AHardwareBuffer_allocate(%ux%u, usage 0x%llx) failed", desc.width, desc.height,
                 static_cast<unsigned long long>(desc.usage));
        return false;
    }
    AHardwareBuffer_Desc got = {};
    AHardwareBuffer_describe(ahb, &got);
    if (got.stride != got.width && !desc.allow_padded) {
        // A padded row would feed the NPU graph shifted pixels; refuse it and let the caller fall back rather than
        // produce a wrong picture.
        CYP_LOGW(kTag, "gralloc padded %ux%u to stride %u: not usable for the NPU path (not sampling this buffer)",
                 got.width, got.height, got.stride);
        AHardwareBuffer_release(ahb);
        return false;
    }

    auto get_props = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!get_props) {
        CYP_LOGW(kTag, "driver has no vkGetAndroidHardwareBufferPropertiesANDROID");
        AHardwareBuffer_release(ahb);
        return false;
    }

    VkAndroidHardwareBufferPropertiesANDROID props = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    if (get_props(device, ahb, &props) != VK_SUCCESS) {
        CYP_LOGW(kTag, "vkGetAndroidHardwareBufferPropertiesANDROID failed");
        AHardwareBuffer_release(ahb);
        return false;
    }

    VkExternalMemoryImageCreateInfo external = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

    VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.pNext = &external;
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_info.extent = {got.width, got.height, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(device, &image_info, nullptr, &image) != VK_SUCCESS) {
        CYP_LOGW(kTag, "vkCreateImage for the imported AHardwareBuffer failed");
        AHardwareBuffer_release(ahb);
        return false;
    }

    VkMemoryRequirements req = {};
    vkGetImageMemoryRequirements(device, image, &req);
    uint32_t type_index = UINT32_MAX;
    for (uint32_t i = 0; i < 32; ++i) {
        const bool ahb_ok = (props.memoryTypeBits & (1u << i)) != 0;
        const bool img_ok = (req.memoryTypeBits & (1u << i)) != 0;
        if (ahb_ok && img_ok) {
            type_index = i;
            break;
        }
    }
    if (type_index == UINT32_MAX) {
        CYP_LOGW(kTag, "no memory type is both AHardwareBuffer-compatible and image-compatible");
        vkDestroyImage(device, image, nullptr);
        AHardwareBuffer_release(ahb);
        return false;
    }

    VkImportAndroidHardwareBufferInfoANDROID import_info = {
        VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    import_info.buffer = ahb;
    VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &import_info;
    dedicated.image = image;
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.pNext = &dedicated;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = type_index;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(device, &alloc, nullptr, &memory) != VK_SUCCESS) {
        CYP_LOGW(kTag, "vkAllocateMemory for the imported AHardwareBuffer failed");
        vkDestroyImage(device, image, nullptr);
        AHardwareBuffer_release(ahb);
        return false;
    }
    if (vkBindImageMemory(device, image, memory, 0) != VK_SUCCESS) {
        CYP_LOGW(kTag, "vkBindImageMemory for the imported AHardwareBuffer failed");
        vkFreeMemory(device, memory, nullptr);
        vkDestroyImage(device, image, nullptr);
        AHardwareBuffer_release(ahb);
        return false;
    }

    VkImageView view = VK_NULL_HANDLE;
    if (desc.sampled) {
        VkImageViewCreateInfo view_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view_info.image = image;
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
        view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device, &view_info, nullptr, &view) != VK_SUCCESS) {
            CYP_LOGW(kTag, "vkCreateImageView for the imported AHardwareBuffer failed");
            vkFreeMemory(device, memory, nullptr);
            vkDestroyImage(device, image, nullptr);
            AHardwareBuffer_release(ahb);
            return false;
        }
    }

    ahb_ = ahb;
    device_ = device;
    image_ = image;
    memory_ = memory;
    view_ = view;
    fd_ = native_fd(ahb);
    width_ = got.width;
    height_ = got.height;
    stride_ = got.stride;
    (void)physical;
    CYP_LOGI(kTag, "shared %ux%u (stride %u, fd %d) imported into Vulkan", width_, height_, stride_, fd_);
    return true;
}

void AhbImage::destroy() {
    // The NPU must let go first: its memory handle points at this allocation and its context refers to the Vulkan image
    // on some paths, so deregistering after the image is gone is what crashed in the first probe.
    if (hook_ && ahb_) {
        hook_(hook_user_);
        hook_ = nullptr;
        hook_user_ = nullptr;
    }
    if (view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(device_, view_, nullptr);
        view_ = VK_NULL_HANDLE;
    }
    if (image_ != VK_NULL_HANDLE) {
        vkDestroyImage(device_, image_, nullptr);
        image_ = VK_NULL_HANDLE;
    }
    if (memory_ != VK_NULL_HANDLE) {
        vkFreeMemory(device_, memory_, nullptr);
        memory_ = VK_NULL_HANDLE;
    }
    if (ahb_) {
        AHardwareBuffer_release(static_cast<AHardwareBuffer*>(ahb_));
        ahb_ = nullptr;
    }
    fd_ = -1;
    width_ = height_ = stride_ = 0;
}

}  // namespace cyport::gfx::vk

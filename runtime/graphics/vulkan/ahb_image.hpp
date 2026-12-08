#pragma once

// The Android platform types (VkImportAndroidHardwareBufferInfoANDROID and friends) only exist when the platform macro
// is set before vulkan.h.
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <cstdint>

struct AHardwareBuffer;

namespace cyport::gfx::vk {

// One allocation shared by the GPU and the NPU.
//
// The AHardwareBuffer is the single owner of the memory: Vulkan imports it as a VkImage (no copy), the NPU registers
// the same file descriptor as a DMA-BUF memory handle, and the renderer samples the Vulkan image. Everything is
// reference-counted in this object, and the destructor enforces the order the device demands:
//
//   NPU hook (QnnMem_deRegister)  ->  VkImageView / VkImage / VkDeviceMemory  ->  AHardwareBuffer_release
//
// Reversing it crashes (measured on the POCO F8 Ultra: freeing the image while the QNN context still holds the buffer
// segfaults at exit), and a resolution change destroys nothing until the NPU has been deregistered - hence the hook.
//
// gralloc may pad the row: a 512-wide RGBA buffer came back with stride 768. A padded allocation cannot feed the NPU
// graph (its tensors assume tight rows), so create() refuses it unless the caller explicitly allows padding; 960 and
// 1920 wide buffers come back with stride == width on this device.
class AhbImage {
public:
    using ReleaseHook = void (*)(void* user);

    AhbImage() = default;
    ~AhbImage();
    AhbImage(const AhbImage&) = delete;
    AhbImage& operator=(const AhbImage&) = delete;

    struct Desc {
        uint32_t width = 0;
        uint32_t height = 0;
        // AHardwareBuffer usage bits: GPU_SAMPLED_IMAGE | GPU_FRAMEBUFFER for a render target that the GPU samples
        // back, plus CPU_READ_OFTEN | CPU_WRITE_OFTEN. The CPU bits are not optional: registration with the HTP backend
        // is rejected without them (measured, 0x1f41 with CUSTOM, refused usage masks with ION/DMA-BUF).
        uint64_t usage = 0;
        bool sampled = true;   // create a VkImageView for the composite pass
        bool allow_padded = false;  // accept stride != width (the NPU path must then handle the padding itself)
    };

    // Allocates the AHardwareBuffer and imports it into Vulkan. Returns false with the reason logged when the driver
    // lacks VK_ANDROID_external_memory_android_hardware_buffer or gralloc pads an allocation the caller cannot use.
    bool create(VkPhysicalDevice physical, VkDevice device, const Desc& desc);
    void destroy();

    // Called before any Vulkan object goes away: the NPU deregisters its memory handles here. Set by the upscaler when
    // it registers the buffer; cleared automatically on destroy.
    void set_release_hook(ReleaseHook fn, void* user) {
        hook_ = fn;
        hook_user_ = user;
    }

    bool valid() const { return ahb_ != nullptr; }
    void* ahb() const { return ahb_; }
    int fd() const { return fd_; }
    VkImage image() const { return image_; }
    VkImageView view() const { return view_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t stride() const { return stride_; }
    bool padded() const { return stride_ != width_; }

private:
    void* ahb_ = nullptr;
    VkDevice device_ = VK_NULL_HANDLE;
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    ReleaseHook hook_ = nullptr;
    void* hook_user_ = nullptr;
    int fd_ = -1;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t stride_ = 0;
};

}  // namespace cyport::gfx::vk

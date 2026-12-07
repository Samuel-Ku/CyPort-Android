#pragma once

// Vulkan 1.4 presentation-timing extensions for builds against older SDK headers. The Android NDK 26.3 header is
// Vulkan 1.3 (VK_HEADER_VERSION 237) and has no VK_KHR_present_id2 / VK_KHR_present_wait2 / VK_EXT_present_timing;
// the SM8850 drivers expose all three. Only the types the runtime uses are declared, and only when the SDK header
// does not have them. Structure-type values are from the Vulkan registry (VK_EXT_present_timing rev 3).
#include <vulkan/vulkan.h>

#ifndef VK_KHR_calibrated_timestamps
// Vulkan 1.3 SDK headers have VK_EXT_calibrated_timestamps only; the KHR name is the same enum.
typedef VkTimeDomainEXT VkTimeDomainKHR;
#endif

namespace cyport::gfx::vk::present_ext {

constexpr VkStructureType kPresentId2 = static_cast<VkStructureType>(1000479001);
constexpr VkStructureType kPhysicalDevicePresentId2Features = static_cast<VkStructureType>(1000479002);
constexpr VkStructureType kPresentWait2Info = static_cast<VkStructureType>(1000480002);
constexpr VkStructureType kPhysicalDevicePresentWait2Features = static_cast<VkStructureType>(1000480001);
constexpr VkStructureType kPresentTimingInfo = static_cast<VkStructureType>(1000208004);
constexpr VkStructureType kPresentTimingsInfo = static_cast<VkStructureType>(1000208003);
constexpr VkStructureType kPhysicalDevicePresentTimingFeatures = static_cast<VkStructureType>(1000208000);
constexpr VkStructureType kPresentTimingSurfaceCapabilities = static_cast<VkStructureType>(1000208008);
constexpr VkStructureType kSwapchainTimingProperties = static_cast<VkStructureType>(1000208001);
constexpr VkStructureType kPastPresentationTimingInfo = static_cast<VkStructureType>(1000208005);
constexpr VkStructureType kPastPresentationTimingProperties = static_cast<VkStructureType>(1000208006);
constexpr VkStructureType kPastPresentationTiming = static_cast<VkStructureType>(1000208007);

#ifndef VK_KHR_present_id2
#define VK_KHR_present_id2 1
#define VK_KHR_PRESENT_ID_2_EXTENSION_NAME "VK_KHR_present_id2"
typedef struct VkPresentId2KHR {
    VkStructureType sType;
    const void* pNext;
    uint32_t swapchainCount;
    const uint64_t* pPresentIds;
} VkPresentId2KHR;
typedef struct VkPhysicalDevicePresentId2FeaturesKHR {
    VkStructureType sType;
    void* pNext;
    VkBool32 presentId2;
} VkPhysicalDevicePresentId2FeaturesKHR;
#endif

#ifndef VK_KHR_present_wait2
#define VK_KHR_present_wait2 1
#define VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME "VK_KHR_present_wait2"
typedef struct VkPhysicalDevicePresentWait2FeaturesKHR {
    VkStructureType sType;
    void* pNext;
    VkBool32 presentWait2;
} VkPhysicalDevicePresentWait2FeaturesKHR;
typedef struct VkPresentWait2InfoKHR {
    VkStructureType sType;
    const void* pNext;
    uint64_t presentId;
    uint64_t timeout;
} VkPresentWait2InfoKHR;
typedef VkResult (VKAPI_PTR *PFN_vkWaitForPresent2KHR)(VkDevice, VkSwapchainKHR, const VkPresentWait2InfoKHR*);
#endif

#ifndef VK_EXT_present_timing
#define VK_EXT_present_timing 1
#define VK_EXT_PRESENT_TIMING_EXTENSION_NAME "VK_EXT_present_timing"
typedef enum VkPresentStageFlagBitsEXT {
    VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT = 0x00000001,
    VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT = 0x00000002,
    VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT = 0x00000004,
    VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT = 0x00000008,
    VK_PRESENT_STAGE_FLAG_BITS_MAX_ENUM_EXT = 0x7FFFFFFF
} VkPresentStageFlagBitsEXT;
typedef VkFlags VkPresentStageFlagsEXT;

typedef struct VkPhysicalDevicePresentTimingFeaturesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 presentTiming;
    VkBool32 presentAtAbsoluteTime;
    VkBool32 presentAtRelativeTime;
} VkPhysicalDevicePresentTimingFeaturesEXT;
typedef struct VkPresentTimingSurfaceCapabilitiesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 presentTimingSupported;
    VkBool32 presentAtAbsoluteTimeSupported;
    VkBool32 presentAtRelativeTimeSupported;
    VkPresentStageFlagsEXT presentStageQueries;
} VkPresentTimingSurfaceCapabilitiesEXT;
typedef struct VkSwapchainTimingPropertiesEXT {
    VkStructureType sType;
    void* pNext;
    uint64_t refreshDuration;
    uint64_t refreshInterval;
} VkSwapchainTimingPropertiesEXT;
typedef struct VkPresentTimingInfoEXT {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    uint64_t targetTime;
    uint64_t timeDomainId;
    VkPresentStageFlagsEXT presentStageQueries;
    VkPresentStageFlagsEXT targetTimeDomainPresentStage;
} VkPresentTimingInfoEXT;
typedef struct VkPresentTimingsInfoEXT {
    VkStructureType sType;
    const void* pNext;
    uint32_t swapchainCount;
    const VkPresentTimingInfoEXT* pTimingInfos;
} VkPresentTimingsInfoEXT;
typedef struct VkPastPresentationTimingInfoEXT {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    VkSwapchainKHR swapchain;
} VkPastPresentationTimingInfoEXT;
typedef struct VkPresentStageTimeEXT {
    VkPresentStageFlagsEXT stage;
    uint64_t time;
} VkPresentStageTimeEXT;
typedef struct VkPastPresentationTimingEXT {
    VkStructureType sType;
    void* pNext;
    uint64_t presentId;
    uint64_t targetTime;
    uint32_t presentStageCount;
    VkPresentStageTimeEXT* pPresentStages;
    VkTimeDomainKHR timeDomain;
    uint64_t timeDomainId;
    VkBool32 reportComplete;
} VkPastPresentationTimingEXT;
typedef struct VkPastPresentationTimingPropertiesEXT {
    VkStructureType sType;
    void* pNext;
    uint64_t timingPropertiesCounter;
    uint64_t timeDomainsCounter;
    uint32_t presentationTimingCount;
    VkPastPresentationTimingEXT* pPresentationTimings;
} VkPastPresentationTimingPropertiesEXT;
typedef VkResult (VKAPI_PTR *PFN_vkGetSwapchainTimingPropertiesEXT)(VkDevice, VkSwapchainKHR, VkSwapchainTimingPropertiesEXT*, uint64_t*);
typedef VkResult (VKAPI_PTR *PFN_vkGetPastPresentationTimingEXT)(VkDevice, const VkPastPresentationTimingInfoEXT*, VkPastPresentationTimingPropertiesEXT*);
#endif

}  // namespace cyport::gfx::vk::present_ext

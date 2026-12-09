// Adreno Neural Fusion support probe: the definitive answer to "can this phone do Qualcomm's neural SR / frame
// generation?".
//
// ANF is the SDK that would replace our hand-written upscaler with an official Vulkan technique: neural super
// resolution (jittered low-res colour + depth + motion vectors -> high-res colour) and neural frame generation. Its
// README says "Snapdragon 8 Elite Gen 6 and Higher", and this phone is Gen 5, so the question is decided by the runtime,
// not by the README: ANF exposes IsTechniqueSupported() together with the exact Vulkan extensions and queue flags each
// technique needs.
//
// The probe prints, in order: the required instance extensions, the required device extensions and queue flags, the
// required resource labels with their formats (that is what a real integration would have to allocate), and finally the
// verdict per technique.
//
// Build: tools/anf_probe.sh (downloads the SDK into /tmp/anf, compiles for arm64, pushes and runs on the device).
//
// Usage on the device: ./anf_probe [path/to/libanf.so]   (default: ./libanf.so)
#include <dlfcn.h>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "anf.h"
#include "anf_fg.h"
#include "anf_sr.h"
#include "anf_types.h"
#include "anf_types_vk.h"

namespace {

bool g_verbose = true;

void log_callback(AnfLogLevel level, const char* message) {
    if (!g_verbose && level > ANF_LOG_LEVEL_WARNING) return;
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

bool has_instance_extension(const char* name) {
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> exts(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, exts.data());
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

struct TechniqueInfo {
    AnfTechniqueId id = ANF_TECHNIQUE_ID_SR_TEMPORAL;
    const char* name = "";
    bool requirements_ok = false;
    std::vector<std::string> instance_exts;
    std::vector<std::string> device_exts;
    VkQueueFlags queue_flags = 0;
    bool supported = false;
    AnfResult support_result = ANF_RESULT_ERROR;
};

void print_resource_requirements(const AnfFunctions& anf, AnfInstance instance, const AnfTechniqueRequirements* req,
                                 AnfTechniqueId id) {
    if (req->pRequiredResources == nullptr || req->numRequiredResources == 0) return;
    std::printf("  resources:\n");
    for (uint32_t i = 0; i < req->numRequiredResources; ++i) {
        const AnfResourceLabel label = req->pRequiredResources[i];
        const AnfResourceRequirements* res = nullptr;
        const AnfResult rc = anf.QueryTechniqueResourceRequirements(instance, id, label, &res);
        if (rc != ANF_RESULT_SUCCESS || res == nullptr) {
            std::printf("    label %u: %s\n", static_cast<unsigned>(label), result_name(rc));
            continue;
        }
        // Formats and resource type live in the base structure; the Vulkan part adds the usage flags and the external
        // memory requirement.
        const auto* vkreq = reinterpret_cast<const AnfResourceVulkanApiRequirements*>(res->pClientApiRequirements);
        std::printf("    label %u: type %u, %u format(s)", static_cast<unsigned>(label),
                    static_cast<unsigned>(res->resourceType), res->numSupportedFormats);
        for (uint32_t f = 0; f < res->numSupportedFormats && f < 6; ++f) {
            std::printf(" %u", static_cast<unsigned>(res->pSupportedFormats[f]));
        }
        if (vkreq != nullptr) {
            std::printf(", usage 0x%x", static_cast<unsigned>(vkreq->imageUsageFlags));
            if (vkreq->externalMemoryType != 0) {
                std::printf(", external memory 0x%x", static_cast<unsigned>(vkreq->externalMemoryType));
            }
        }
        std::printf("\n");
    }
}

bool collect_requirements(const AnfFunctions& anf, AnfInstance instance, TechniqueInfo& info) {
    const AnfTechniqueRequirements* req = nullptr;
    const AnfResult rc = anf.QueryTechniqueRequirements(instance, info.id, &req);
    if (rc != ANF_RESULT_SUCCESS || req == nullptr || req->header.type != ANF_STYPE_TECHNIQUE_REQUIREMENTS) {
        std::printf("[%s] QueryTechniqueRequirements: %s\n", info.name, result_name(rc));
        return false;
    }
    const AnfStructHeader* api_req = req->pClientApiRequirements;
    if (api_req == nullptr || api_req->type != ANF_STYPE_TECHNIQUE_VULKAN_API_REQUIREMENTS) {
        std::printf("[%s] client API requirements are not Vulkan\n", info.name);
        return false;
    }
    const auto* vk = reinterpret_cast<const AnfTechniqueVulkanApiRequirements*>(api_req);
    for (uint32_t i = 0; i < vk->numInstanceExtensions; ++i) info.instance_exts.emplace_back(vk->ppInstanceExtensions[i]);
    for (uint32_t i = 0; i < vk->numDeviceExtensions; ++i) info.device_exts.emplace_back(vk->ppDeviceExtensions[i]);
    info.queue_flags = vk->techniqueQueueFlags;

    std::printf("[%s] required instance extensions (%u):\n", info.name, vk->numInstanceExtensions);
    for (const auto& e : info.instance_exts) std::printf("    %s\n", e.c_str());
    std::printf("[%s] required device extensions (%u):\n", info.name, vk->numDeviceExtensions);
    for (const auto& e : info.device_exts) std::printf("    %s\n", e.c_str());
    std::printf("[%s] queue flags: 0x%x\n", info.name, static_cast<unsigned>(vk->techniqueQueueFlags));
    print_resource_requirements(anf, instance, req, info.id);
    info.requirements_ok = true;
    return true;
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
        std::printf("GetAnfFunctions not found: %s\n", ::dlerror());
        return 2;
    }
    AnfFunctions anf{};
    get_functions(&anf);
    if (anf.CreateInstance == nullptr || anf.QueryTechniqueRequirements == nullptr || anf.IsTechniqueSupported == nullptr) {
        std::printf("the ANF function table is incomplete\n");
        return 2;
    }
    if (anf.QueryAnfVersion != nullptr) {
        AnfVersion version{};
        if (anf.QueryAnfVersion(&version) == ANF_RESULT_SUCCESS) {
            std::printf("ANF version %u.%u.%u\n", static_cast<unsigned>(version.major),
                        static_cast<unsigned>(version.minor), static_cast<unsigned>(version.build));
        }
    }

    AnfInstanceCreateInfo instance_info{};
    instance_info.header.type = ANF_STYPE_INSTANCE_CREATE_INFO;
    instance_info.clientApi = ANF_CLIENT_API_VULKAN;
    instance_info.logLevel = ANF_LOG_LEVEL_WARNING;
    instance_info.logMessageCallback = &log_callback;
    AnfInstance instance{};
    const AnfResult rc = anf.CreateInstance(&instance_info, &instance);
    std::printf("CreateInstance: %s\n", result_name(rc));
    if (rc != ANF_RESULT_SUCCESS) return 1;

    TechniqueInfo sr{ANF_TECHNIQUE_ID_SR_TEMPORAL, "SR"};
    TechniqueInfo fg{ANF_TECHNIQUE_ID_FG_TEMPORAL, "FG"};
    collect_requirements(anf, instance, sr);
    collect_requirements(anf, instance, fg);

    // Vulkan instance with the union of the required instance extensions.
    std::vector<const char*> instance_exts;
    auto add_unique = [](std::vector<const char*>& v, const std::vector<std::string>& src) {
        for (const auto& e : src) {
            bool present = false;
            for (const char* existing : v) present = present || (std::strcmp(existing, e.c_str()) == 0);
            if (!present) v.push_back(e.c_str());
        }
    };
    if (sr.requirements_ok) add_unique(instance_exts, sr.instance_exts);
    if (fg.requirements_ok) add_unique(instance_exts, fg.instance_exts);
    std::vector<const char*> enabled_instance_exts;
    for (const char* e : instance_exts) {
        const bool available = has_instance_extension(e);
        std::printf("instance extension %s: %s\n", e, available ? "available" : "MISSING");
        if (available) enabled_instance_exts.push_back(e);
    }

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(enabled_instance_exts.size());
    ici.ppEnabledExtensionNames = enabled_instance_exts.data();
    VkInstance vk_instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &vk_instance) != VK_SUCCESS) {
        std::printf("vkCreateInstance failed\n");
        return 1;
    }

    uint32_t device_count = 0;
    vkEnumeratePhysicalDevices(vk_instance, &device_count, nullptr);
    std::vector<VkPhysicalDevice> devices(device_count);
    vkEnumeratePhysicalDevices(vk_instance, &device_count, devices.data());
    if (devices.empty()) {
        std::printf("no Vulkan device\n");
        return 1;
    }
    VkPhysicalDevice physical = devices[0];
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical, &props);
    std::printf("device: %s (Vulkan %u.%u.%u)\n", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
                VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));

    // Device extensions: the union, filtered to what the driver actually exposes.
    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> avail(ext_count);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &ext_count, avail.data());
    std::vector<const char*> device_exts;
    auto device_has = [&](const char* name) {
        for (const auto& e : avail) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };
    std::vector<std::string> all_device_exts;
    if (sr.requirements_ok) {
        for (const auto& e : sr.device_exts) all_device_exts.push_back(e);
    }
    if (fg.requirements_ok) {
        for (const auto& e : fg.device_exts) all_device_exts.push_back(e);
    }
    for (const auto& e : all_device_exts) {
        const bool available = device_has(e.c_str());
        if (!available) std::printf("device extension %s: MISSING (technique cannot run)\n", e.c_str());
        bool duplicate = false;
        for (const char* existing : device_exts) duplicate = duplicate || (std::strcmp(existing, e.c_str()) == 0);
        if (available && !duplicate) device_exts.push_back(e.c_str());
    }

    // A queue family that satisfies every required queue flag.
    const VkQueueFlags needed = (sr.requirements_ok ? sr.queue_flags : 0u) | (fg.requirements_ok ? fg.queue_flags : 0u);
    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; ++i) {
        if ((families[i].queueFlags & needed) == needed) {
            family = i;
            break;
        }
    }
    if (family == UINT32_MAX) {
        std::printf("no queue family with flags 0x%x: the techniques cannot run\n", static_cast<unsigned>(needed));
        return 1;
    }
    std::printf("queue family %u (flags 0x%x) satisfies 0x%x\n", family,
                static_cast<unsigned>(families[family].queueFlags), static_cast<unsigned>(needed));

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(device_exts.size());
    dci.ppEnabledExtensionNames = device_exts.data();
    VkDevice device = VK_NULL_HANDLE;
    if (vkCreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) {
        std::printf("vkCreateDevice failed with the ANF extensions enabled\n");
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
    const AnfResult set_rc = anf.SetInstanceClientAPIAdapterInfo(instance, &adapter.header);
    std::printf("SetInstanceClientAPIAdapterInfo: %s\n", result_name(set_rc));

    for (TechniqueInfo* t : {&sr, &fg}) {
        if (!t->requirements_ok) {
            std::printf("\nVERDICT %s: NO REQUIREMENTS (technique unknown to this runtime)\n", t->name);
            continue;
        }
        t->support_result = anf.IsTechniqueSupported(instance, t->id, &adapter.header);
        t->supported = t->support_result == ANF_RESULT_SUCCESS;
        std::printf("\nVERDICT %s: %s (%s)\n", t->name, t->supported ? "SUPPORTED" : "NOT SUPPORTED",
                    result_name(t->support_result));
    }

    anf.DestroyInstance(instance);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(vk_instance, nullptr);
    ::dlclose(lib);
    std::printf("\nVERDICT_ANY=%s\n", (sr.supported || fg.supported) ? "ANF_USABLE" : "ANF_UNAVAILABLE");
    return 0;
}

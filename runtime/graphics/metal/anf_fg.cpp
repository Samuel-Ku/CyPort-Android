#include "anf_fg.hpp"

#include <dlfcn.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "../../core/logger.hpp"
#include "anf_public/anf.h"
#include "anf_public/anf_fg.h"
#include "anf_public/anf_types.h"
#include "anf_public/anf_types_vk.h"

namespace cyport::gfx::metal::anf_fg {
namespace {

constexpr const char* kTag = "ANF";

struct State {
    bool enabled = false;
    void* lib = nullptr;
    AnfFunctions api{};
    AnfInstance instance = nullptr;
    std::string reason;
};

State& state() {
    static State s;
    return s;
}

void log_callback(AnfLogLevel level, const char* message) {
    if (message == nullptr) return;
    if (level <= ANF_LOG_LEVEL_WARNING) {
        CYP_LOGW(kTag, "%s", message);
    } else {
        CYP_LOGI(kTag, "%s", message);
    }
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

// Resolves the directory this library lives in, where libanf.so is packaged next to it.
std::string library_dir() {
    Dl_info info = {};
    if (::dladdr(reinterpret_cast<void*>(&configure), &info) && info.dli_fname != nullptr) {
        const std::string path(info.dli_fname);
        const size_t slash = path.rfind('/');
        if (slash != std::string::npos) return path.substr(0, slash);
    }
    return {};
}

}  // namespace

void configure(bool enabled) {
    State& s = state();
    if (s.enabled || !enabled) {
        if (!enabled) s.reason = "disabled by config";
        return;
    }
    s.enabled = true;

    const std::string dir = library_dir();
    const std::string path = dir.empty() ? "libanf.so" : dir + "/libanf.so";
    s.lib = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (s.lib == nullptr) {
        s.reason = "libanf.so not loadable";
        CYP_LOGW(kTag, "frame generation unavailable: %s (%s)", path.c_str(), ::dlerror());
        return;
    }
    auto get_functions = reinterpret_cast<void (*)(AnfFunctions*)>(::dlsym(s.lib, "GetAnfFunctions"));
    if (get_functions == nullptr) {
        s.reason = "GetAnfFunctions missing";
        CYP_LOGW(kTag, "frame generation unavailable: GetAnfFunctions not found");
        return;
    }
    get_functions(&s.api);
    if (s.api.CreateInstance == nullptr || s.api.QueryTechniqueRequirements == nullptr ||
        s.api.IsTechniqueSupported == nullptr || s.api.CreateTechnique == nullptr) {
        s.reason = "incomplete ANF function table";
        CYP_LOGW(kTag, "frame generation unavailable: the ANF function table is incomplete");
        return;
    }

    AnfVersion version{};
    if (s.api.QueryAnfVersion != nullptr && s.api.QueryAnfVersion(&version) == ANF_RESULT_SUCCESS) {
        CYP_LOGI(kTag, "Adreno Neural Fusion %u.%u.%u", static_cast<unsigned>(version.major),
                 static_cast<unsigned>(version.minor), static_cast<unsigned>(version.build));
    }

    AnfInstanceCreateInfo create_info{};
    create_info.header.type = ANF_STYPE_INSTANCE_CREATE_INFO;
    create_info.clientApi = ANF_CLIENT_API_VULKAN;
    create_info.logLevel = ANF_LOG_LEVEL_WARNING;
    create_info.logMessageCallback = &log_callback;
    const AnfResult rc = s.api.CreateInstance(&create_info, &s.instance);
    if (rc != ANF_RESULT_SUCCESS || s.instance == nullptr) {
        s.reason = "CreateInstance failed";
        CYP_LOGW(kTag, "frame generation unavailable: CreateInstance %s", result_name(rc));
        return;
    }

    // The requirements are printed once: they name the Vulkan extensions and the resource formats the technique wants,
    // which is exactly what the renderer side of the integration has to provide.
    const AnfTechniqueRequirements* req = nullptr;
    const AnfResult req_rc = s.api.QueryTechniqueRequirements(s.instance, ANF_TECHNIQUE_ID_FG_TEMPORAL, &req);
    if (req_rc != ANF_RESULT_SUCCESS || req == nullptr) {
        s.reason = "FG requirements unavailable";
        CYP_LOGW(kTag, "frame generation unavailable: QueryTechniqueRequirements %s", result_name(req_rc));
        return;
    }
    const auto* vk_req = reinterpret_cast<const AnfTechniqueVulkanApiRequirements*>(req->pClientApiRequirements);
    if (vk_req != nullptr) {
        std::string device_exts;
        for (uint32_t i = 0; i < vk_req->numDeviceExtensions; ++i) {
            device_exts += device_exts.empty() ? "" : ", ";
            device_exts += vk_req->ppDeviceExtensions[i];
        }
        CYP_LOGI(kTag, "FG requirements: %u resource label(s), queue flags 0x%x, device extensions: %s",
                 req->numRequiredResources, static_cast<unsigned>(vk_req->techniqueQueueFlags),
                 device_exts.empty() ? "none" : device_exts.c_str());
    }
    s.reason.clear();
    CYP_LOGI(kTag, "frame generation ready (technique created later, once the Vulkan device exists)");
}

bool configured() {
    State& s = state();
    return s.enabled && s.lib != nullptr && s.instance != nullptr && s.reason.empty();
}

std::string status_text() {
    State& s = state();
    if (!s.enabled) return "disabled by config";
    if (!s.reason.empty()) return "unavailable: " + s.reason;
    if (!configured()) return "loading";
    return "ready (FG technique query passed)";
}

}  // namespace cyport::gfx::metal::anf_fg

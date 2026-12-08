#include "npu_upscaler.hpp"

#include <dlfcn.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "../../core/logger.hpp"

// QAIRT is not vendored (its headers are not redistributable with this port), so the module compiles to a stub unless
// the build points at a local SDK copy. A build without them still starts the game: the upscaler simply reports
// unavailable, exactly like a missing frame-generation library.
#if __has_include("QnnInterface.h")
#define CYP_HAVE_QNN 1
#include <android/hardware_buffer.h>

#include "QnnBackend.h"
#include "QnnContext.h"
#include "QnnDevice.h"
#include "QnnGraph.h"
#include "QnnHtpDevice.h"
#include "QnnHtpDeviceConfigShared.h"
#include "QnnInterface.h"
#include "QnnMem.h"
#include "QnnTypes.h"
#else
#define CYP_HAVE_QNN 0
#endif

namespace cyport::gfx::npu {
namespace {

constexpr const char* kTag = "NPU";

struct State {
    Config cfg;
    std::atomic<bool> armed{false};
    std::atomic<bool> have_buffers{false};
    std::string reason;      // why the upscaler is not armed, or the last failure
    std::string last_shape;  // "WxH" of the bound buffers, for the panel
};

State& state() {
    static State s;
    return s;
}

std::mutex& lock() {
    static std::mutex m;
    return m;
}

bool enabled() {
    return state().cfg.enabled;
}

#if CYP_HAVE_QNN

using GetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);
using ComposeFn = int (*)(Qnn_BackendHandle_t, QNN_INTERFACE_VER_TYPE, Qnn_ContextHandle_t, const void*, uint32_t,
                          void***, uint32_t*, bool, QnnLog_Callback_t, QnnLog_Level_t);
using FreeGraphsFn = int (*)(void**, uint32_t);

// GraphInfo_t as the model wrapper declares it: the qti model API is stable across releases.
struct GraphInfo {
    Qnn_GraphHandle_t graph;
    const char* graphName;
    Qnn_Tensor_t* inputTensors;
    uint32_t numInputTensors;
    Qnn_Tensor_t* outputTensors;
    uint32_t numOutputTensors;
};

struct Qnn {
    void* htp = nullptr;                 // libQnnHtp.so
    void* model = nullptr;               // libqnn_anime.so
    void* android = nullptr;             // libandroid.so, for AHardwareBuffer_getNativeHandle
    QNN_INTERFACE_VER_TYPE api{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    Qnn_Tensor_t input{};
    Qnn_Tensor_t output{};
    Qnn_MemHandle_t in_mem = nullptr;
    Qnn_MemHandle_t out_mem = nullptr;
    FreeGraphsFn free_graphs = nullptr;
    void** graphs = nullptr;
};

Qnn& qnn() {
    static Qnn q;
    return q;
}

struct NativeHandleLayout {
    int version;
    int numFds;
    int numInts;
    int data[0];
};
using GetNativeHandleFn = const NativeHandleLayout* (*)(AHardwareBuffer*);

int buffer_fd(AHardwareBuffer* buffer) {
    auto& q = qnn();
    if (!q.android) return -1;
    auto get_native_handle = reinterpret_cast<GetNativeHandleFn>(::dlsym(q.android, "AHardwareBuffer_getNativeHandle"));
    if (!get_native_handle) return -1;
    const NativeHandleLayout* h = get_native_handle(buffer);
    return (h && h->numFds > 0) ? h->data[0] : -1;
}

// Registers one AHardwareBuffer as a DMA-BUF memory handle. Measured on the POCO F8 Ultra: QNN_MEM_TYPE_CUSTOM with
// QnnHtpMem_SharedBufferConfig_t is rejected (0x1f41), ION/DMA-BUF with the raw fd works (~1 ms).
Qnn_MemHandle_t register_buffer(Qnn_ContextHandle_t context, AHardwareBuffer* buffer, uint32_t w, uint32_t h,
                                uint32_t channels, uint64_t* rc_out) {
    const int fd = buffer_fd(buffer);
    if (fd < 0) {
        if (rc_out) *rc_out = ~0ull;
        return nullptr;
    }
    uint32_t dims[4] = {1, h, w, channels};
    Qnn_MemDescriptor_t mem = QNN_MEM_DESCRIPTOR_INIT;
    mem.memShape.numDim = 4;
    mem.memShape.dimSize = dims;
    mem.memShape.shapeConfig = nullptr;
    mem.dataType = QNN_DATATYPE_UINT_8;
    mem.memType = QNN_MEM_TYPE_DMA_BUF;
    mem.dmaBufInfo.fd = fd;
    mem.dmaBufInfo.data = nullptr;  // the backend maps from the fd; a CPU mapping would defeat the handoff
    Qnn_MemHandle_t handle = nullptr;
    const uint64_t rc = qnn().api.memRegister(context, &mem, 1, &handle);
    if (rc_out) *rc_out = rc;
    return rc == 0 ? handle : nullptr;
}

void clear_buffers_locked() {
    auto& q = qnn();
    if (q.in_mem) {
        q.api.memDeRegister(&q.in_mem, 1);
        q.in_mem = nullptr;
    }
    if (q.out_mem) {
        q.api.memDeRegister(&q.out_mem, 1);
        q.out_mem = nullptr;
    }
}

Qnn_Tensor_t tensor_with_handle(const Qnn_Tensor_t& described, Qnn_MemHandle_t handle) {
    Qnn_Tensor_t t = described;
    t.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
    t.v1.memHandle = handle;
    return t;
}

bool open_libraries(Config& cfg) {
    auto& q = qnn();
    const std::string dir = cfg.lib_dir.empty() ? std::string() : cfg.lib_dir + "/";
    q.android = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    q.htp = ::dlopen((dir + "libQnnHtp.so").c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!q.htp) {
        state().reason = std::string("libQnnHtp.so: ") + (dlerror() ? dlerror() : "not found");
        return false;
    }
    auto get_providers = reinterpret_cast<GetProvidersFn>(::dlsym(q.htp, "QnnInterface_getProviders"));
    const void** providers = nullptr;
    uint32_t count = 0;
    if (!get_providers || get_providers(&providers, &count) != 0 || count == 0) {
        state().reason = "QnnInterface_getProviders failed";
        return false;
    }
    q.api = static_cast<const QnnInterface_t*>(providers[0])->QNN_INTERFACE_VER_NAME;

    q.model = ::dlopen((dir + cfg.model_name).c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!q.model) {
        state().reason = cfg.model_name + ": " + (dlerror() ? dlerror() : "not found");
        return false;
    }
    return true;
}

bool build_graph(Config& cfg) {
    auto& q = qnn();
    if (q.api.backendCreate(nullptr, nullptr, &q.backend) != 0 || !q.backend) {
        state().reason = "QnnBackend_create failed";
        return false;
    }
    // The HTP device must be created with an architecture or SoC config, otherwise device-level features (and the
    // performance infrastructure) are unavailable.
    QnnHtpDevice_CustomConfig_t htp_cfg = {};
    htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_SOC;
    htp_cfg.socModel = 88;  // SM8850 / Hexagon v81
    QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
    dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
    dev_cfg.customConfig = &htp_cfg;
    const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
    if (q.api.deviceCreate(nullptr, dev_cfgs, &q.device) != 0 || !q.device) {
        state().reason = "QnnDevice_create failed";
        return false;
    }
    if (q.api.contextCreate(q.backend, q.device, nullptr, &q.context) != 0 || !q.context) {
        state().reason = "QnnContext_create failed";
        return false;
    }
    auto compose = reinterpret_cast<ComposeFn>(::dlsym(q.model, "QnnModel_composeGraphs"));
    q.free_graphs = reinterpret_cast<FreeGraphsFn>(::dlsym(q.model, "QnnModel_freeGraphsInfo"));
    if (!compose) {
        state().reason = "model has no QnnModel_composeGraphs";
        return false;
    }
    uint32_t num_graphs = 0;
    if (compose(q.backend, q.api, q.context, nullptr, 0, &q.graphs, &num_graphs, true, nullptr, QNN_LOG_LEVEL_ERROR) !=
            0 ||
        num_graphs == 0) {
        state().reason = "composeGraphs failed";
        return false;
    }
    // The wrapper returns an array of GraphInfo pointers; one graph is all we ship.
    auto* info = reinterpret_cast<GraphInfo**>(q.graphs)[0];
    q.graph = info->graph;
    const uint64_t fin = q.api.graphFinalize(q.graph, nullptr, nullptr);
    if (fin != 0) {
        state().reason = "graphFinalize failed";
        return false;
    }
    if (info->numInputTensors != 1 || info->numOutputTensors < 1) {
        state().reason = "the graph must have one input and at least one output";
        return false;
    }
    q.input = info->inputTensors[0];
    q.output = info->outputTensors[0];
    return true;
}

#endif  // CYP_HAVE_QNN

}  // namespace

void configure(const Config& cfg) {
    std::lock_guard<std::mutex> guard(lock());
    State& s = state();
    s.cfg = cfg;
    s.armed = false;
    s.have_buffers = false;
    s.reason.clear();
    if (!cfg.enabled) {
        CYP_LOGI(kTag, "NPU upscaler: disabled by config");
        return;
    }
#if CYP_HAVE_QNN
    if (cfg.model_name.empty() || cfg.lib_dir.empty()) {
        s.reason = "no model configured";
        CYP_LOGI(kTag, "NPU upscaler: %s; unavailable in this run", s.reason.c_str());
        return;
    }
    if (!open_libraries(s.cfg) || !build_graph(s.cfg)) {
        CYP_LOGW(kTag, "NPU upscaler: unavailable in this run (%s)", s.reason.c_str());
        return;
    }
    s.armed = true;
    CYP_LOGI(kTag, "NPU upscaler armed: HTP graph for %ux%u frames", s.cfg.width, s.cfg.height);
#else
    s.reason = "built without QAIRT headers";
    CYP_LOGI(kTag, "NPU upscaler: %s; unavailable in this run", s.reason.c_str());
#endif
}

void configure_from_environment() {
    Config cfg;
    const char* flag = ::getenv("CYPORT_NPU_UPSCALE");
    cfg.enabled = flag && flag[0] && flag[0] != '0';
    cfg.model_name = "libqnn_anime.so";
    // The module ships in libcyport.so, which the loader must map from the app's native library directory: that is where
    // the QNN libraries and the model sit too.
    Dl_info info = {};
    if (::dladdr(reinterpret_cast<void*>(&configure_from_environment), &info) && info.dli_fname) {
        const std::string path(info.dli_fname);
        const size_t slash = path.rfind('/');
        if (slash != std::string::npos) cfg.lib_dir = path.substr(0, slash);
    }
    if (const char* wh = ::getenv("CYPORT_NPU_FRAME")) {
        // "WxH" of the upscaler's input; the graph is compiled for exactly one size.
        const unsigned w = static_cast<unsigned>(::strtoul(wh, nullptr, 10));
        const char* x = ::strchr(wh, 'x');
        const unsigned h = x ? static_cast<unsigned>(::strtoul(x + 1, nullptr, 10)) : 0;
        cfg.width = w;
        cfg.height = h;
    }
    configure(cfg);
}

bool armed() {
    return state().armed.load();
}

bool wanted() {
    return enabled() && state().armed.load() && state().have_buffers.load();
}

const char* engine_name() {
    return "NPU";
}

std::string status_text() {
    const State& s = state();
    if (!s.cfg.enabled) return "off";
    if (!s.armed) return "!" + (s.reason.empty() ? std::string("unavailable") : s.reason);
    if (!s.have_buffers) return "armed, no buffers";
    return "running " + s.last_shape;
}

bool set_buffers(void* input, void* output) {
    std::lock_guard<std::mutex> guard(lock());
    State& s = state();
    if (!s.armed || !input || !output) return false;
#if CYP_HAVE_QNN
    auto& q = qnn();
    clear_buffers_locked();
    uint64_t rc_in = 0, rc_out = 0;
    q.in_mem = register_buffer(q.context, static_cast<AHardwareBuffer*>(input), s.cfg.width, s.cfg.height, 4, &rc_in);
    q.out_mem = register_buffer(q.context, static_cast<AHardwareBuffer*>(output), s.cfg.width, s.cfg.height, 4, &rc_out);
    if (!q.in_mem || !q.out_mem) {
        s.reason = "memRegister failed";
        CYP_LOGW(kTag, "NPU upscaler: buffer registration failed (in 0x%llx, out 0x%llx)",
                 static_cast<unsigned long long>(rc_in), static_cast<unsigned long long>(rc_out));
        clear_buffers_locked();
        return false;
    }
    s.last_shape = std::to_string(s.cfg.width) + "x" + std::to_string(s.cfg.height);
    s.have_buffers = true;
    return true;
#else
    (void)input;
    (void)output;
    return false;
#endif
}

void clear_buffers() {
    std::lock_guard<std::mutex> guard(lock());
#if CYP_HAVE_QNN
    clear_buffers_locked();
#endif
    state().have_buffers = false;
}

bool upscale() {
    if (!wanted()) return false;
#if CYP_HAVE_QNN
    auto& q = qnn();
    Qnn_Tensor_t in[1] = {tensor_with_handle(q.input, q.in_mem)};
    Qnn_Tensor_t out[1] = {tensor_with_handle(q.output, q.out_mem)};
    // Synchronous for now: the present path calls this on its own thread and the graph is ~1 ms. executeAsync with a
    // callback lands with the render integration, where the frame ring hides the latency.
    const uint64_t rc = q.api.graphExecute(q.graph, in, 1, out, 1, nullptr, nullptr);
    if (rc != 0) {
        state().reason = "graphExecute failed";
        return false;
    }
    return true;
#else
    return false;
#endif
}

}  // namespace cyport::gfx::npu

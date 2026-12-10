#include "npu_upscaler.hpp"
#include "shadow_input.hpp"

#include <dlfcn.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <memory>
#include <cstdarg>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "../../core/logger.hpp"
#include "../vulkan/ahb_image.hpp"

#if __has_include("QnnInterface.h")
#define CYP_HAVE_QNN 1
#include <android/hardware_buffer.h>

#include "QnnBackend.h"
#include "QnnContext.h"
#include "QnnDevice.h"
#include "QnnGraph.h"
#include "QnnHtpDevice.h"
#include "QnnInterface.h"
#include "QnnMem.h"
#include "QnnTypes.h"
#else
#define CYP_HAVE_QNN 0
#endif

#if CYP_HAVE_QNN && (__has_include("QnnSystemInterface.h") || __has_include("System/QnnSystemInterface.h"))
#define CYP_HAVE_QNN_SHADOW 1
#include <android/log.h>
#include <linux/futex.h>
#include <sys/syscall.h>

#include "QnnHtpCommon.h"
#if __has_include("System/QnnSystemInterface.h")
#include "System/QnnSystemInterface.h"
#else
#include "QnnSystemInterface.h"
#endif
#else
#define CYP_HAVE_QNN_SHADOW 0
#endif

namespace cyport::gfx::npu {
namespace {

constexpr const char* kTag = "NPU";
constexpr int kSlots = 2;

struct Slot {
    vk::AhbImage input;
    vk::AhbImage residual;
#if CYP_HAVE_QNN
    Qnn_MemHandle_t in_mem = nullptr;
    Qnn_MemHandle_t out_mem = nullptr;
    Qnn_Tensor_t in_tensor{};
    Qnn_Tensor_t out_tensor{};
#endif
    std::atomic<int> state{static_cast<int>(SlotState::Free)};
};

struct State {
    Config cfg;
    RingConfig ring;
    bool ring_created = false;
    Slot slots[kSlots];
    std::atomic<bool> armed{false};
    std::atomic<uint32_t> frames{0};
    std::atomic<uint32_t> failures{0};
    bool from_binary = false;  // the graph came from an AOT context binary: tensor shapes are filled at create_ring
    std::string reason;  // why the upscaler is not armed, or the last failure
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


// One NPU job: a slot index and the exported sync fence of the submit that filled its input image.
struct Job {
    int slot = -1;
    int sync_fd = -1;
};

std::deque<Job>& jobs() {
    static std::deque<Job> q;
    return q;
}
std::mutex& jobs_mtx() {
    static std::mutex m;
    return m;
}
std::condition_variable& jobs_cv() {
    static std::condition_variable cv;
    return cv;
}
std::atomic<bool>& worker_stop() {
    static std::atomic<bool> stop{false};
    return stop;
}
std::thread& worker() {
    static std::thread t;
    return t;
}

#if CYP_HAVE_QNN

using GetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);
using ComposeFn = int (*)(Qnn_BackendHandle_t, QNN_INTERFACE_VER_TYPE, Qnn_ContextHandle_t, const void*, uint32_t,
                          void***, uint32_t*, bool, QnnLog_Callback_t, QnnLog_Level_t);

struct GraphInfo {
    Qnn_GraphHandle_t graph;
    const char* graphName;
    Qnn_Tensor_t* inputTensors;
    uint32_t numInputTensors;
    Qnn_Tensor_t* outputTensors;
    uint32_t numOutputTensors;
};

struct Qnn {
    void* htp = nullptr;
    void* model = nullptr;
    QNN_INTERFACE_VER_TYPE api{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    void** graphs = nullptr;
};

Qnn& qnn() {
    static Qnn q;
    return q;
}

// Waits for the GPU's fence (poll on the exported SYNC_FD), then runs the graph on the slot. Owning the fence descriptor
// is why it is closed here and nowhere else.
void worker_run() {
    while (!worker_stop().load()) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(jobs_mtx());
            jobs_cv().wait(lk, [] { return worker_stop().load() || !jobs().empty(); });
            if (worker_stop().load()) break;
            job = jobs().front();
            jobs().pop_front();
        }
        if (job.sync_fd >= 0) {
            struct pollfd pfd = {job.sync_fd, POLLIN, 0};
            const int r = ::poll(&pfd, 1, 1000);
            ::close(job.sync_fd);
            if (r != 1 || !(pfd.revents & POLLIN) || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                abandon_slot(job.slot);
                continue;
            }
        }
        Slot& s = state().slots[job.slot];
        Qnn_Tensor_t in[1] = {s.in_tensor};
        Qnn_Tensor_t out[1] = {s.out_tensor};
        const uint64_t rc = qnn().api.graphExecute(qnn().graph, in, 1, out, 1, nullptr, nullptr);
        if (rc != 0) {
            state().failures.fetch_add(1);
            s.state.store(static_cast<int>(SlotState::Free));  // do not stall the ring on a failed execute
            continue;
        }
        s.state.store(static_cast<int>(SlotState::Ready));
        state().frames.fetch_add(1);
    }
}

// QNN's own log lines (the graph wrapper explains exactly which node failed validation and why) were being discarded
// by passing a null callback; forwarding them into the runtime log is what makes a compose failure diagnosable.
void qnn_log_callback(const char* fmt, QnnLog_Level_t level, uint64_t /*timestamp*/, va_list args) {
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    if (level <= QNN_LOG_LEVEL_ERROR) {
        CYP_LOGE(kTag, "QNN: %s", buf);
    } else {
        CYP_LOGW(kTag, "QNN: %s", buf);
    }
}

bool open_libraries(const Config& cfg) {
    auto& q = qnn();
    // The cDSP's FastRPC driver loads the skel from ADSP_LIBRARY_PATH in the app's own context, so it must hold the app's
    // native library directory and nothing else: adding the vendor RFSA paths fails on HyperOS with an SELinux denial
    // (untrusted_app may not search /vendor/dsp), which the DSP reports as a device config error.
    if (!cfg.lib_dir.empty() && cfg.pd != PdMode::System) {
        ::setenv("ADSP_LIBRARY_PATH", cfg.lib_dir.c_str(), 1);
        CYP_LOGI(kTag, "ADSP_LIBRARY_PATH=%s", ::getenv("ADSP_LIBRARY_PATH"));
    } else {
        CYP_LOGI(kTag, "ADSP_LIBRARY_PATH left to the driver (system skel)");
    }
    const std::string dir = cfg.lib_dir.empty() ? std::string() : cfg.lib_dir + "/";
    // Preload the DSP stub into the global namespace: libQnnHtp.so opens it by bare name, and inside the app's linker
    // namespace that lookup can miss even though the file sits next to it.
    if (!cfg.lib_dir.empty()) {
        if (void* stub = ::dlopen((dir + "libQnnHtpV81Stub.so").c_str(), RTLD_NOW | RTLD_GLOBAL)) {
            CYP_LOGI(kTag, "DSP stub preloaded");
        } else {
            CYP_LOGW(kTag, "DSP stub preload failed: %s", dlerror() ? dlerror() : "?");
        }
    }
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

bool build_graph() {
    auto& q = qnn();
    const uint64_t rc_backend = q.api.backendCreate(nullptr, nullptr, &q.backend);
    if (rc_backend != 0 || !q.backend) {
        state().reason = "QnnBackend_create failed";
        CYP_LOGW(kTag, "backendCreate rc=0x%llx", static_cast<unsigned long long>(rc_backend));
        return false;
    }
    // The process domain is chosen by the trial: the SDK ships only an unsigned skel, so Signed can only work against a
    // vendor-signed skel, while System lets the driver look for the device's own.
    QnnHtpDevice_CustomConfig_t htp_cfg = {};
    if (state().cfg.pd == PdMode::Signed) {
        htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_SIGNEDPD;
        htp_cfg.useSignedProcessDomain.deviceId = 0;
        htp_cfg.useSignedProcessDomain.useSignedProcessDomain = true;
        CYP_LOGI(kTag, "DSP process domain: signed");
    } else {
        htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
        htp_cfg.arch.deviceId = 0;
        htp_cfg.arch.arch = QNN_HTP_DEVICE_ARCH_V81;
        CYP_LOGI(kTag, "DSP process domain: %s", state().cfg.pd == PdMode::System ? "system skel" : "unsigned");
    }
    QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
    dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
    dev_cfg.customConfig = &htp_cfg;
    const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
    const uint64_t rc_device = q.api.deviceCreate(nullptr, dev_cfgs, &q.device);
    if (rc_device != 0 || !q.device) {
        state().reason = "QnnDevice_create failed";
        CYP_LOGW(kTag, "deviceCreate rc=0x%llx", static_cast<unsigned long long>(rc_device));
        return false;
    }
    return true;
}

// Creates the context and the graph for one frame size. The AOT context binary is compiled for exactly one
// resolution, so it is picked by size; without one the graph is composed from the model library instead.
bool open_graph(uint32_t width, uint32_t height) {
    auto& q = qnn();
    const uint64_t rc_context = q.api.contextCreate(q.backend, q.device, nullptr, &q.context);
    if (rc_context != 0 || !q.context) {
        state().reason = "QnnContext_create failed";
        CYP_LOGW(kTag, "contextCreate rc=0x%llx", static_cast<unsigned long long>(rc_context));
        return false;
    }
    // Direct graph creation first: the wrapper hides its error code, and the code is what names the cause.
    {
        Qnn_GraphHandle_t probe = nullptr;
        const uint64_t rc_gc = q.api.graphCreate(q.context, "cyport_probe", nullptr, &probe);
        CYP_LOGW(kTag, "graphCreate probe rc=0x%llx (context=%p)", static_cast<unsigned long long>(rc_gc),
                 static_cast<void*>(q.context));
        // The graph is left alone: freeing it would need the interface's graphFree, which this version does not expose.
    }

    // AOT: if a context binary ships next to the libraries, load it instead of composing a graph on the device. The
    // pre-compiled graph needs only the execution process domain, which is the path a normal app can take.
    std::vector<uint8_t> binary;
    {
        const std::string& lib_dir = state().cfg.lib_dir;
        const std::string prefix = lib_dir.empty() ? std::string() : lib_dir + "/";
        // The AOT graph is compiled for one resolution: prefer the binary built for this frame size, and only then the
        // generic one (which then has to match, or the graph rejects the tensors).
        std::string path = prefix + "anime_" + std::to_string(width) + "x" + std::to_string(height) + ".bin";
        if (FILE* probe = std::fopen(path.c_str(), "rb")) {
            std::fclose(probe);
        } else {
            path = prefix + "anime.bin";
            if (FILE* generic = std::fopen(path.c_str(), "rb")) {
                std::fclose(generic);
                CYP_LOGW(kTag, "no anime_%ux%u.bin: using anime.bin, whose graph must match this size", width, height);
            }
        }
        FILE* f = std::fopen(path.c_str(), "rb");
        if (f) {
            std::fseek(f, 0, SEEK_END);
            const long size = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            binary.resize(static_cast<size_t>(size > 0 ? size : 0));
            if (!binary.empty() && std::fread(binary.data(), 1, binary.size(), f) == binary.size()) {
                CYP_LOGI(kTag, "context binary: %zu bytes", binary.size());
            } else {
                binary.clear();
            }
            std::fclose(f);
        }
    }
    if (!binary.empty()) {
        const uint64_t rc_bin = q.api.contextCreateFromBinary(q.backend, q.device, nullptr, binary.data(), binary.size(),
                                                              &q.context, nullptr);
        CYP_LOGW(kTag, "contextCreateFromBinary rc=0x%llx", static_cast<unsigned long long>(rc_bin));
        if (rc_bin == 0 && q.context) {
            const uint64_t rc_retrieve = q.api.graphRetrieve(q.context, "anime", &q.graph);
            CYP_LOGW(kTag, "graphRetrieve rc=0x%llx", static_cast<unsigned long long>(rc_retrieve));
            if (rc_retrieve == 0 && q.graph) {
                // The tensors are the model's: the input is RGBA uint8, the output the 16-channel residual.
                Qnn_Tensor_t in{};
                in.version = QNN_TENSOR_VERSION_1;
                in.v1.id = 0;
                in.v1.name = "input_0";
                in.v1.type = QNN_TENSOR_TYPE_APP_WRITE;
                in.v1.dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER;
                in.v1.dataType = QNN_DATATYPE_UFIXED_POINT_8;
                in.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_UNDEFINED;
                for (int i = 0; i < kSlots; ++i) {
                    state().slots[i].in_tensor = in;
                    Qnn_Tensor_t out{};
                    out.version = QNN_TENSOR_VERSION_1;
                    out.v1.name = "output_0";
                    out.v1.type = QNN_TENSOR_TYPE_APP_READ;
                    out.v1.dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER;
                    out.v1.dataType = QNN_DATATYPE_UFIXED_POINT_8;
                    out.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_UNDEFINED;
                    state().slots[i].out_tensor = out;
                }
                CYP_LOGI(kTag, "graph retrieved from the AOT context binary");
                state().from_binary = true;
                return true;
            }
            state().reason = "graphRetrieve failed";
        } else {
            state().reason = "contextCreateFromBinary failed";
        }
        // No AOT graph: fall through to composing from the model library.
    }

    auto compose = reinterpret_cast<ComposeFn>(::dlsym(q.model, "QnnModel_composeGraphs"));
    if (!compose) {
        state().reason = "model has no QnnModel_composeGraphs";
        return false;
    }
    uint32_t num_graphs = 0;
    // The model wrapper explains a failure with printf, which an Android app's stdout throws away. Capture it around
    // the call so a compose failure is diagnosable from the log rather than a bare error code.
    int saved_stdout = ::dup(STDOUT_FILENO);
    int out_pipe[2] = {-1, -1};
    if (saved_stdout >= 0 && ::pipe(out_pipe) == 0) {
        ::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(out_pipe[1]);
    }
    const int rc_compose =
        compose(q.backend, q.api, q.context, nullptr, 0, &q.graphs, &num_graphs, true, &qnn_log_callback,
                QNN_LOG_LEVEL_ERROR);
    if (saved_stdout >= 0 && out_pipe[0] >= 0) {
        std::fflush(stdout);
        ::dup2(saved_stdout, STDOUT_FILENO);
        ::close(saved_stdout);
        char captured[4096];
        const ssize_t n = ::read(out_pipe[0], captured, sizeof(captured) - 1);
        ::close(out_pipe[0]);
        if (n > 0) {
            captured[n] = '\0';
            CYP_LOGW(kTag, "composeGraphs said: %s", captured);
        }
    }
    if (rc_compose != 0 || num_graphs == 0) {
        state().reason = "composeGraphs failed";
        CYP_LOGW(kTag, "composeGraphs rc=%d graphs=%u model=%s", rc_compose, num_graphs, state().cfg.model_name.c_str());
        return false;
    }
    auto* info = reinterpret_cast<GraphInfo**>(q.graphs)[0];
    q.graph = info->graph;
    if (q.api.graphFinalize(q.graph, nullptr, nullptr) != 0) {
        state().reason = "graphFinalize failed";
        return false;
    }
    if (info->numInputTensors != 1 || info->numOutputTensors < 1) {
        state().reason = "the graph must have one input and at least one output";
        return false;
    }
    for (int i = 0; i < kSlots; ++i) {
        state().slots[i].in_tensor = info->inputTensors[0];
        state().slots[i].out_tensor = info->outputTensors[0];
    }
    return true;
}

// Registers one AHardwareBuffer as a DMA-BUF memory handle. QNN_MEM_TYPE_CUSTOM with QnnHtpMem_SharedBufferConfig_t is
// rejected by this backend (0x1f41); ION/DMA-BUF with the raw fd works (~1 ms, measured).
Qnn_MemHandle_t register_ahb(vk::AhbImage& image, uint32_t w, uint32_t h, uint32_t channels) {
    if (image.fd() < 0) return nullptr;
    uint32_t dims[4] = {1, h, w, channels};
    Qnn_MemDescriptor_t mem = QNN_MEM_DESCRIPTOR_INIT;
    mem.memShape.numDim = 4;
    mem.memShape.dimSize = dims;
    mem.memShape.shapeConfig = nullptr;
    mem.dataType = QNN_DATATYPE_UINT_8;
    mem.memType = QNN_MEM_TYPE_DMA_BUF;
    mem.dmaBufInfo.fd = image.fd();
    mem.dmaBufInfo.data = nullptr;
    Qnn_MemHandle_t handle = nullptr;
    if (qnn().api.memRegister(qnn().context, &mem, 1, &handle) != 0) return nullptr;
    return handle;
}

void deregister_slot(void* user) {
    auto* slot = static_cast<Slot*>(user);
    if (!slot) return;
    if (slot->in_mem) {
        qnn().api.memDeRegister(&slot->in_mem, 1);
        slot->in_mem = nullptr;
    }
    if (slot->out_mem) {
        qnn().api.memDeRegister(&slot->out_mem, 1);
        slot->out_mem = nullptr;
    }
}

#endif  // CYP_HAVE_QNN

#if CYP_HAVE_QNN_SHADOW
constexpr const char* kShadowTag = "NPU_SHADOW";
constexpr uint32_t kShadowInBytes = kShadowWidth * kShadowHeight * 4;
constexpr uint32_t kShadowOutBytes = kShadowWidth * kShadowHeight * 16;

enum class ShadowPhase : uint32_t { Off, Idle, Claimed, Queued };
struct ShadowJob {
    const void* packed_rgb;
    void (*release)(int);
    int slot;
};
// Single mailbox; Queued holds ownership until the synchronous execute and release callback both return.
// These globals are trivially destructible: the detached worker never joins the Vulkan/legacy teardown.
alignas(4) constinit std::atomic<ShadowPhase> g_shadow_phase{ShadowPhase::Off};
// The Android libc++ lock-free atomic occupies exactly one futex word.
static_assert(decltype(g_shadow_phase)::is_always_lock_free && sizeof(g_shadow_phase) == 4);
constinit ShadowJob g_shadow_job{};

struct ShadowLibrary {
    void* handle;
    ~ShadowLibrary() { if (handle) ::dlclose(handle); }
};

struct ShadowModel {
    std::string graph_name;
    uint32_t input_id = 0;
    uint32_t output_id = 0;
};

template <typename Tensor>
bool verify_shadow_tensor(const Tensor& t, Qnn_TensorType_t type, uint32_t channels) {
    const auto& q = t.quantizeParams;
    const uint32_t* d = t.dimensions;
    return t.type == type && t.dataFormat == QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER &&
           t.dataType == QNN_DATATYPE_UFIXED_POINT_8 && t.rank == 4 && d &&
           d[0] == 1 && d[1] == kShadowHeight && d[2] == kShadowWidth && d[3] == channels &&
           q.encodingDefinition == QNN_DEFINITION_DEFINED &&
           q.quantizationEncoding == QNN_QUANTIZATION_ENCODING_SCALE_OFFSET &&
           q.scaleOffsetEncoding.scale == 1.0f / 255.0f && q.scaleOffsetEncoding.offset == 0;
}

bool verify_shadow_tensor(const Qnn_Tensor_t& t, Qnn_TensorType_t type, uint32_t channels, uint32_t& id) {
    switch (t.version) {
    case QNN_TENSOR_VERSION_1:
        if (!verify_shadow_tensor(t.v1, type, channels)) return false;
        id = t.v1.id;
        return true;
    case QNN_TENSOR_VERSION_2:
        if (!verify_shadow_tensor(t.v2, type, channels)) return false;
        if (const uint8_t* dyn = t.v2.isDynamicDimensions; dyn && (dyn[0] || dyn[1] || dyn[2] || dyn[3]))
            return false;
        id = t.v2.id;
        return true;
    default:
        return false;
    }
}

template <typename Graph>
bool verify_shadow_graph(const Graph& graph, ShadowModel& model) {
    if (!graph.graphName || !*graph.graphName || graph.numGraphInputs != 1 || graph.numGraphOutputs != 1 ||
        !graph.graphInputs || !graph.graphOutputs ||
        !verify_shadow_tensor(graph.graphInputs[0], QNN_TENSOR_TYPE_APP_WRITE, 4, model.input_id) ||
        !verify_shadow_tensor(graph.graphOutputs[0], QNN_TENSOR_TYPE_APP_READ, 16, model.output_id) ||
        model.input_id == model.output_id)
        return false;
    model.graph_name = graph.graphName;
    return true;
}

template <typename Binary>
bool verify_shadow_binary(const Binary& info, ShadowModel& model) {
    if (info.backendId != QNN_BACKEND_ID_HTP || info.numGraphs != 1 || !info.graphs) return false;
    const auto& graph = info.graphs[0];
    switch (graph.version) {
    case QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_1: return verify_shadow_graph(graph.graphInfoV1, model);
    case QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2: return verify_shadow_graph(graph.graphInfoV2, model);
    case QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3: return verify_shadow_graph(graph.graphInfoV3, model);
    default: return false;
    }
}

bool read_shadow_metadata(const std::string& dir, const std::vector<uint8_t>& data, ShadowModel& model) {
    const ShadowLibrary lib{::dlopen((dir + "libQnnSystem.so").c_str(), RTLD_NOW | RTLD_LOCAL)};
    if (!lib.handle) return false;
    const auto get_providers = reinterpret_cast<decltype(&QnnSystemInterface_getProviders)>(
        ::dlsym(lib.handle, "QnnSystemInterface_getProviders"));
    const QnnSystemInterface_t** providers = nullptr;
    uint32_t count = 0;
    if (!get_providers || get_providers(&providers, &count) != QNN_SUCCESS || !providers) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const auto* p = providers[i];
        if (!p || p->systemApiVersion.major != QNN_SYSTEM_API_VERSION_MAJOR ||
            p->systemApiVersion.minor < QNN_SYSTEM_API_VERSION_MINOR) continue;
        const auto& api = p->QNN_SYSTEM_INTERFACE_VER_NAME;
        if (!api.systemContextCreate || !api.systemContextGetMetaData || !api.systemContextFree) continue;
        QnnSystemContext_Handle_t handle = nullptr;
        if (api.systemContextCreate(&handle) != QNN_SUCCESS || !handle) return false;
        const std::unique_ptr<void, decltype(api.systemContextFree)> context(handle, api.systemContextFree);
        const QnnSystemContext_BinaryInfo_t* info = nullptr;
        if (api.systemContextGetMetaData(handle, data.data(), data.size(), &info) != QNN_SUCCESS || !info) return false;
        switch (info->version) {
        case QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_1: return verify_shadow_binary(info->contextBinaryInfoV1, model);
        case QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2: return verify_shadow_binary(info->contextBinaryInfoV2, model);
        case QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3: return verify_shadow_binary(info->contextBinaryInfoV3, model);
        default: return false;
        }
    }
    return false;
}

bool read_shadow_file(const std::string& dir, const char* name, std::vector<uint8_t>& data) {
    // Android extracts this under a library name, but it is read as data, never dlopened.
    FILE* file = std::fopen((dir + name).c_str(), "rb");
    if (!file) return false;
    const std::unique_ptr<FILE, decltype(&std::fclose)> close_file(file, &std::fclose);
    if (std::fseek(file, 0, SEEK_END) != 0) return false;
    const long bytes = std::ftell(file);
    if (bytes <= 0 || bytes > 64 * 1024 * 1024 || std::fseek(file, 0, SEEK_SET) != 0) return false;
    data.resize(static_cast<size_t>(bytes));
    return std::fread(data.data(), 1, data.size(), file) == data.size();
}

struct ShadowBackend {
    // Keep the v81 stub in the lookup namespace while the HTP backend is live, just as on the legacy path.
    ShadowLibrary stub{nullptr};
    ShadowLibrary htp{nullptr};
    QNN_INTERFACE_VER_TYPE api{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;

    ~ShadowBackend() {
        if (context) api.contextFree(context, nullptr);
        if (device) api.deviceFree(device);
        if (backend) api.backendFree(backend);
    }

    bool open(const std::string& dir, PdMode pd, const std::vector<uint8_t>& data, const ShadowModel& model) {
        stub.handle = ::dlopen((dir + "libQnnHtpV81Stub.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
        htp.handle = ::dlopen((dir + "libQnnHtp.so").c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!htp.handle) return false;
        const auto get_providers = reinterpret_cast<decltype(&QnnInterface_getProviders)>(
            ::dlsym(htp.handle, "QnnInterface_getProviders"));
        const QnnInterface_t** providers = nullptr;
        uint32_t count = 0;
        if (!get_providers || get_providers(&providers, &count) != QNN_SUCCESS || !providers) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const auto* p = providers[i];
            if (!p || p->backendId != QNN_BACKEND_ID_HTP || p->apiVersion.coreApiVersion.major != QNN_API_VERSION_MAJOR ||
                p->apiVersion.coreApiVersion.minor < QNN_API_VERSION_MINOR) continue;
            api = p->QNN_INTERFACE_VER_NAME;
            break;
        }
        if (!api.backendCreate || !api.deviceCreate || !api.contextCreateFromBinary || !api.graphRetrieve ||
            !api.graphExecute || !api.backendFree || !api.deviceFree || !api.contextFree) return false;

        QnnHtpDevice_CustomConfig_t htp_cfg{};
        if (pd == PdMode::Signed) {
            htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_SIGNEDPD;
            htp_cfg.useSignedProcessDomain.deviceId = 0;
            htp_cfg.useSignedProcessDomain.useSignedProcessDomain = true;
        } else {
            htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
            htp_cfg.arch.deviceId = 0;
            htp_cfg.arch.arch = QNN_HTP_DEVICE_ARCH_V81;
        }
        QnnDevice_Config_t cfg = QNN_DEVICE_CONFIG_INIT;
        cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
        cfg.customConfig = &htp_cfg;
        const QnnDevice_Config_t* cfgs[] = {&cfg, nullptr};
        Qnn_ErrorHandle_t rc;
        const char* stage = "backendCreate";
        if ((rc = api.backendCreate(nullptr, nullptr, &backend)) == QNN_SUCCESS && backend) {
            stage = "deviceCreate";
            if ((rc = api.deviceCreate(nullptr, cfgs, &device)) == QNN_SUCCESS && device) {
                stage = "contextCreateFromBinary";
                if ((rc = api.contextCreateFromBinary(backend, device, nullptr, data.data(), data.size(),
                                                      &context, nullptr)) == QNN_SUCCESS && context) {
                    stage = "graphRetrieve";
                    if ((rc = api.graphRetrieve(context, model.graph_name.c_str(), &graph)) == QNN_SUCCESS && graph)
                        return true;
                }
            }
        }
        __android_log_print(ANDROID_LOG_WARN, kShadowTag, "%s failed: 0x%llx", stage,
                            static_cast<unsigned long long>(rc));
        return false;
    }
};

Qnn_Tensor_t shadow_tensor(uint32_t id, Qnn_TensorType_t type, uint32_t* dims, void* data, uint32_t bytes) {
    // Rebuild client descriptors from the validated contract; System's metadata storage is already gone.
    Qnn_Tensor_t t = QNN_TENSOR_INIT;
    t.v1.id = id;
    t.v1.type = type;
    t.v1.dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER;
    t.v1.dataType = QNN_DATATYPE_UFIXED_POINT_8;
    t.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
    t.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
    t.v1.quantizeParams.scaleOffsetEncoding = {1.0f / 255.0f, 0};
    t.v1.rank = 4;
    t.v1.dimensions = dims;
    t.v1.memType = QNN_TENSORMEMTYPE_RAW;
    t.v1.clientBuf = {data, bytes};
    return t;
}

void shadow_run(const std::string& dir, PdMode pd) {
    // Use logcat directly: the worker can be alive while the common C++ logger is being torn down at process exit.
    const char* name = "libcyport_shadow_640x360_context.so";
    std::vector<uint8_t> binary;
    ShadowModel model;
    if (!read_shadow_file(dir, name, binary) || !read_shadow_metadata(dir, binary, model)) {
        __android_log_print(ANDROID_LOG_WARN, kShadowTag, "%s unavailable or incompatible (QNN System metadata)", name);
        return;
    }
    ShadowBackend q;
    if (!q.open(dir, pd, binary, model)) {
        __android_log_print(ANDROID_LOG_WARN, kShadowTag, "HTP failed to load the verified graph from %s (pd=%d)", name,
                            static_cast<int>(pd));
        return;
    }
    std::vector<uint8_t> rgba(kShadowInBytes);
    std::vector<uint8_t> residual(kShadowOutBytes);
    uint32_t in_dims[] = {1, kShadowHeight, kShadowWidth, 4};
    uint32_t out_dims[] = {1, kShadowHeight, kShadowWidth, 16};
    __android_log_print(ANDROID_LOG_INFO, kShadowTag, "ready: %s graph=%s pd=%d in_id=%u out_id=%u", name,
                        model.graph_name.c_str(), static_cast<int>(pd), model.input_id, model.output_id);
    g_shadow_phase.store(ShadowPhase::Idle, std::memory_order_release);
    using Clock = std::chrono::steady_clock;
    uint64_t completed = 0;
    double total_ms = 0, max_ms = 0, pack_ms = 0;
    for (;;) {
        const auto phase = g_shadow_phase.load(std::memory_order_acquire);
        if (phase != ShadowPhase::Queued) {
            // Wait only if unchanged: a publish between the load and syscall cannot lose the wake.
            ::syscall(SYS_futex, &g_shadow_phase, FUTEX_WAIT_PRIVATE, static_cast<uint32_t>(phase), nullptr);
            continue;
        }
        const ShadowJob job = g_shadow_job;
        const auto pack_start = Clock::now();
        shadow_input::pack_rgba8(job.packed_rgb, rgba.data(), kShadowWidth * kShadowHeight);
        pack_ms += std::chrono::duration<double, std::milli>(Clock::now() - pack_start).count();
        const auto in = shadow_tensor(model.input_id, QNN_TENSOR_TYPE_APP_WRITE, in_dims, rgba.data(), kShadowInBytes);
        auto out = shadow_tensor(model.output_id, QNN_TENSOR_TYPE_APP_READ, out_dims, residual.data(), kShadowOutBytes);
        const auto start = Clock::now();
        const auto rc = q.api.graphExecute(q.graph, &in, 1, &out, 1, nullptr, nullptr);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        job.release(job.slot);
        g_shadow_phase.store(rc == QNN_SUCCESS ? ShadowPhase::Idle : ShadowPhase::Off, std::memory_order_release);
        if (rc != QNN_SUCCESS) {
            __android_log_print(ANDROID_LOG_WARN, kShadowTag, "graphExecute failed: 0x%llx, disabling (completed=%llu)",
                                static_cast<unsigned long long>(rc), static_cast<unsigned long long>(completed));
            return;
        }
        ++completed;
        total_ms += ms;
        if (ms > max_ms) max_ms = ms;
        if (completed == 1 || completed % 120 == 0) {
            __android_log_print(ANDROID_LOG_INFO, kShadowTag,
                                "graphExecute completed=%llu mean_ms=%.3f max_ms=%.3f pack_mean_ms=%.3f",
                                static_cast<unsigned long long>(completed), total_ms / completed, max_ms, pack_ms / completed);
        }
    }
}
#endif  // CYP_HAVE_QNN_SHADOW

}  // namespace

void configure_shadow(bool enabled, int pd) {
    if (!enabled) return;
#if CYP_HAVE_QNN_SHADOW
    static std::atomic_flag started;
    if (started.test_and_set(std::memory_order_relaxed)) return;
    try {
        Dl_info info{};
        const char* slash = nullptr;
        if (::dladdr(reinterpret_cast<void*>(&configure_shadow), &info) && info.dli_fname)
            slash = std::strrchr(info.dli_fname, '/');
        if (!slash || pd < static_cast<int>(PdMode::Unsigned) || pd > static_cast<int>(PdMode::System)) {
            __android_log_print(ANDROID_LOG_WARN, kShadowTag, "missing native library path or invalid pd=%d", pd);
            return;
        }
        std::string dir(info.dli_fname, slash + 1);
        // FastRPC reads the app-wide path; set it on the startup thread before launching graph initialization.
        if (pd != static_cast<int>(PdMode::System) &&
            ::setenv("ADSP_LIBRARY_PATH", dir.substr(0, dir.size() - 1).c_str(), 1) != 0) {
            __android_log_print(ANDROID_LOG_WARN, kShadowTag, "could not set ADSP_LIBRARY_PATH");
            return;
        }
        std::thread([dir = std::move(dir), pd] {
            try {
                shadow_run(dir, static_cast<PdMode>(pd));
            } catch (const std::exception& e) {
                g_shadow_phase.store(ShadowPhase::Off, std::memory_order_release);
                __android_log_print(ANDROID_LOG_WARN, kShadowTag, "worker failed: %s", e.what());
            }
        }).detach();
    } catch (const std::exception& e) {
        __android_log_print(ANDROID_LOG_WARN, kShadowTag, "startup failed: %s", e.what());
    }
#else
    (void)pd;
    CYP_LOGI(kTag, "NPU shadow unavailable: built without QNN System headers");
#endif
}

bool shadow_ready() {
#if CYP_HAVE_QNN_SHADOW
    return g_shadow_phase.load(std::memory_order_acquire) != ShadowPhase::Off;
#else
    return false;
#endif
}

bool submit_shadow(const void* packed_rgb, void (*release)(int), int slot) {
#if CYP_HAVE_QNN_SHADOW
    if (!packed_rgb || !release) return false;
    auto phase = ShadowPhase::Idle;
    if (!g_shadow_phase.compare_exchange_strong(phase, ShadowPhase::Claimed, std::memory_order_acquire,
                                            std::memory_order_relaxed)) return false;
    g_shadow_job = {packed_rgb, release, slot};
    g_shadow_phase.store(ShadowPhase::Queued, std::memory_order_release);
    ::syscall(SYS_futex, &g_shadow_phase, FUTEX_WAKE_PRIVATE, 1);
    return true;
#else
    (void)packed_rgb;
    (void)release;
    (void)slot;
    return false;
#endif
}

void configure(const Config& cfg) {
    std::lock_guard<std::mutex> guard(lock());
    State& s = state();
    s.cfg = cfg;
    s.armed = false;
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
    if (!open_libraries(s.cfg) || !build_graph()) {
        CYP_LOGW(kTag, "NPU upscaler: unavailable in this run (%s)", s.reason.c_str());
        return;
    }
    worker_stop().store(false);
    if (!worker().joinable()) {
        worker() = std::thread(worker_run);
        worker().detach();
    }
    s.armed = true;
    CYP_LOGI(kTag, "NPU upscaler armed: HTP graph, %d-slot ring", kSlots);
#else
    s.reason = "built without QAIRT headers";
    CYP_LOGI(kTag, "NPU upscaler: %s; unavailable in this run", s.reason.c_str());
#endif
}

void configure_with_pd(bool enable, int pd_mode) {
    Config cfg;
    cfg.enabled = enable || [] {
        const char* flag = ::getenv("CYPORT_NPU_UPSCALE");
        return flag && flag[0] && flag[0] != '0';
    }();
    cfg.model_name = "libqnn_anime.so";
    cfg.pd = pd_mode == 1 ? PdMode::Signed : (pd_mode == 2 ? PdMode::System : PdMode::Unsigned);
    Dl_info info = {};
    if (::dladdr(reinterpret_cast<void*>(&configure_with_pd), &info) && info.dli_fname) {
        const std::string path(info.dli_fname);
        const size_t slash = path.rfind('/');
        if (slash != std::string::npos) cfg.lib_dir = path.substr(0, slash);
    }
    configure(cfg);
}

void configure_from_environment(bool enable) {
    Config cfg;
    const char* flag = ::getenv("CYPORT_NPU_UPSCALE");
    cfg.enabled = enable || (flag && flag[0] && flag[0] != '0');
    cfg.model_name = "libqnn_anime.so";
    Dl_info info = {};
    if (::dladdr(reinterpret_cast<void*>(&configure_from_environment), &info) && info.dli_fname) {
        const std::string path(info.dli_fname);
        const size_t slash = path.rfind('/');
        if (slash != std::string::npos) cfg.lib_dir = path.substr(0, slash);
    }
    configure(cfg);
}

void shutdown() {
    worker_stop().store(true);
    jobs_cv().notify_all();
    destroy_ring();
}

bool armed() {
    return state().armed.load();
}

bool wanted() {
    return enabled() && state().armed.load() && state().ring_created;
}

const char* engine_name() {
    return "NPU";
}

std::string status_text() {
    const State& s = state();
    if (!s.cfg.enabled) return "off";
    if (!s.armed) return "!" + (s.reason.empty() ? std::string("unavailable") : s.reason);
    if (!s.ring_created) return "armed, no buffers";
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%ux%u, %u frame%s, %u failure%s", s.ring.width, s.ring.height,
                  s.frames.load(), s.frames.load() == 1 ? "" : "s", s.failures.load(),
                  s.failures.load() == 1 ? "" : "s");
    return buf;
}

bool create_ring(const RingConfig& cfg) {
    std::lock_guard<std::mutex> guard(lock());
    State& s = state();
    if (!s.armed.load() || cfg.width == 0 || cfg.height == 0) return false;
    destroy_ring();  // no-op on the first call; the resolution-change path goes through the same ordering
#if CYP_HAVE_QNN
    if (!open_graph(cfg.width, cfg.height)) {
        CYP_LOGW(kTag, "NPU upscaler: no graph for %ux%u (%s)", cfg.width, cfg.height, s.reason.c_str());
        return false;
    }
    // Input: the rendered frame, RGBA at render resolution. Residual: the graph's 16-channel map at the same
    // resolution, which is exactly W*2 x H*2 RGBA bytes, so the composite pass can fetch it as a normal texture.
    const uint64_t usage = cfg.usage;
    for (int i = 0; i < kSlots; ++i) {
        Slot& slot = s.slots[i];
        vk::AhbImage::Desc in_desc;
        in_desc.width = cfg.width;
        in_desc.height = cfg.height;
        in_desc.usage = usage;
        if (!slot.input.create(cfg.physical, cfg.device, in_desc)) {
            s.reason = "input buffer";
            destroy_ring();
            return false;
        }
        vk::AhbImage::Desc out_desc;
        out_desc.width = cfg.width * 2;
        out_desc.height = cfg.height * 2;
        out_desc.usage = usage;
        if (!slot.residual.create(cfg.physical, cfg.device, out_desc)) {
            s.reason = "residual buffer";
            destroy_ring();
            return false;
        }
        slot.in_mem = register_ahb(slot.input, cfg.width, cfg.height, 4);
        slot.out_mem = register_ahb(slot.residual, cfg.width, cfg.height, 16);
        if (!slot.in_mem || !slot.out_mem) {
            s.reason = "memRegister";
            CYP_LOGW(kTag, "NPU upscaler: registration failed for slot %d", i);
            destroy_ring();
            return false;
        }
        if (state().from_binary) {
            // Shapes and quantisation of the compiled graph: RGBA uint8 in, 16-channel uint8 residual out, both at
            // scale 1/255 offset 0 (the stub model's encoding).
            static uint32_t in_dims[4], out_dims[4];
            in_dims[0] = 1; in_dims[1] = cfg.height; in_dims[2] = cfg.width; in_dims[3] = 4;
            out_dims[0] = 1; out_dims[1] = cfg.height; out_dims[2] = cfg.width; out_dims[3] = 16;
            slot.in_tensor.v1.rank = 4;
            slot.in_tensor.v1.dimensions = in_dims;
            slot.in_tensor.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
            slot.in_tensor.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
            slot.in_tensor.v1.quantizeParams.scaleOffsetEncoding.scale = 1.0f / 255.0f;
            slot.in_tensor.v1.quantizeParams.scaleOffsetEncoding.offset = 0;
            slot.out_tensor.v1.rank = 4;
            slot.out_tensor.v1.dimensions = out_dims;
            slot.out_tensor.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
            slot.out_tensor.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
            slot.out_tensor.v1.quantizeParams.scaleOffsetEncoding.scale = 1.0f / 255.0f;
            slot.out_tensor.v1.quantizeParams.scaleOffsetEncoding.offset = 0;
        }
        slot.in_tensor.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        slot.in_tensor.v1.memHandle = slot.in_mem;
        slot.out_tensor.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        slot.out_tensor.v1.memHandle = slot.out_mem;
        slot.input.set_release_hook(&deregister_slot, &slot);
        slot.state.store(static_cast<int>(SlotState::Free));
    }
    s.ring = cfg;
    s.ring_created = true;
    CYP_LOGI(kTag, "ring: %d slots of %ux%u input, %ux%u residual", kSlots, cfg.width, cfg.height, cfg.width * 2,
             cfg.height * 2);
    return true;
#else
    (void)cfg;
    return false;
#endif
}

void destroy_ring() {
    State& s = state();
    s.ring_created = false;
    for (int i = 0; i < kSlots; ++i) {
        // The AhbImage destructor runs the NPU deregistration hook, then destroys Vulkan, then the AHardwareBuffer.
        s.slots[i].input.destroy();
        s.slots[i].residual.destroy();
        s.slots[i].state.store(static_cast<int>(SlotState::Free));
    }
}

int acquire_slot() {
    for (int i = 0; i < kSlots; ++i) {
        int expected = static_cast<int>(SlotState::Free);
        if (state().slots[i].state.compare_exchange_strong(expected, static_cast<int>(SlotState::InFlight))) return i;
    }
    return -1;
}

void submit_slot(int slot, int sync_fd) {
    if (slot < 0 || slot >= kSlots) {
        if (sync_fd >= 0) ::close(sync_fd);
        return;
    }
#if CYP_HAVE_QNN
    {
        std::lock_guard<std::mutex> lk(jobs_mtx());
        jobs().push_back(Job{slot, sync_fd});
    }
    jobs_cv().notify_one();
#else
    if (sync_fd >= 0) ::close(sync_fd);
    (void)slot;
#endif
}

int ready_slot() {
    for (int i = 0; i < kSlots; ++i) {
        if (state().slots[i].state.load() == static_cast<int>(SlotState::Ready)) return i;
    }
    return -1;
}

void release_slot(int slot) {
    if (slot < 0 || slot >= kSlots) return;
    state().slots[slot].state.store(static_cast<int>(SlotState::Free));
}

bool slot_valid(int slot) {
    return slot >= 0 && slot < kSlots && state().slots[slot].state.load() != static_cast<int>(SlotState::Free);
}

namespace {
#if CYP_HAVE_QNN
// Both accessors run under the graphics queue mutex. On export failure the payload may still be signalled: never
// signal this semaphore again. Like the ring, its lifetime is the game process.
bool export_failed = false;
#endif
}  // namespace

VkSemaphore export_semaphore() {
#if CYP_HAVE_QNN
    static VkSemaphore sem = VK_NULL_HANDLE;
    if (export_failed) return VK_NULL_HANDLE;
    if (sem != VK_NULL_HANDLE || state().ring.device == VK_NULL_HANDLE) return sem;
    auto get_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(vkGetDeviceProcAddr(state().ring.device, "vkGetSemaphoreFdKHR"));
    if (!get_fd) return VK_NULL_HANDLE;
    VkExportSemaphoreCreateInfo export_info = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
    export_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkSemaphoreCreateInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    info.pNext = &export_info;
    if (vkCreateSemaphore(state().ring.device, &info, nullptr, &sem) != VK_SUCCESS) return VK_NULL_HANDLE;
    CYP_LOGI(kTag, "NPU handoff: exportable SYNC_FD semaphore created");
    return sem;
#else
    return VK_NULL_HANDLE;
#endif
}

std::optional<int> take_fence_fd() {
#if CYP_HAVE_QNN
    VkSemaphore sem = export_semaphore();
    if (sem == VK_NULL_HANDLE) return std::nullopt;
    auto get_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(vkGetDeviceProcAddr(state().ring.device, "vkGetSemaphoreFdKHR"));
    VkSemaphoreGetFdInfoKHR fd_info = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
    fd_info.semaphore = sem;
    fd_info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    int fd = -1;
    if (get_fd && get_fd(state().ring.device, &fd_info, &fd) == VK_SUCCESS) return fd;
    export_failed = true;
#endif
    return std::nullopt;
}

void abandon_slot(int slot) {
    // Keep it unavailable: without completion proof even re-recording into the same AHB could race the GPU.
    state().failures.fetch_add(1);
    CYP_LOGW(kTag, "NPU handoff: GPU completion unconfirmed for slot %d; slot quarantined", slot);
}

VkImage slot_input_image(int slot) {
    return (slot >= 0 && slot < kSlots) ? state().slots[slot].input.image() : VK_NULL_HANDLE;
}

VkImageView slot_residual_view(int slot) {
    return (slot >= 0 && slot < kSlots) ? state().slots[slot].residual.view() : VK_NULL_HANDLE;
}

}  // namespace cyport::gfx::npu

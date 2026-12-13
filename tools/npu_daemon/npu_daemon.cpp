// NPU upscale daemon: the shell-domain half of the HTP frame bridge.
//
// Why a daemon at all: on this firmware the game's app process cannot open the vendor DSP (SELinux, untrusted_app),
// but the shell domain can. The upscaler therefore lives in a process started over adb, and the game only exchanges
// buffers with it over a Unix socket (abstract namespace: SELinux refuses a filesystem socket in /data/local/tmp).
//
// What it runs now: the FSR4 v07 i8_quality network, recovered from the MIT snapshot of the FidelityFX SDK and
// quantized to W8A8 (work/artifacts/fsr4_model.cpp -> libfsr4_model.so, see probes/npu_probe/npu-upscaler-plan.md).
// IO, NHWC and int8 on both sides:
//   input  input_i8  [1,540,960,16]  int8    (the fused feature+pre0 tensor, built by the GPU feature pass)
//   output cast_332  [1,1080,1920,8] int8    (the model's color + recurrent channels, decoded by the post pass)
//   output dummy_out [1,1,1,8]       int8    (present only to keep the HTP graph planner sane)
//
// Build (standalone executable, no APK):
//   $NDK/aarch64-linux-android34-clang++ -std=c++17 -O2 -fPIE -pie tools/npu_daemon/npu_daemon.cpp \
//       -o npu_daemon -I work/qairt-full/2.53.40.261203/include/QNN -landroid -llog -ldl -static-libstdc++
// Run on the phone, from the directory holding libfsr4_model.so and the QNN libraries:
//   adb shell "cd /data/local/tmp/fsr4 && LD_LIBRARY_PATH=$PWD ADSP_LIBRARY_PATH=$PWD ./npu_daemon --serve &"
//   adb shell "cd /data/local/tmp/fsr4 && LD_LIBRARY_PATH=$PWD ADSP_LIBRARY_PATH=$PWD ./npu_daemon --client 200"
//
// The daemon is milestone 0/2 of probes/npu_probe/npu-upscaler-plan.md.

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <cstddef>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <mutex>
#include <thread>
#include <cstdio>
#include <cstring>
#include <vector>

#include "QnnBackend.h"
#include "QnnCommon.h"
#include "QnnContext.h"
#include "QnnDevice.h"
#include "QnnGraph.h"
#include "QnnHtpCommon.h"
#include "QnnHtpDevice.h"
#include "QnnHtpDeviceConfigShared.h"
#include "QnnHtpPerfInfrastructure.h"
#include "QnnInterface.h"
#include "QnnMem.h"
#include "QnnTypes.h"

namespace {

constexpr const char* kSocketName = "cyport_npu_upscaler";  // abstract namespace (no filesystem type to pass)
const char* g_context_file = nullptr;  // --context: load this HTP context binary instead of composing the model
uint32_t g_corner = 0x50;              // --corner: HTP voltage corner (0x30 SVS2, 0x40 SVS, 0x50 SVS+, 0x60 NOM)
const char* g_power_profile = "fixed";  // --power-profile: fixed (default) | eco | turbo (NeuralScale-style ranges)

struct Arm {
    const char* model;
    const char* graph;
    uint32_t in_w, in_h, in_c;
    uint32_t out_w, out_h, out_c;
};
// The network is fully convolutional: each output resolution is its own quantized build (reference step 6).
constexpr Arm kArms[] = {
    {"libfsr4_model.so", "fsr4_model", 960, 540, 16, 1920, 1080, 8},          // 540p -> 1080p
    {"libfsr4_model_720.so", "fsr4_model_720", 640, 360, 16, 1280, 720, 8},   // 360p -> 720p
};
Arm g_arm = kArms[0];
uint32_t kInW, kInH, kInC, kOutW, kOutH, kOutC;
constexpr uint32_t kMaxOutputs = 4;
constexpr uint32_t kMagic = 0x4E505502;
constexpr uint32_t kMagicCompact = 0x4E505503;  // compact reply (013): client wants channels 0-3 only
constexpr int kMaxFds = 2;

using GetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);
struct NativeHandleLayout {
    int version;
    int numFds;
    int numInts;
    int data[0];
};
using GetNativeHandleFn = const NativeHandleLayout* (*)(AHardwareBuffer*);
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

struct Request {
    uint32_t magic;
    uint32_t frame_id;
    uint32_t width;
    uint32_t height;
};

struct Reply {
    uint32_t magic;
    uint32_t frame_id;
    uint64_t latency_us;
    int32_t status;
};

bool recv_all(int fd, void* data, size_t size) {
    auto* p = static_cast<uint8_t*>(data);
    size_t got = 0;
    while (got < size) {
        const ssize_t n = ::recv(fd, p + got, size - got, 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool send_all(int fd, const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < size) {
        const ssize_t n = ::send(fd, p + sent, size - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

double now_us() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::micro>(clock::now().time_since_epoch()).count();
}

bool send_with_fds(int sock, const void* data, size_t len, const int* fds, int nfds) {
    iovec iov{const_cast<void*>(data), len};
    char cmsg[CMSG_SPACE(sizeof(int) * kMaxFds)] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
    std::memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
    return ::sendmsg(sock, &msg, 0) == static_cast<ssize_t>(len);
}

bool recv_with_fds(int sock, void* data, size_t len, int* fds, int* nfds) {
    iovec iov{data, len};
    char cmsg[CMSG_SPACE(sizeof(int) * kMaxFds)] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg;
    msg.msg_controllen = sizeof(cmsg);
    const ssize_t n = ::recvmsg(sock, &msg, 0);
    if (n != static_cast<ssize_t>(len)) return false;
    *nfds = 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            const int count = static_cast<int>((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (int i = 0; i < count && i < kMaxFds; ++i) {
                std::memcpy(&fds[i], CMSG_DATA(c) + i * sizeof(int), sizeof(int));
            }
            *nfds = count;
        }
    }
    return true;
}

int fd_of(AHardwareBuffer* buffer) {
    static GetNativeHandleFn get_native_handle = nullptr;
    if (!get_native_handle) {
        void* lib = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        get_native_handle = lib ? reinterpret_cast<GetNativeHandleFn>(::dlsym(lib, "AHardwareBuffer_getNativeHandle"))
                                : nullptr;
    }
    if (!get_native_handle) return -1;
    const NativeHandleLayout* h = get_native_handle(buffer);
    return h && h->numFds >= 1 ? h->data[0] : -1;
}

bool alloc_ahb(uint32_t w, uint32_t h, AHardwareBuffer** out) {
    AHardwareBuffer_Desc d = {};
    d.width = w;
    d.height = h;
    d.layers = 1;
    d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;  // raw bytes; the tensor is int8 NHWC
    d.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
              AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    const int rc = AHardwareBuffer_allocate(&d, out);
    if (rc != 0) std::printf("AHardwareBuffer_allocate(%ux%u) failed: %d\n", w, h, rc);
    return rc == 0 && *out;
}

Qnn_MemHandle_t register_ahb(const QNN_INTERFACE_VER_TYPE& api, Qnn_ContextHandle_t context, int fd, uint32_t w,
                             uint32_t h, uint32_t c, Qnn_DataType_t dtype) {
    Qnn_MemHandle_t handle = nullptr;
    uint32_t dims[4] = {1, h, w, c};  // NHWC
    Qnn_MemDescriptor_t desc = QNN_MEM_DESCRIPTOR_INIT;
    desc.memShape.numDim = 4;
    desc.memShape.dimSize = dims;
    desc.dataType = dtype;
    desc.memType = QNN_MEM_TYPE_DMA_BUF;
    desc.dmaBufInfo.fd = fd;
    if (api.memRegister(context, &desc, 1, &handle) != 0) return nullptr;
    return handle;
}

// A tensor the graph is executed with. For context binaries the tensor metadata (name, shape, type) is fixed by the
// binary; QNN matches the execution tensors by name, so constructing them here is the standard context-binary path.
Qnn_Tensor_t make_tensor(const char* name, uint32_t* dims, uint32_t rank, Qnn_DataType_t dtype,
                         Qnn_TensorType_t type, float scale) {
    Qnn_Tensor_t t = QNN_TENSOR_INIT;
    t.version = QNN_TENSOR_VERSION_2;
    t.v2.id = 0;
    t.v2.name = name;
    t.v2.type = type;
    t.v2.dataFormat = QNN_TENSOR_DATA_FORMAT_DENSE;
    t.v2.dataType = dtype;
    // The graph validates the execution tensors' encoding against the binary's metadata (a mismatch is
    // QNN_GRAPH_ERROR_INVALID_TENSOR), so the model's own scale/offset are reproduced here.
    t.v2.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
    t.v2.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
    t.v2.quantizeParams.scaleOffsetEncoding.scale = scale;
    t.v2.quantizeParams.scaleOffsetEncoding.offset = 0;
    t.v2.rank = rank;
    t.v2.dimensions = dims;
    t.v2.memType = QNN_TENSORMEMTYPE_RAW;
    t.v2.clientBuf.data = nullptr;
    t.v2.clientBuf.dataSize = 0;
    return t;
}

// ---------------------------------------------------------------------------------------------------------------
// The QNN side: HTP device at arch V81, then either the quantized FSR4 model composed from its library or the
// context binary the device prepared (the binary path is what the bridge uses: the composed model reports every
// intermediate tensor as a graph output, while the binary keeps the two the pipeline needs).
// ---------------------------------------------------------------------------------------------------------------
// QNN matches execution tensors by id, not by name, and a context binary's ids are assigned when the binary is
// generated. The backend reports them when a tensor is missing ("Tensor ID: 1, Name: input_i8, ..."), so the first
// execute doubles as discovery and the tensors are rebuilt with the ids the graph expects.
struct TensorIds {
    uint32_t input = 0;
    uint32_t main_out = 0;
    uint32_t dummy = 0;
    // The backend only requires the tensors the graph consumes/produces; the dummy output is optional.
    bool complete() const { return input != 0 && main_out != 0; }
};
TensorIds g_tensor_ids;

void qnn_log_callback(const char* fmt, QnnLog_Level_t level, uint64_t timestamp, va_list argp) {
    (void)timestamp;
    if (level > QNN_LOG_LEVEL_WARN) return;
    char text[1024];
    std::vsnprintf(text, sizeof(text), fmt, argp);
    std::printf("[QNN %d] %s\n", static_cast<int>(level), text);
    const char* tag = std::strstr(text, "Tensor ID: ");
    const char* name = std::strstr(text, "Name: ");
    if (!tag || !name) return;
    const unsigned id = static_cast<unsigned>(std::strtoul(tag + 11, nullptr, 10));
    const char* begin = name + 6;
    const char* end = std::strchr(begin, ',');
    if (!end) return;
    const std::string tensor_name(begin, static_cast<size_t>(end - begin));
    if (tensor_name == "input_i8") g_tensor_ids.input = id;
    else if (tensor_name == "cast_332") g_tensor_ids.main_out = id;
    else if (tensor_name == "dummy_out") g_tensor_ids.dummy = id;
}

struct Npu {
    QNN_INTERFACE_VER_TYPE api{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    Qnn_Tensor_t input_tensor{};
    Qnn_Tensor_t main_out{};
    Qnn_Tensor_t dummy_out{};
    std::vector<uint8_t> dummy_buffer;
    std::vector<uint8_t> warm_in, warm_out;

    // The context binary was prepared on this device by qnn-context-binary-generator. Its graph carries exactly the
    // model's IO (the composed wrapper reports every intermediate tensor as an output, which is unusable for a
    // per-frame bridge), so the execution tensors are constructed from the model's declared shapes.
    bool init_from_context_binary() {
        FILE* f = std::fopen(g_context_file, "rb");
        if (!f) {
            std::printf("cannot open context binary %s\n", g_context_file);
            return false;
        }
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        std::vector<uint8_t> binary(static_cast<size_t>(size));
        const bool read_ok = size > 0 && std::fread(binary.data(), 1, binary.size(), f) == binary.size();
        std::fclose(f);
        if (!read_ok) {
            std::printf("context binary read failed (%ld bytes)\n", size);
            return false;
        }
        if (api.contextCreateFromBinary(backend, device, nullptr, binary.data(), binary.size(), &context, nullptr) !=
                0 ||
            !context) {
            std::printf("contextCreateFromBinary failed (%zu bytes)\n", binary.size());
            return false;
        }
        if (api.graphRetrieve(context, g_arm.graph, &graph) != 0 || !graph) {
            std::printf("graphRetrieve(%s) failed\n", g_arm.graph);
            return false;
        }
        static uint32_t in_dims[4] = {1, 1, 1, 1};
        static uint32_t out_dims[4] = {1, 1, 1, 1};
        static uint32_t dummy_dims[4] = {1, 1, 1, 8};
        in_dims[0] = 1; in_dims[1] = kInH; in_dims[2] = kInW; in_dims[3] = kInC;
        out_dims[0] = 1; out_dims[1] = kOutH; out_dims[2] = kOutW; out_dims[3] = kOutC;
        // Encodings from the converter's model (input_i8 and the two outputs share the SFIXED_POINT_8 scale/offset
        // convention; the values are the model's own quantization parameters).
        input_tensor = make_tensor("input_i8", in_dims, 4, QNN_DATATYPE_SFIXED_POINT_8, QNN_TENSOR_TYPE_APP_WRITE,
                                   2.007874012f);
        main_out = make_tensor("cast_332", out_dims, 4, QNN_DATATYPE_SFIXED_POINT_8, QNN_TENSOR_TYPE_APP_READ,
                               0.314979911f);
        dummy_out = make_tensor("dummy_out", dummy_dims, 4, QNN_DATATYPE_SFIXED_POINT_8, QNN_TENSOR_TYPE_APP_READ,
                                0.314979911f);
        dummy_buffer.assign(4096, 0);
        std::printf("context binary: %s (%ld bytes), graph %s, in %ux%ux%u -> out %ux%ux%u\n", g_context_file, size,
                    g_arm.graph, kInW, kInH, kInC, kOutW, kOutH, kOutC);
        return warm_up();
    }

    // A first execute with plain host buffers completes the graph preparation; without it the process faults in the
    // prepare library while it waits for a client. The same execute discovers the context binary's tensor ids (QNN
    // matches by id, not name), so it is retried until the graph accepts the tensors.
    bool warm_up() {
        warm_in.assign(static_cast<size_t>(kInW) * kInH * kInC, 0);
        warm_out.assign(static_cast<size_t>(kOutW) * kOutH * kOutC, 0);
        uint64_t warm = 1;
        for (int attempt = 0; attempt < 4 && warm != 0; ++attempt) {
            if (attempt > 0) {
                input_tensor.v2.id = g_tensor_ids.input;
                main_out.v2.id = g_tensor_ids.main_out;
                if (g_tensor_ids.dummy) dummy_out.v2.id = g_tensor_ids.dummy;
                std::printf("adopting tensor ids: input=%u main=%u dummy=%u\n", g_tensor_ids.input,
                            g_tensor_ids.main_out, g_tensor_ids.dummy);
            }
            Qnn_Tensor_t in = input_tensor;
            in.v1.memType = QNN_TENSORMEMTYPE_RAW;
            in.v1.clientBuf.data = warm_in.data();
            in.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_in.size());
            Qnn_Tensor_t out = main_out;
            out.v1.memType = QNN_TENSORMEMTYPE_RAW;
            out.v1.clientBuf.data = warm_out.data();
            out.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_out.size());
            Qnn_Tensor_t dm = dummy_out;
            dm.v1.memType = QNN_TENSORMEMTYPE_RAW;
            dm.v1.clientBuf.data = dummy_buffer.data();
            dm.v1.clientBuf.dataSize = static_cast<uint32_t>(dummy_buffer.size());
            Qnn_Tensor_t outs[2] = {out, dm};
            warm = api.graphExecute(graph, &in, 1, outs, 2, nullptr, nullptr);
        }
        std::printf("warm-up rc=0x%llx (ids input=%u main=%u dummy=%u)\n", static_cast<unsigned long long>(warm),
                    input_tensor.v2.id, main_out.v2.id, dummy_out.v2.id);
        return warm == 0;
    }

    bool init() {
        kInW = g_arm.in_w; kInH = g_arm.in_h; kInC = g_arm.in_c;
        kOutW = g_arm.out_w; kOutH = g_arm.out_h; kOutC = g_arm.out_c;
        // The classic backend exports QnnInterface_getProviders; libQairtHtp.so is the newer interface that does not.
        void* htp = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
        if (!htp) htp = ::dlopen("libQairtHtp.so", RTLD_NOW | RTLD_LOCAL);
        if (!htp) {
            std::printf("dlopen HTP backend failed\n");
            return false;
        }
        auto get_providers = reinterpret_cast<GetProvidersFn>(::dlsym(htp, "QnnInterface_getProviders"));
        const void** providers = nullptr;
        uint32_t count = 0;
        if (!get_providers || get_providers(&providers, &count) != 0 || count == 0) return false;
        api = static_cast<const QnnInterface_t*>(providers[0])->QNN_INTERFACE_VER_NAME;

        Qnn_LogHandle_t log_handle = nullptr;
        if (api.logCreate(&qnn_log_callback, QNN_LOG_LEVEL_INFO, &log_handle) != 0) log_handle = nullptr;
        if (api.backendCreate(log_handle, nullptr, &backend) != 0 || !backend) return false;
        QnnHtpDevice_CustomConfig_t htp_cfg = {};
        htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
        htp_cfg.arch.deviceId = 0;
        htp_cfg.arch.arch = QNN_HTP_DEVICE_ARCH_V81;
        QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
        dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
        dev_cfg.customConfig = &htp_cfg;
        const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
        if (api.deviceCreate(nullptr, dev_cfgs, &device) != 0 || !device) return false;
        // The context-binary path creates its own context below; the compose path needs one here.
        if (!g_context_file && (api.contextCreate(backend, device, nullptr, &context) != 0 || !context)) return false;

        // The power vote the reference daemon uses (probes/npu_probe: the FSR4 project's qnn_service.c): DCVS V3 with
        // the power-config id as contextId, sleep disabled, an explicit voltage corner (0x50 SVS_PLUS is their
        // production pick, 0x60 NOM is fastest) and the RPC latency knobs. Without a successful vote the DSP stays in
        // a low corner and inference is 2x slower.
        QnnDevice_Infrastructure_t infra = nullptr;
        if (api.deviceGetInfrastructure(&infra) == 0 && infra &&
            infra->infraType == QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) {
            uint32_t power_id = 0;
            if (infra->perfInfra.createPowerConfigId(0, 0, &power_id) == 0) {
                // Profiles (NeuralScale fsr4_qnn.c shapes, adapted to this SDK): fixed = the historical
                // single-corner vote; eco/turbo let DCVS move inside a corner range with HMX timeout.
                const bool eco = std::strcmp(g_power_profile, "eco") == 0;
                const bool turbo = std::strcmp(g_power_profile, "turbo") == 0;
                uint32_t cmin = g_corner, ctgt = g_corner, cmax = g_corner;
                uint32_t sleep_latency = 40, rpc_latency = 100, rpc_poll = 9999, hmx_timeout = 0;
                if (eco) {
                    cmin = 0x30; ctgt = 0x40; cmax = 0x60;
                    sleep_latency = 500; rpc_latency = 500; rpc_poll = 0; hmx_timeout = 250;
                } else if (turbo) {
                    cmin = 0x40; ctgt = 0x80; cmax = 0xA0;
                    sleep_latency = 100; rpc_poll = 1000; hmx_timeout = 2000;
                }
                QnnHtpPerfInfrastructure_DcvsV3_t dcvs = {};
                dcvs.contextId = power_id;
                dcvs.setDcvsEnable = 1;
                dcvs.dcvsEnable = (eco || turbo) ? 1 : 0;
                dcvs.powerMode = eco ? QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_POWER_SAVER_MODE
                                     : turbo ? QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE
                                             : static_cast<QnnHtpPerfInfrastructure_PowerMode_t>(0);
                dcvs.setSleepDisable = 1;
                dcvs.sleepDisable = (eco || turbo) ? 0 : 1;
                dcvs.setSleepLatency = 1;
                dcvs.sleepLatency = sleep_latency;
                dcvs.setBusParams = 1;
                dcvs.busVoltageCornerMin = static_cast<QnnHtpPerfInfrastructure_VoltageCorner_t>(cmin);
                dcvs.busVoltageCornerTarget = static_cast<QnnHtpPerfInfrastructure_VoltageCorner_t>(ctgt);
                dcvs.busVoltageCornerMax = static_cast<QnnHtpPerfInfrastructure_VoltageCorner_t>(cmax);
                dcvs.setCoreParams = 1;
                dcvs.coreVoltageCornerMin = static_cast<QnnHtpPerfInfrastructure_VoltageCorner_t>(cmin);
                dcvs.coreVoltageCornerTarget = static_cast<QnnHtpPerfInfrastructure_VoltageCorner_t>(ctgt);
                dcvs.coreVoltageCornerMax = static_cast<QnnHtpPerfInfrastructure_VoltageCorner_t>(cmax);
                QnnHtpPerfInfrastructure_PowerConfig_t cfg = {};
                cfg.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
                cfg.dcvsV3Config = dcvs;
                QnnHtpPerfInfrastructure_PowerConfig_t rl = {};
                rl.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_CONTROL_LATENCY;
                rl.rpcControlLatencyConfig = rpc_latency;
                QnnHtpPerfInfrastructure_PowerConfig_t rp = {};
                rp.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
                rp.rpcPollingTimeConfig = rpc_poll;
                QnnHtpPerfInfrastructure_PowerConfig_t hmx_to = {};
                hmx_to.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US;
                hmx_to.hmxTimeoutIntervalUsConfig = hmx_timeout;
                const QnnHtpPerfInfrastructure_PowerConfig_t* cfgs[] = {&cfg, &rl, &rp, nullptr};
                const QnnHtpPerfInfrastructure_PowerConfig_t* cfgs_hmx[] = {&cfg, &rl, &rp, &hmx_to, nullptr};
                uint64_t rc = infra->perfInfra.setPowerConfig(power_id, (eco || turbo) ? cfgs_hmx : cfgs);
                if (rc != 0 && (eco || turbo)) rc = infra->perfInfra.setPowerConfig(power_id, cfgs);
                std::printf("HTP vote profile=%s corner=0x%x rc=0x%llx (power id %u)\n", g_power_profile, g_corner,
                            static_cast<unsigned long long>(rc), power_id);
            }
        }

        if (g_context_file) return init_from_context_binary();

        void* model = ::dlopen(g_arm.model, RTLD_NOW | RTLD_LOCAL);
        if (!model) {
            std::printf("dlopen %s failed (%s) - it must sit next to the daemon\n", g_arm.model,
                        ::dlerror() ? ::dlerror() : "?");
            return false;
        }
        auto compose = reinterpret_cast<ComposeFn>(::dlsym(model, "QnnModel_composeGraphs"));
        if (!compose) return false;
        GraphInfo** graphs = nullptr;
        uint32_t num_graphs = 0;
        if (compose(backend, api, context, nullptr, 0, &graphs, &num_graphs, true, nullptr, QNN_LOG_LEVEL_ERROR) != 0 ||
            num_graphs != 1) {
            std::printf("graph compose failed (graphs=%u)\n", num_graphs);
            return false;
        }
        graph = graphs[0]->graph;
        if (api.graphFinalize(graph, nullptr, nullptr) != 0) return false;
        // The composed graph reports the tensors the converter marked readable (this model carries a few extras), so
        // pick the two the pipeline needs by name instead of by position.
        if (graphs[0]->numInputTensors != 1) {
            std::printf("unexpected IO: %u inputs\n", graphs[0]->numInputTensors);
            return false;
        }
        input_tensor = graphs[0]->inputTensors[0];
        std::printf("composed graph: %u outputs\n", graphs[0]->numOutputTensors);
        for (uint32_t i = 0; i < graphs[0]->numOutputTensors && i < 140; ++i) {
            const Qnn_Tensor_t& t = graphs[0]->outputTensors[i];
            std::printf("  [%u] %s dims=%u\n", i, t.v2.name ? t.v2.name : "?", t.v2.rank);
        }
        bool found_main = false, found_dummy = false;
        for (uint32_t i = 0; i < graphs[0]->numOutputTensors; ++i) {
            const char* name = graphs[0]->outputTensors[i].v2.name;
            if (name && std::strcmp(name, "cast_332") == 0) {
                main_out = graphs[0]->outputTensors[i];
                found_main = true;
            } else if (name && std::strcmp(name, "dummy_out") == 0) {
                dummy_out = graphs[0]->outputTensors[i];
                found_dummy = true;
            }
        }
        if (!found_main || !found_dummy) {
            std::printf("outputs not found among %u tensors; first names:\n", graphs[0]->numOutputTensors);
            for (uint32_t i = 0; i < graphs[0]->numOutputTensors && i < 8; ++i) {
                std::printf("  [%u] %s\n", i, graphs[0]->outputTensors[i].v2.name ? graphs[0]->outputTensors[i].v2.name : "?");
            }
            return false;
        }
        std::printf("tensor types: input %d (APP_WRITE=%d), main %d, dummy %d (APP_READ=%d)\n", input_tensor.v2.type,
                    QNN_TENSOR_TYPE_APP_WRITE, main_out.v2.type, dummy_out.v2.type, QNN_TENSOR_TYPE_APP_READ);
        dummy_buffer.assign(4096, 0);
        std::printf("model: input %s, main out %s, dummy out %s\n",
                    input_tensor.v2.name ? input_tensor.v2.name : "?",
                    main_out.v2.name ? main_out.v2.name : "?", dummy_out.v2.name ? dummy_out.v2.name : "?");

        // QNN prepares the finalized graph asynchronously; a first execute with plain host buffers completes that
        // preparation (without it the process faults in libQairtHtpPrepare while it waits for a client).
        warm_in.assign(static_cast<size_t>(kInW) * kInH * kInC, 0);
        warm_out.assign(static_cast<size_t>(kOutW) * kOutH * kOutC, 0);
        Qnn_Tensor_t in = input_tensor;
        in.v1.memType = QNN_TENSORMEMTYPE_RAW;
        in.v1.clientBuf.data = warm_in.data();
        in.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_in.size());
        Qnn_Tensor_t out = main_out;
        out.v1.memType = QNN_TENSORMEMTYPE_RAW;
        out.v1.clientBuf.data = warm_out.data();
        out.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_out.size());
        Qnn_Tensor_t dm = dummy_out;
        dm.v1.memType = QNN_TENSORMEMTYPE_RAW;
        dm.v1.clientBuf.data = dummy_buffer.data();
        dm.v1.clientBuf.dataSize = static_cast<uint32_t>(dummy_buffer.size());
        Qnn_Tensor_t outs[2] = {out, dm};
        uint64_t warm = api.graphExecute(graph, &in, 1, outs, 2, nullptr, nullptr);
        if (warm != 0 && g_tensor_ids.complete()) {
            // Adopt the ids the graph reported and retry: the tensors are matched by id.
            input_tensor.v2.id = g_tensor_ids.input;
            main_out.v2.id = g_tensor_ids.main_out;
            dummy_out.v2.id = g_tensor_ids.dummy;
            std::printf("adopting tensor ids: input=%u main=%u dummy=%u\n", g_tensor_ids.input, g_tensor_ids.main_out,
                        g_tensor_ids.dummy);
            in = input_tensor;
            in.v1.memType = QNN_TENSORMEMTYPE_RAW;
            in.v1.clientBuf.data = warm_in.data();
            in.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_in.size());
            out = main_out;
            out.v1.memType = QNN_TENSORMEMTYPE_RAW;
            out.v1.clientBuf.data = warm_out.data();
            out.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_out.size());
            dm = dummy_out;
            dm.v1.memType = QNN_TENSORMEMTYPE_RAW;
            dm.v1.clientBuf.data = dummy_buffer.data();
            dm.v1.clientBuf.dataSize = static_cast<uint32_t>(dummy_buffer.size());
            Qnn_Tensor_t retry_outs[2] = {out, dm};
            warm = api.graphExecute(graph, &in, 1, retry_outs, 2, nullptr, nullptr);
        }
        std::printf("warm-up rc=0x%llx\n", static_cast<unsigned long long>(warm));
        return warm == 0;
    }

    // Executes with the client's input and output dmabufs (registered once) and the dummy output on host memory.
    bool execute(Qnn_MemHandle_t in_handle, Qnn_MemHandle_t out_handle) {
        Qnn_Tensor_t in = input_tensor;
        in.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        in.v1.memHandle = in_handle;
        Qnn_Tensor_t out = main_out;
        out.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        out.v1.memHandle = out_handle;
        Qnn_Tensor_t dm = dummy_out;
        dm.v1.memType = QNN_TENSORMEMTYPE_RAW;
        dm.v1.clientBuf.data = dummy_buffer.data();
        dm.v1.clientBuf.dataSize = static_cast<uint32_t>(dummy_buffer.size());
        Qnn_Tensor_t outs[2] = {out, dm};
        return api.graphExecute(graph, &in, 1, outs, 2, nullptr, nullptr) == 0;
    }
};

int serve(int /*unused*/) {
    Npu npu;
    if (!npu.init()) {
        std::printf("NPU init failed\n");
        return 1;
    }
    const int server = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (server < 0) return 2;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    std::snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", kSocketName);
    const socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + std::strlen(kSocketName));
    if (::bind(server, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0) {
        std::printf("bind failed: errno=%d (%s)\n", errno, std::strerror(errno));
        return 3;
    }
    if (::listen(server, 1) != 0) return 4;
    std::printf("serving @%s (FSR4 %ux%u int8 -> %ux%u int8)\n", kSocketName, kInW, kInH, kOutW, kOutH);

    for (;;) {
        const int client = ::accept(server, nullptr, nullptr);
        if (client < 0) continue;
        int in_fd_cached = -1, out_fd_cached = -1;
        Qnn_MemHandle_t in_handle = nullptr, out_handle = nullptr;
        int frames = 0;
        double total_us = 0, max_us = 0;
        for (;;) {
            Request req{};
            int fds[kMaxFds] = {-1, -1};
            int nfds = 0;
            if (!recv_with_fds(client, &req, sizeof(req), fds, &nfds)) break;
            if (req.magic != kMagic || nfds != 2) break;
            if (fds[0] != in_fd_cached) {
                if (in_handle) npu.api.memDeRegister(&in_handle, 1);
                in_handle = register_ahb(npu.api, npu.context, fds[0], kInW, kInH, kInC,
                                         QNN_DATATYPE_SFIXED_POINT_8);
                in_fd_cached = fds[0];
            } else {
                ::close(fds[0]);
            }
            if (fds[1] != out_fd_cached) {
                if (out_handle) npu.api.memDeRegister(&out_handle, 1);
                out_handle = register_ahb(npu.api, npu.context, fds[1], kOutW, kOutH, kOutC,
                                          QNN_DATATYPE_SFIXED_POINT_8);
                out_fd_cached = fds[1];
            } else {
                ::close(fds[1]);
            }
            Reply reply{};
            reply.magic = kMagic;
            reply.frame_id = req.frame_id;
            if (!in_handle || !out_handle) {
                reply.status = 10;
            } else {
                const double t0 = now_us();
                const bool ok = npu.execute(in_handle, out_handle);
                const double dt = now_us() - t0;
                reply.status = ok ? 0 : 11;
                reply.latency_us = static_cast<uint64_t>(dt);
                if (ok) {
                    ++frames;
                    total_us += dt;
                    if (dt > max_us) max_us = dt;
                }
            }
            if (!send_with_fds(client, &reply, sizeof(reply), nullptr, 0)) break;
        }
        if (frames > 0) {
            std::printf("client done: %d frames, avg %.0f us, worst %.0f us\n", frames, total_us / frames, max_us);
        }
        if (in_handle) npu.api.memDeRegister(&in_handle, 1);
        if (out_handle) npu.api.memDeRegister(&out_handle, 1);
        ::close(client);
    }
}

// TCP bridge: the game process cannot open a unix socket into the shell domain (SELinux EACCES), but a loopback TCP
// connection is allowed for apps. The tensors are copied instead of shared; the port measures the cost.
// File-mediated doorbell transport (034): slot files in `dir` (zc_slot0..3.bin), layout
// [4096B header: seq@0 done@4 status@8][in tensor][out tensor]. The game mmaps the same files,
// writes the stamped tensor + seq; we execute directly on the file-backed client buffers (QNN
// copies internally, exactly as in TCP mode) and raise done=seq. No sockets, no fd passing.
int serve_files(const char* dir) {
    Npu npu;
    if (!npu.init()) {
        std::printf("NPU init failed\n");
        return 1;
    }
    constexpr size_t kHeader = 4096;
    const size_t in_sz = static_cast<size_t>(kInW) * kInH * kInC;
    const size_t out_sz = static_cast<size_t>(kOutW) * kOutH * kOutC;
    const size_t need = kHeader + in_sz + out_sz;
    struct SlotFile {
        int fd = -1;
        char* base = nullptr;
        uint8_t* in = nullptr;
        uint8_t* out = nullptr;
        uint32_t last_seq = 0;
    };
    SlotFile slots[4];
    for (int i = 0; i < 4; ++i) {
        char path[512];
        std::snprintf(path, sizeof(path), "%s/zc_slot%d.bin", dir, i);
        const int fd = ::open(path, O_RDWR | O_CREAT, 0664);
        struct stat fst {};
        void* base = MAP_FAILED;
        if (fd >= 0 && ::fstat(fd, &fst) == 0) {
            if (static_cast<size_t>(fst.st_size) != need && ::ftruncate(fd, static_cast<off_t>(need)) != 0) {
                std::printf("file-serve: ftruncate %s failed: %s\n", path, std::strerror(errno));
                return 2;
            }
            base = ::mmap(nullptr, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        }
        if (base == MAP_FAILED) {
            std::printf("file-serve: open/mmap %s failed: %s\n", path, std::strerror(errno));
            return 2;
        }
        slots[i].fd = fd;
        slots[i].base = static_cast<char*>(base);
        slots[i].in = reinterpret_cast<uint8_t*>(base) + kHeader;
        slots[i].out = slots[i].in + in_sz;
    }
    std::printf("file-serving from %s (FSR4 %ux%u int8 -> %ux%u int8, slots x4)\n", dir, kInW, kInH, kOutW, kOutH);
    uint64_t frames = 0;
    double total = 0, worst = 0;
    for (;;) {
        bool any = false;
        for (auto& slot : slots) {
            volatile uint32_t* hdr = reinterpret_cast<volatile uint32_t*>(slot.base);
            const uint32_t seq = hdr[0];
            if (seq == 0 || seq == slot.last_seq) continue;
            any = true;
            slot.last_seq = seq;
            Qnn_Tensor_t tin = npu.input_tensor;
            tin.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tin.v1.clientBuf.data = slot.in;
            tin.v1.clientBuf.dataSize = static_cast<uint32_t>(in_sz);
            Qnn_Tensor_t tout = npu.main_out;
            tout.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tout.v1.clientBuf.data = slot.out;
            tout.v1.clientBuf.dataSize = static_cast<uint32_t>(out_sz);
            Qnn_Tensor_t tdm = npu.dummy_out;
            tdm.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tdm.v1.clientBuf.data = npu.dummy_buffer.data();
            tdm.v1.clientBuf.dataSize = static_cast<uint32_t>(npu.dummy_buffer.size());
            Qnn_Tensor_t outs[2] = {tout, tdm};
            const double t0 = now_us();
            const uint64_t rc = npu.api.graphExecute(npu.graph, &tin, 1, outs, 2, nullptr, nullptr);
            const double dt = now_us() - t0;
            hdr[2] = rc == 0 ? 0 : 11;
            __sync_synchronize();
            hdr[1] = seq;
            __sync_synchronize();
            ++frames;
            total += dt;
            if (dt > worst) worst = dt;
            if (frames % 500 == 0) {
                std::printf("file-serve: %llu frames avg %.0f us worst %.0f us\n",
                             static_cast<unsigned long long>(frames), total / static_cast<double>(frames), worst);
            }
        }
        if (!any) ::sched_yield();
    }
}

int serve_tcp(int port) {
    Npu npu;
    if (!npu.init()) {
        std::printf("NPU init failed\n");
        return 1;
    }
    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) return 2;
    const int one = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::printf("tcp bind failed: errno=%d (%s)\n", errno, std::strerror(errno));
        return 3;
    }
    // Backlog 16 (was 1): with a single slot, a burst of half-open SYNs from a retrying client wedges the
    // accept queue permanently - new connects park in EINPROGRESS while the daemon sits in accept()
    // draining zombies one by one (observed live three times, 062). The accept loop below also never
    // blocks on a client: each connection gets a detached handler thread.
    if (::listen(server, 16) != 0) return 4;
    std::printf("serving on 127.0.0.1:%d (FSR4 %ux%u int8 -> %ux%u int8)\n", port, kInW, kInH, kOutW, kOutH);
    std::mutex exec_mtx;  // graphExecute stays serial (one HTP session); accept/handlers never block on it
    // Watchdog (062): a wedged graphExecute (HTP session stall after a process freeze / thermal event) holds
    // exec_mtx forever - every handler then queues behind it, connects succeed, no reply ever comes, and the
    // module cycles slots against a deaf daemon. The session cannot be unwedged from outside, so if no execute
    // has succeeded for 30 s while clients are being served, exit(3) and let the launch wrapper restart us;
    // the module reconnects and recovers on its own (proven). Before the first client completes a frame the
    // watchdog stays disarmed (last_ok anchor starts at process start + grace).
    std::atomic<double> s_last_execute_ok_us{0};
    std::atomic<uint64_t> s_frames_done{0};
    s_last_execute_ok_us.store(now_us());
    std::thread([&s_last_execute_ok_us, &s_frames_done] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            if (s_frames_done.load(std::memory_order_relaxed) == 0) continue;
            const double idle_s = (now_us() - s_last_execute_ok_us.load(std::memory_order_relaxed)) / 1e6;
            if (idle_s > 30.0) {
                std::printf("tcp watchdog: no successful execute for %.0f s - exiting for wrapper restart\n", idle_s);
                std::fflush(stdout);
                _exit(3);
            }
        }
    }).detach();
    for (;;) {
        const int client_fd = ::accept(server, nullptr, nullptr);
        if (client_fd < 0) continue;
        std::thread([&npu, &exec_mtx, &s_last_execute_ok_us, &s_frames_done, client_fd, one] {
            // 25 MB per round trip: Nagle + delayed ACK stalls measured ~300 ms on the device; disable Nagle and widen.
            ::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            const int buf = 4 * 1024 * 1024;
            ::setsockopt(client_fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
            ::setsockopt(client_fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
            // A mismatched client (the other arm) would otherwise park both sides in recv forever; bound every wait.
            timeval io_timeout{};
            io_timeout.tv_sec = 2;
            ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout));
            ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout));
            std::vector<uint8_t> in(static_cast<size_t>(kInW) * kInH * kInC);
            std::vector<uint8_t> out(static_cast<size_t>(kOutW) * kOutH * kOutC);
            std::vector<uint8_t> packed(out.size() / 2);  // compact-reply scratch (013)
            // Per-minute HTP tail histogram (018-9) for this connection.
            double win_start_us = now_us();
            uint64_t win_frames = 0, win_over50 = 0, win_over100 = 0;
            uint64_t win_hist[4] = {};
            double win_total_us = 0, win_worst_us = 0;
            int frames = 0;
            double total = 0, worst = 0;
            for (;;) {
                Request req{};
                if (!recv_all(client_fd, &req, sizeof(req))) break;
                if (req.magic != kMagic && req.magic != kMagicCompact) break;
                const bool compact = req.magic == kMagicCompact;
                if (req.width != kInW || req.height != kInH) {
                    std::printf("tcp: size mismatch: client sent %ux%u, this daemon expects %ux%u (start it with the "
                                "matching --arm); closing connection\n",
                                req.width, req.height, kInW, kInH);
                    Reply reply{};
                    reply.magic = req.magic;
                    reply.frame_id = req.frame_id;
                    reply.status = 12;  // size mismatch: wrong --arm on one side
                    send_all(client_fd, &reply, sizeof(reply));
                    break;
                }
                if (!recv_all(client_fd, in.data(), in.size())) break;
                Qnn_Tensor_t tin = npu.input_tensor;
                tin.v1.memType = QNN_TENSORMEMTYPE_RAW;
                tin.v1.clientBuf.data = in.data();
                tin.v1.clientBuf.dataSize = static_cast<uint32_t>(in.size());
                Qnn_Tensor_t tout = npu.main_out;
                tout.v1.memType = QNN_TENSORMEMTYPE_RAW;
                tout.v1.clientBuf.data = out.data();
                tout.v1.clientBuf.dataSize = static_cast<uint32_t>(out.size());
                Qnn_Tensor_t tdm = npu.dummy_out;
                tdm.v1.memType = QNN_TENSORMEMTYPE_RAW;
                tdm.v1.clientBuf.data = npu.dummy_buffer.data();
                tdm.v1.clientBuf.dataSize = static_cast<uint32_t>(npu.dummy_buffer.size());
                Qnn_Tensor_t outs[2] = {tout, tdm};
                Reply reply{};
                reply.magic = req.magic;
                reply.frame_id = req.frame_id;
                double dt = 0;
                uint64_t rc = 0;
                {
                    std::lock_guard<std::mutex> lock(exec_mtx);
                    const double t0 = now_us();
                    rc = npu.api.graphExecute(npu.graph, &tin, 1, outs, 2, nullptr, nullptr);
                    dt = now_us() - t0;
                    if (rc == 0) {
                        s_last_execute_ok_us.store(now_us(), std::memory_order_relaxed);
                        s_frames_done.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                reply.status = rc == 0 ? 0 : 11;
                reply.latency_us = static_cast<uint64_t>(dt);
                if (!send_all(client_fd, &reply, sizeof(reply))) break;
                if (reply.status != 0) break;
                if (compact) {
                    const auto* words = reinterpret_cast<const uint32_t*>(out.data());
                    auto* packed_words = reinterpret_cast<uint32_t*>(packed.data());
                    const size_t npix = out.size() / 8;
                    for (size_t i = 0; i < npix; ++i) packed_words[i] = words[2 * i];
                    if (!send_all(client_fd, packed.data(), packed.size())) break;
                } else {
                    if (!send_all(client_fd, out.data(), out.size())) break;
                }
                ++frames;
                total += dt;
                if (dt > worst) worst = dt;
                ++win_frames;
                win_total_us += dt;
                if (dt > win_worst_us) win_worst_us = dt;
                ++win_hist[dt >= 100000.0 ? 3 : dt >= 50000.0 ? 2 : dt >= 20000.0 ? 1 : 0];
                if (dt >= 50000.0) ++win_over50;
                if (dt >= 100000.0) ++win_over100;
                if (now_us() - win_start_us >= 60'000'000.0) {
                    std::printf("tcp htp minute: %llu frames, avg %.0f us, worst %.0f us, >50ms %llu, >100ms %llu, "
                                "buckets <20ms:%llu 20-50:%llu 50-100:%llu >100:%llu\n",
                                static_cast<unsigned long long>(win_frames),
                                win_total_us / static_cast<double>(win_frames), win_worst_us,
                                static_cast<unsigned long long>(win_over50),
                                static_cast<unsigned long long>(win_over100),
                                static_cast<unsigned long long>(win_hist[0]),
                                static_cast<unsigned long long>(win_hist[1]),
                                static_cast<unsigned long long>(win_hist[2]),
                                static_cast<unsigned long long>(win_hist[3]));
                    std::fflush(stdout);
                    win_start_us = now_us();
                    win_frames = win_over50 = win_over100 = 0;
                    win_hist[0] = win_hist[1] = win_hist[2] = win_hist[3] = 0;
                    win_total_us = win_worst_us = 0;
                }
            }
            if (frames > 0) std::printf("tcp client done: %d frames, npu avg %.0f us, worst %.0f us\n", frames,
                                        total / frames, worst);
            ::close(client_fd);
        }).detach();
    }
}

int client(int frames) {
    const int sock = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return 1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    std::snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", kSocketName);
    const socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + std::strlen(kSocketName));
    if (::connect(sock, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0) {
        std::printf("connect failed (is the daemon running?)\n");
        return 2;
    }
    AHardwareBuffer* in_buf = nullptr;
    AHardwareBuffer* out_buf = nullptr;
    // The AHB is raw memory for an int8 tensor: RGBA8 geometry is chosen so width*height*4 equals the tensor bytes
    // (in: lr_w*lr_h*16, out: out_w*out_h*8). The tensor shape is only what QNN is told at registration.
    if (!alloc_ahb(kInW, kInH * 4, &in_buf) || !alloc_ahb(kOutW, kOutH * 2, &out_buf)) {
        std::printf("AHardwareBuffer allocation failed\n");
        return 3;
    }
    const int in_fd = fd_of(in_buf);
    const int out_fd = fd_of(out_buf);
    if (in_fd < 0 || out_fd < 0) return 4;
    std::printf("client buffers: in fd=%d out fd=%d\n", in_fd, out_fd);

    double total_us = 0, max_us = 0;
    int ok = 0;
    for (int i = 0; i < frames; ++i) {
        Request req{kMagic, static_cast<uint32_t>(i), kInW, kInH};
        const int fds[kMaxFds] = {in_fd, out_fd};
        if (!send_with_fds(sock, &req, sizeof(req), fds, 2)) break;
        Reply reply{};
        int nfds = 0;
        int got[kMaxFds] = {-1, -1};
        if (!recv_with_fds(sock, &reply, sizeof(reply), got, &nfds)) break;
        if (reply.magic != kMagic || reply.status != 0) {
            std::printf("frame %d failed (status %d)\n", i, reply.status);
            break;
        }
        ++ok;
        total_us += static_cast<double>(reply.latency_us);
        if (reply.latency_us > max_us) max_us = static_cast<double>(reply.latency_us);
    }
    std::printf("round trip: %d/%d frames, avg %.0f us, worst %.0f us\n", ok, frames, ok ? total_us / ok : 0.0,
                max_us);
    AHardwareBuffer_release(in_buf);
    AHardwareBuffer_release(out_buf);
    ::close(sock);
    return ok == frames ? 0 : 5;
}

}  // namespace

int run(int argc, char** argv);

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    // Stay off the cores the game renders on (the reference daemon pins its threads to little cores for the same
    // reason): two quiet cores are plenty for the socket loop and FastRPC bookkeeping; the DSP does the compute.
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(0, &set);
        CPU_SET(1, &set);
        ::sched_setaffinity(0, sizeof(set), &set);
    }
    // QNN's teardown faults in the prepare library when the process exits after a graph was prepared; the daemon
    // never needs an orderly stdlib teardown, so exit paths leave through _exit instead of returning.
    const int rc = run(argc, argv);
    std::fflush(stdout);
    _exit(rc);
}

int bench(int frames) {
    Npu npu;
    if (!npu.init()) return 1;
    std::vector<uint8_t> in(static_cast<size_t>(kInW) * kInH * kInC, 0);
    std::vector<uint8_t> out(static_cast<size_t>(kOutW) * kOutH * kOutC, 0);
    std::vector<uint8_t> dummy(4096, 0);
    Qnn_Tensor_t tin = npu.input_tensor;
    tin.v1.memType = QNN_TENSORMEMTYPE_RAW;
    tin.v1.clientBuf.data = in.data();
    tin.v1.clientBuf.dataSize = static_cast<uint32_t>(in.size());
    Qnn_Tensor_t tout = npu.main_out;
    tout.v1.memType = QNN_TENSORMEMTYPE_RAW;
    tout.v1.clientBuf.data = out.data();
    tout.v1.clientBuf.dataSize = static_cast<uint32_t>(out.size());
    Qnn_Tensor_t tdm = npu.dummy_out;
    tdm.v1.memType = QNN_TENSORMEMTYPE_RAW;
    tdm.v1.clientBuf.data = dummy.data();
    tdm.v1.clientBuf.dataSize = static_cast<uint32_t>(dummy.size());
    Qnn_Tensor_t outs[2] = {tout, tdm};
    double total = 0, worst = 0;
    int ok = 0;
    for (int i = 0; i < frames; ++i) {
        const double t0 = now_us();
        const uint64_t rc = npu.api.graphExecute(npu.graph, &tin, 1, outs, 2, nullptr, nullptr);
        const double dt = now_us() - t0;
        if (rc != 0) {
            std::printf("execute failed rc=0x%llx\n", static_cast<unsigned long long>(rc));
            break;
        }
        ++ok;
        total += dt;
        if (dt > worst) worst = dt;
    }
    std::printf("npu-only: %d/%d frames, avg %.0f us, worst %.0f us\n", ok, frames, ok ? total / ok : 0.0, worst);
    return ok == frames ? 0 : 2;
}

int run(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--corner") == 0) {
            g_corner = static_cast<uint32_t>(std::strtoul(argv[i + 1], nullptr, 0));
        }
        if (std::strcmp(argv[i], "--power-profile") == 0) {
            g_power_profile = argv[i + 1];
        }
        if (std::strcmp(argv[i], "--context") == 0) {
            g_context_file = argv[i + 1];
        }
        if (std::strcmp(argv[i], "--arm") == 0) {
            g_arm = std::strcmp(argv[i + 1], "720") == 0 ? kArms[1] : kArms[0];
        }
    }
    if (std::strcmp(g_power_profile, "fixed") != 0 && std::strcmp(g_power_profile, "eco") != 0 &&
        std::strcmp(g_power_profile, "turbo") != 0) {
        std::printf("unknown --power-profile '%s' (fixed|eco|turbo); using fixed\n", g_power_profile);
        g_power_profile = "fixed";
    }
    kInW = g_arm.in_w;
    kInH = g_arm.in_h;
    kInC = g_arm.in_c;
    kOutW = g_arm.out_w;
    kOutH = g_arm.out_h;
    kOutC = g_arm.out_c;
    if (argc >= 2 && std::strcmp(argv[1], "--client") == 0) {
        const int frames = argc >= 3 ? std::atoi(argv[2]) : 100;
        return client(frames);
    }
    if (argc >= 2 && std::strcmp(argv[1], "--bench") == 0) {
        return bench(argc >= 3 ? std::atoi(argv[2]) : 50);
    }
    if (argc >= 2 && std::strcmp(argv[1], "--serve") == 0) return serve(0);
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--file-serve") == 0) return serve_files(argv[i + 1]);
        if (std::strcmp(argv[i], "--tcp") == 0) return serve_tcp(std::atoi(argv[i + 1]));
    }
    std::printf("usage: %s --serve|--client [frames]|--bench [frames] [--arm 720|1080] [--context fsr4_ctx.bin]\n",
                argv[0]);
    return 64;
}

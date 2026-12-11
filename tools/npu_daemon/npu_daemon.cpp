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
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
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
struct Arm {
    const char* model;
    uint32_t in_w, in_h, in_c;
    uint32_t out_w, out_h, out_c;
};
// The network is fully convolutional: each output resolution is its own quantized build (reference step 6).
constexpr Arm kArms[] = {
    {"libfsr4_model.so", 960, 540, 16, 1920, 1080, 8},      // 540p -> 1080p
    {"libfsr4_model_720.so", 640, 360, 16, 1280, 720, 8},   // 360p -> 720p
};
Arm g_arm = kArms[0];
uint32_t kInW, kInH, kInC, kOutW, kOutH, kOutC;
constexpr uint32_t kMaxOutputs = 4;
constexpr uint32_t kMagic = 0x4E505502;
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
    return AHardwareBuffer_allocate(&d, out) == 0 && *out;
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

// ---------------------------------------------------------------------------------------------------------------
// The QNN side: HTP device at arch V81, the quantized FSR4 model composed from its library, one graph finalized,
// then executed per request with the client's dmabufs as memhandles and the tiny dummy output on a host buffer.
// ---------------------------------------------------------------------------------------------------------------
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

    bool init() {
        kInW = g_arm.in_w; kInH = g_arm.in_h; kInC = g_arm.in_c;
        kOutW = g_arm.out_w; kOutH = g_arm.out_h; kOutC = g_arm.out_c;
        void* htp = ::dlopen("libQairtHtp.so", RTLD_NOW | RTLD_LOCAL);
        if (!htp) htp = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
        if (!htp) {
            std::printf("dlopen HTP backend failed\n");
            return false;
        }
        auto get_providers = reinterpret_cast<GetProvidersFn>(::dlsym(htp, "QnnInterface_getProviders"));
        const void** providers = nullptr;
        uint32_t count = 0;
        if (!get_providers || get_providers(&providers, &count) != 0 || count == 0) return false;
        api = static_cast<const QnnInterface_t*>(providers[0])->QNN_INTERFACE_VER_NAME;

        if (api.backendCreate(nullptr, nullptr, &backend) != 0 || !backend) return false;
        QnnHtpDevice_CustomConfig_t htp_cfg = {};
        htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
        htp_cfg.arch.deviceId = 0;
        htp_cfg.arch.arch = QNN_HTP_DEVICE_ARCH_V81;
        QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
        dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
        dev_cfg.customConfig = &htp_cfg;
        const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
        if (api.deviceCreate(nullptr, dev_cfgs, &device) != 0 || !device) return false;
        if (api.contextCreate(backend, device, nullptr, &context) != 0 || !context) return false;

        // Burst-equivalent power vote: without it DCVS ramps between executes and the frame budget is noise.
        QnnDevice_Infrastructure_t infra = nullptr;
        if (api.deviceGetInfrastructure(&infra) == 0 && infra &&
            infra->infraType == QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) {
            uint32_t power_id = 0;
            if (infra->perfInfra.createPowerConfigId(0, 0, &power_id) == 0) {
                QnnHtpPerfInfrastructure_DcvsV3_t dcvs = {};
                dcvs.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
                dcvs.setSleepLatency = 1;
                dcvs.sleepLatency = 100;
                dcvs.setBusParams = 1;
                dcvs.busVoltageCornerMin = dcvs.busVoltageCornerTarget = dcvs.busVoltageCornerMax =
                    DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                dcvs.setCoreParams = 1;
                dcvs.coreVoltageCornerMin = dcvs.coreVoltageCornerTarget = dcvs.coreVoltageCornerMax =
                    DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                QnnHtpPerfInfrastructure_PowerConfig_t cfg = {};
                cfg.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
                cfg.dcvsV3Config = dcvs;
                QnnHtpPerfInfrastructure_PowerConfig_t rpc = {};
                rpc.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
                rpc.rpcPollingTimeConfig = 9999;
                const QnnHtpPerfInfrastructure_PowerConfig_t* cfgs[] = {&cfg, &rpc, nullptr};
                infra->perfInfra.setPowerConfig(power_id, cfgs);
            }
        }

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
        if (graphs[0]->numInputTensors != 1 || graphs[0]->numOutputTensors != 2) {
            std::printf("unexpected IO: %u inputs, %u outputs\n", graphs[0]->numInputTensors,
                        graphs[0]->numOutputTensors);
            return false;
        }
        input_tensor = graphs[0]->inputTensors[0];
        // The main output is the big one; the dummy slice is [1,1,1,*] on a host buffer.
        main_out = graphs[0]->outputTensors[0];
        dummy_out = graphs[0]->outputTensors[1];
        if (main_out.v2.dimensions && main_out.v2.dimensions[1] < main_out.v2.dimensions[2] &&
            main_out.v2.dimensions[2] == 1) {
            std::swap(main_out, dummy_out);
        }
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
        const uint64_t warm = api.graphExecute(graph, &in, 1, outs, 2, nullptr, nullptr);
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
    if (!alloc_ahb(kInW, kInH, &in_buf) || !alloc_ahb(kOutW, kOutH, &out_buf)) return 3;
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
    // QNN's teardown faults in the prepare library when the process exits after a graph was prepared; the daemon
    // never needs an orderly stdlib teardown, so exit paths leave through _exit instead of returning.
    const int rc = run(argc, argv);
    std::fflush(stdout);
    _exit(rc);
}

int run(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--arm") == 0) {
            g_arm = std::strcmp(argv[i + 1], "720") == 0 ? kArms[1] : kArms[0];
        }
    }
    if (argc >= 2 && std::strcmp(argv[1], "--client") == 0) {
        const int frames = argc >= 3 ? std::atoi(argv[2]) : 100;
        return client(frames);
    }
    if (argc >= 2 && std::strcmp(argv[1], "--serve") == 0) return serve(0);
    std::printf("usage: %s --serve|--client [frames] [--arm 720|1080]\n", argv[0]);
    return 64;
}

// NPU upscale daemon: the shell-domain half of the HTP frame bridge.
//
// Why a daemon at all: on this firmware the game's app process cannot open the vendor DSP (SELinux, untrusted_app),
// but the shell domain can, and the Hexagon executes a 720p learned upscale in ~1.4 ms there (measured). So the
// upscaler lives in a process started over adb, and the game only exchanges buffers with it.
//
// This is milestone 0 of probes/npu_probe/npu-upscaler-plan.md: the socket, the SCM_RIGHTS handoff of AHardwareBuffer
// dmabuf fds, QNN registration and execution, and a latency report - with the small test graph that is already on the
// phone. The model worth running (FSR4 W8A8 for HTP v81) comes later and only changes the graph.
//
// Build (standalone executable, no APK):
//   $NDK/.../aarch64-linux-android34-clang++ -std=c++17 -O2 -fPIE -pie \
//       tools/npu_daemon/npu_daemon.cpp -o npu_daemon \
//       -I work/qairt/include -landroid -llog -ldl -static-libstdc++
// Run on the phone, from the directory holding the QNN libraries:
//   adb shell "cd /data/local/tmp/qnn && LD_LIBRARY_PATH=. ADSP_LIBRARY_PATH=. ./npu_daemon --serve &"
//   adb shell "cd /data/local/tmp/qnn && LD_LIBRARY_PATH=. ADSP_LIBRARY_PATH=. ./npu_daemon --client 200"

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

constexpr const char* kSocketName = "cyport_npu_upscaler";  // abstract namespace: no filesystem type to pass
constexpr uint32_t kWidth = 512;       // test graph input: RGBA8888 512x512
constexpr uint32_t kHeight = 512;
constexpr uint32_t kInChannels = 4;
constexpr uint32_t kOutChannels = 8;   // output bytes == RGBA8888 1024x512
constexpr uint32_t kMagic = 0x4E505501;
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

constexpr const char* kTag = "NPU_DAEMON";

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
            const int count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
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
    d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    d.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
              AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    return AHardwareBuffer_allocate(&d, out) == 0 && *out;
}

Qnn_MemHandle_t register_ahb(const QNN_INTERFACE_VER_TYPE& api, Qnn_ContextHandle_t context, int fd, uint32_t w,
                             uint32_t h, uint32_t c) {
    Qnn_MemHandle_t handle = nullptr;
    uint32_t dims[4] = {1, h, w, c};
    Qnn_MemDescriptor_t desc = QNN_MEM_DESCRIPTOR_INIT;
    desc.memShape.numDim = 4;
    desc.memShape.dimSize = dims;
    desc.dataType = QNN_DATATYPE_UINT_8;
    desc.memType = QNN_MEM_TYPE_DMA_BUF;
    desc.dmaBufInfo.fd = fd;
    if (api.memRegister(context, &desc, 1, &handle) != 0) return nullptr;
    return handle;
}

// ---------------------------------------------------------------------------------------------------------------
// The QNN side, identical in shape to zero_copy_exec_probe.cpp: HTP device at arch V81, model composed from
// libqnn_mem.so, graph finalized once, then executed per request.
// ---------------------------------------------------------------------------------------------------------------
struct Npu {
    QNN_INTERFACE_VER_TYPE api{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    Qnn_Tensor_t input_tensor{};
    Qnn_Tensor_t output_tensor{};

    bool init() {
        void* htp = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
        if (!htp) {
            std::printf("dlopen libQnnHtp.so failed\n");
            return false;
        }
        auto get_providers = reinterpret_cast<GetProvidersFn>(::dlsym(htp, "QnnInterface_getProviders"));
        const void** providers = nullptr;
        uint32_t count = 0;
        if (!get_providers || get_providers(&providers, &count) != 0 || count == 0) return false;
        api = static_cast<const QnnInterface_t*>(providers[0])->QNN_INTERFACE_VER_NAME;

        std::printf("step: backendCreate\n");
        if (api.backendCreate(nullptr, nullptr, &backend) != 0 || !backend) return false;
        QnnHtpDevice_CustomConfig_t htp_cfg = {};
        htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
        htp_cfg.arch.deviceId = 0;
        htp_cfg.arch.arch = QNN_HTP_DEVICE_ARCH_V81;
        QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
        dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
        dev_cfg.customConfig = &htp_cfg;
        const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
        std::printf("step: deviceCreate\n");
        if (api.deviceCreate(nullptr, dev_cfgs, &device) != 0 || !device) return false;
        std::printf("step: contextCreate\n");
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

        void* model = ::dlopen("libqnn_mem.so", RTLD_NOW | RTLD_LOCAL);
        if (!model) {
            std::printf("dlopen libqnn_mem.so failed (the model library must sit next to the daemon)\n");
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
        std::printf("step: composed, finalizing\n");
        if (api.graphFinalize(graph, nullptr, nullptr) != 0) return false;
        std::printf("step: finalized\n");
        std::printf("step: graph inputs=%u outputs=%u\n", graphs[0]->numInputTensors, graphs[0]->numOutputTensors);
        input_tensor = graphs[0]->inputTensors[0];
        output_tensor = graphs[0]->outputTensors[0];
        std::printf("step: tensors read\n");

        // QNN prepares the finalized graph asynchronously (libQnnHtpPrepare threads). A first execute with plain
        // client buffers completes that preparation and is what zero_copy_exec_probe does; without it the process
        // faults in the prepare library while it waits for a client.
        std::vector<uint8_t> warm_in(kWidth * kHeight * kInChannels, 0);
        std::vector<uint8_t> warm_out(kWidth * 2 * kHeight * 4, 0);
        Qnn_Tensor_t in = input_tensor;
        in.v1.memType = QNN_TENSORMEMTYPE_RAW;
        in.v1.clientBuf.data = warm_in.data();
        in.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_in.size());
        Qnn_Tensor_t out = output_tensor;
        out.v1.memType = QNN_TENSORMEMTYPE_RAW;
        out.v1.clientBuf.data = warm_out.data();
        out.v1.clientBuf.dataSize = static_cast<uint32_t>(warm_out.size());
        const uint64_t warm = api.graphExecute(graph, &in, 1, &out, 1, nullptr, nullptr);
        std::printf("step: warm-up rc=0x%llx\n", static_cast<unsigned long long>(warm));
        return warm == 0;
    }

    // Registers the client's two dmabufs once and reuses the handles; a per-frame memRegister would add host cost.
    bool execute(Qnn_MemHandle_t in_handle, Qnn_MemHandle_t out_handle) {
        Qnn_Tensor_t in = input_tensor;
        in.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        in.v1.memHandle = in_handle;
        Qnn_Tensor_t out = output_tensor;
        out.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        out.v1.memHandle = out_handle;
        return api.graphExecute(graph, &in, 1, &out, 1, nullptr, nullptr) == 0;
    }
};

std::vector<uint8_t> read_file(const char* path, bool* ok) {
    std::vector<uint8_t> data;
    FILE* f = std::fopen(path, "rb");
    *ok = f != nullptr;
    if (!f) return data;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size > 0) {
        data.resize(static_cast<size_t>(size));
        *ok = std::fread(data.data(), 1, data.size(), f) == data.size();
    }
    std::fclose(f);
    return data;
}

int serve(int iterations_hint) {
    Npu npu;
    if (!npu.init()) {
        std::printf("NPU init failed\n");
        return 1;
    }
    std::printf("step: init done\n");
    std::fflush(stdout);
    const int server = ::socket(AF_UNIX, SOCK_STREAM, 0);
    std::printf("step: socket %d\n", server);
    if (server < 0) return 2;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    // Abstract socket: sun_path[0] = 0 and the name right after it. No inode, so no SELinux directory check.
    addr.sun_path[0] = '\0';
    std::snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", kSocketName);
    const socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + std::strlen(kSocketName));
    if (::bind(server, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0) {
        std::printf("bind failed: errno=%d (%s)\n", errno, std::strerror(errno));
        return 3;
    }
    std::printf("step: bound\n");
    if (::listen(server, 1) != 0) return 4;
    std::printf("step: listening\n");
    std::printf("serving @%s (graph %ux%u -> %ux%u)\n", kSocketName, kWidth, kHeight, kWidth * 2, kHeight);

    for (;;) {
        const int client = ::accept(server, nullptr, nullptr);
        if (client < 0) continue;
        std::printf("client connected\n");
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
                in_handle = register_ahb(npu.api, npu.context, fds[0], kWidth, kHeight, kInChannels);
                in_fd_cached = fds[0];
            } else {
                ::close(fds[0]);  // same buffer as last time: keep the cached handle, drop the duplicate fd
            }
            if (fds[1] != out_fd_cached) {
                if (out_handle) npu.api.memDeRegister(&out_handle, 1);
                out_handle = register_ahb(npu.api, npu.context, fds[1], kWidth * 2, kHeight, 4);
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
        // The listening socket stays bound in the abstract namespace; accept() again for the next client.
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
    if (!alloc_ahb(kWidth, kHeight, &in_buf) || !alloc_ahb(kWidth * 2, kHeight, &out_buf)) return 3;
    const int in_fd = fd_of(in_buf);
    const int out_fd = fd_of(out_buf);
    if (in_fd < 0 || out_fd < 0) return 4;
    std::printf("client buffers: in fd=%d out fd=%d\n", in_fd, out_fd);

    double total_us = 0, max_us = 0;
    int ok = 0;
    for (int i = 0; i < frames; ++i) {
        Request req{kMagic, static_cast<uint32_t>(i), kWidth, kHeight};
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
    // QNN's teardown faults in libQnnHtpPrepare when the process exits after a graph has been prepared; the daemon
    // never needs an orderly stdlib teardown, so exit paths leave through _exit instead of returning.
    const int rc = run(argc, argv);
    std::fflush(stdout);
    _exit(rc);
}

int run(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--client") == 0) {
        const int frames = argc >= 3 ? std::atoi(argv[2]) : 100;
        return client(frames);
    }
    if (argc >= 2 && std::strcmp(argv[1], "--serve") == 0) return serve(0);
    if (argc >= 2 && std::strcmp(argv[1], "--npu-only") == 0) {
        Npu npu;
        if (!npu.init()) return 1;
        std::printf("npu-only: init ok, sleeping 10 s\n");
        std::fflush(stdout);
        for (int i = 0; i < 10; ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            std::printf("npu-only: %d s alive\n", i + 1);
        }
        return 0;
    }
    std::printf("usage: %s --serve | --client [frames]\n", argv[0]);
    return 64;
}

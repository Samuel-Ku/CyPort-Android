// Zero-copy feasibility probe: can the HTP backend register an AHardwareBuffer as a custom shared buffer?
//
// This is the gate for the NPU upscaler (spec D4): compute is already proven faster than the GPU, so the remaining
// question is whether the frame can be handed to the cDSP without a CPU round-trip. The probe answers, in order:
//   1. does AHardwareBuffer_allocate give us a native handle and a usable fd;
//   2. does QnnMem_register accept that fd as QNN_MEM_TYPE_CUSTOM / QNN_HTP_MEM_SHARED_BUFFER;
//   3. how long does registration take (it must be a one-off, not per frame).
//
// Run it from adb shell in the same directory as the QNN libraries:
//   LD_LIBRARY_PATH=. ADSP_LIBRARY_PATH=. ./zero_copy_probe

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>
#include <unistd.h>

#include "QnnBackend.h"
#include "QnnCommon.h"
#include "QnnContext.h"
#include "QnnDevice.h"
#include "QnnHtpCommon.h"
#include "QnnHtpMem.h"
#include "QnnInterface.h"
#include "QnnMem.h"

#include <dlfcn.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kWidth = 512;
constexpr uint32_t kHeight = 512;

// Not exported by the QNN headers as a typedef; same shape as QnnInterface_getProviders.
using QnnInterfaceGetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);
QnnInterfaceGetProvidersFn g_getProviders = nullptr;

// native_handle_t lives in a private header; the layout has been stable since libcutils introduced it.
struct NativeHandleLayout {
    int version;
    int numFds;
    int numInts;
    int data[0];
};
using GetNativeHandleFn = const NativeHandleLayout* (*)(AHardwareBuffer*);

bool load_qnn(void*& lib) {
    lib = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::printf("dlopen libQnnHtp.so=FAIL %s\n", dlerror() ? dlerror() : "?");
        return false;
    }
    g_getProviders = reinterpret_cast<QnnInterfaceGetProvidersFn>(::dlsym(lib, "QnnInterface_getProviders"));
    if (!g_getProviders) {
        std::printf("QnnInterface_getProviders=missing\n");
        return false;
    }
    const void** providers = nullptr;
    uint32_t count = 0;
    const uint64_t rc = g_getProviders(&providers, &count);
    std::printf("getProviders rc=0x%llx providers=%u\n", static_cast<unsigned long long>(rc), count);
    return rc == 0 && count > 0 && providers;
}

}  // namespace

int main() {
    void* lib = nullptr;
    if (!load_qnn(lib)) return 1;

    const void** providers = nullptr;
    uint32_t count = 0;
    g_getProviders(&providers, &count);
    const auto* provider = static_cast<const QnnInterface_t*>(providers[0]);
    const auto& api = provider->QNN_INTERFACE_VER_NAME;

    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    uint64_t rc = api.backendCreate(nullptr, nullptr, &backend);
    std::printf("backendCreate rc=0x%llx\n", static_cast<unsigned long long>(rc));
    if (rc != QNN_SUCCESS || !backend) return 2;

    rc = api.deviceCreate(nullptr, nullptr, &device);
    std::printf("deviceCreate rc=0x%llx\n", static_cast<unsigned long long>(rc));
    if (rc != QNN_SUCCESS || !device) return 3;

    // A context loaded from a compiled binary is the shape a production path uses; memory registration is then
    // defined against a graph the backend has already compiled. Falls back to a freshly created context.
    std::vector<uint8_t> binary;
    FILE* f = std::fopen("out/bench.bin.bin", "rb");
    if (f) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        binary.resize(static_cast<size_t>(size));
        if (std::fread(binary.data(), 1, binary.size(), f) != binary.size()) binary.clear();
        std::fclose(f);
        std::printf("context binary loaded: %zu bytes\n", binary.size());
    }
    if (!binary.empty()) {
        rc = api.contextCreateFromBinary(backend, device, nullptr, binary.data(), binary.size(), &context, nullptr);
        std::printf("contextCreateFromBinary rc=0x%llx\n", static_cast<unsigned long long>(rc));
    }
    if (rc != QNN_SUCCESS || !context) {
        rc = api.contextCreate(backend, device, nullptr, &context);
        std::printf("contextCreate rc=0x%llx\n", static_cast<unsigned long long>(rc));
        if (rc != QNN_SUCCESS || !context) return 4;
    }

    // Registering memory is only meaningful against a context that owns a graph (the backend derives the shared
    // buffer requirements from it). Compose our model into this context first, exactly as qnn-net-run does.
    if (binary.empty()) {
    void* model_lib = ::dlopen("libqnn_bench.so", RTLD_NOW | RTLD_LOCAL);
    if (!model_lib) {
        std::printf("dlopen libqnn_bench.so=FAIL %s\n", dlerror() ? dlerror() : "?");
        return 8;
    }
    // QnnModel.hpp is not included here; ModelError_t is an enum, i.e. an int on the ABI.
    using ComposeFn = int (*)(Qnn_BackendHandle_t, QNN_INTERFACE_VER_TYPE, Qnn_ContextHandle_t,
                                       const void*, uint32_t, void***, uint32_t*, bool, QnnLog_Callback_t,
                                       QnnLog_Level_t);
    auto compose = reinterpret_cast<ComposeFn>(::dlsym(model_lib, "QnnModel_composeGraphs"));
    if (!compose) {
        std::printf("QnnModel_composeGraphs=missing\n");
        return 9;
    }
    void** graphs = nullptr;
    uint32_t num_graphs = 0;
    const int model_err =
        compose(backend, api, context, nullptr, 0, &graphs, &num_graphs, true, nullptr, QNN_LOG_LEVEL_ERROR);
    std::printf("composeGraphs err=%d graphs=%u\n", static_cast<int>(model_err), num_graphs);
    if (model_err != 0) return 10;
    }

    // 1./2. Matrix: which usage flags and which mem type does the HTP backend actually accept? The audit's point 1
    // says the allocation flags decide whether the DMA-BUF is usable by the cDSP at all, so every plausible
    // combination is tried and reported instead of guessing.
    struct Combo {
        const char* name;
        uint64_t usage;
        uint32_t format;
        Qnn_MemType_t memType;
    };
    const Combo combos[] = {
        {"GPU+CPU_READ/WRITE (rgba8888)", AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                                              AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
         AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, QNN_MEM_TYPE_CUSTOM},
        {"CPU_READ/WRITE only (rgba8888)", AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
         AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, QNN_MEM_TYPE_CUSTOM},
        {"GPU_SAMPLED only (rgba8888)", AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
         QNN_MEM_TYPE_CUSTOM},
        {"GPU+CPU, ION memtype", AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                     AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
         AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, QNN_MEM_TYPE_ION},
        {"GPU+CPU, vendor bit", AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                    AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | (1ULL << 28),
         AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, QNN_MEM_TYPE_CUSTOM},
        {"GPU+CPU, blob format", AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
         AHARDWAREBUFFER_FORMAT_BLOB, QNN_MEM_TYPE_CUSTOM},
        {"ION memtype, gpu+cpu", AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                     AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
         AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, QNN_MEM_TYPE_ION},
        {"DMA_BUF memtype, gpu+cpu", AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                         AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
         AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, QNN_MEM_TYPE_DMA_BUF},
    };

    uint32_t dims[4] = {1, kHeight, kWidth, 4};
    for (const auto& c : combos) {
        AHardwareBuffer_Desc d = {};
        d.width = c.format == AHARDWAREBUFFER_FORMAT_BLOB ? kWidth * kHeight * 4 : kWidth;
        d.height = c.format == AHARDWAREBUFFER_FORMAT_BLOB ? 1 : kHeight;
        d.layers = 1;
        d.format = c.format;
        d.usage = c.usage;
        AHardwareBuffer* buffer = nullptr;
        const int a = AHardwareBuffer_allocate(&d, &buffer);
        if (a != 0 || !buffer) {
            std::printf("%-32s allocate rc=%d\n", c.name, a);
            continue;
        }
        AHardwareBuffer_Desc got = {};
        AHardwareBuffer_describe(buffer, &got);
        void* android_lib = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        auto get_native_handle =
            android_lib ? reinterpret_cast<GetNativeHandleFn>(::dlsym(android_lib, "AHardwareBuffer_getNativeHandle"))
                        : nullptr;
        const NativeHandleLayout* h = get_native_handle ? get_native_handle(buffer) : nullptr;
        const int buffer_fd = (h && h->numFds > 0) ? h->data[0] : -1;
        QnnHtpMem_SharedBufferConfig_t shared = {};
        shared.fd = buffer_fd;
        shared.offset = 0;
        Qnn_MemDescriptor_t mem = QNN_MEM_DESCRIPTOR_INIT;
        mem.memShape.numDim = 4;
        mem.memShape.dimSize = dims;
        mem.memShape.shapeConfig = nullptr;
        mem.dataType = QNN_DATATYPE_UINT_8;
        mem.memType = c.memType;
        void* mapped = nullptr;
        if (c.memType == QNN_MEM_TYPE_CUSTOM) {
            mem.customInfo = &shared;
        } else if (c.memType == QNN_MEM_TYPE_ION) {
            mem.ionInfo.fd = buffer_fd;
        } else if (c.memType == QNN_MEM_TYPE_DMA_BUF) {
            // DMA-BUF wants the fd and the address the app mapped it at.
            if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                                     -1, nullptr, &mapped) == 0 && mapped) {
                mem.dmaBufInfo.fd = buffer_fd;
                mem.dmaBufInfo.data = mapped;
            } else {
                mem.dmaBufInfo.fd = buffer_fd;
                mem.dmaBufInfo.data = nullptr;
            }
        }
        Qnn_MemHandle_t handle = nullptr;
        const auto rt0 = std::chrono::steady_clock::now();
        const uint64_t reg = api.memRegister(context, &mem, 1, &handle);
        const auto rt1 = std::chrono::steady_clock::now();
        const double reg_ms = std::chrono::duration<double, std::milli>(rt1 - rt0).count();
        std::printf("%-32s %ux%u fmt=0x%x usage=0x%llx fd=%d -> rc=0x%llx %s (%.2f ms)\n", c.name, got.width,
                    got.height, got.format, static_cast<unsigned long long>(got.usage), buffer_fd,
                    static_cast<unsigned long long>(reg), (reg == 0 && handle) ? "OK" : "rejected", reg_ms);
        if (mapped) AHardwareBuffer_unlock(buffer, nullptr);
        if (reg == 0 && handle) {
            api.memDeRegister(&handle, 1);
            std::printf("VERDICT=REGISTERED (%s)\n", c.name);
        }
        AHardwareBuffer_release(buffer);
    }
    api.contextFree(context, nullptr);
    api.deviceFree(device);
    api.backendFree(backend);
    // buffers are released inside the loop below
    return rc == 0 ? 0 : 7;
}

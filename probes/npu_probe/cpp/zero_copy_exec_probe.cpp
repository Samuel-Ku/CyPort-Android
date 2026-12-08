// MEMHANDLE vs RAW: does binding an AHardwareBuffer to a graph tensor remove the per-execute copy?
//
// Spec D4 needs one number: the per-frame cost of handing a rendered frame to the HTP. The compute is already known
// (~0.3 ms int8 in BURST); this probe isolates the handoff. It composes a model whose input tensor is shaped exactly
// like an RGBA8888 512x512 buffer, then executes the same graph twice:
//   RAW       - input tensor from a client buffer (the backend copies it into its own fastrpc buffer per execute);
//   MEMHANDLE - input tensor backed by a registered AHardwareBuffer DMA-BUF (no copy on the host path).
// Both paths run alternating, N times each, with the HTP performance profile set to burst.
//
// Run from the directory holding the QNN libraries and libqnn_mem.so:
//   LD_LIBRARY_PATH=. ADSP_LIBRARY_PATH=. ./zero_copy_exec_probe

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>

#include <chrono>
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
#include "QnnHtpPerfInfrastructure.h"
#include "QnnInterface.h"
#include "QnnMem.h"
#include "QnnTypes.h"

namespace {

constexpr uint32_t kWidth = 512;
constexpr uint32_t kHeight = 512;
constexpr uint32_t kChannels = 4;
constexpr uint32_t kOutChannels = 8;
constexpr int kIters = 200;

using GetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);
struct NativeHandleLayout {
    int version;
    int numFds;
    int numInts;
    int data[0];
};
using GetNativeHandleFn = const NativeHandleLayout* (*)(AHardwareBuffer*);

// GraphInfo_t from the wrapper API, laid out as QnnModel.hpp declares it.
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

double now_ms() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

}  // namespace

int main() {
    void* htp = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
    if (!htp) {
        std::printf("dlopen libQnnHtp.so=FAIL\n");
        return 1;
    }
    auto get_providers = reinterpret_cast<GetProvidersFn>(::dlsym(htp, "QnnInterface_getProviders"));
    const void** providers = nullptr;
    uint32_t count = 0;
    if (!get_providers || get_providers(&providers, &count) != 0 || count == 0) return 2;
    const auto& api = static_cast<const QnnInterface_t*>(providers[0])->QNN_INTERFACE_VER_NAME;

    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    if (api.backendCreate(nullptr, nullptr, &backend) != 0 || !backend) return 3;
    if (api.deviceCreate(nullptr, nullptr, &device) != 0 || !device) return 4;
    if (api.contextCreate(backend, device, nullptr, &context) != 0 || !context) return 5;

    // Hold the DSP at its maximum corners for the whole comparison (the equivalent of qnn-net-run's "burst"): with
    // DCVS enabled the clock ramps between executes and swamps the difference we are trying to measure.
    QnnDevice_Infrastructure_t infra = nullptr;
    uint32_t power_id = 0;
    bool power_ok = false;
    if (api.deviceGetInfrastructure(&infra) == 0 && infra &&
        infra->perfInfra.createPowerConfigId(0, 0, &power_id) == 0) {
        QnnHtpPerfInfrastructure_DcvsV3_t dcvs = {};
        dcvs.contextId = 0;
        dcvs.setDcvsEnable = 1;
        dcvs.dcvsEnable = 0;                       // fixed performance, no DCVS ramping
        dcvs.setSleepDisable = 1;
        dcvs.sleepDisable = 1;                     // no sleep between executes
        dcvs.setBusParams = 1;
        dcvs.busVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        dcvs.busVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        dcvs.busVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        dcvs.setCoreParams = 1;
        dcvs.coreVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        dcvs.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        dcvs.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        QnnHtpPerfInfrastructure_PowerConfig_t cfg = {};
        cfg.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
        cfg.dcvsV3Config = dcvs;
        const QnnHtpPerfInfrastructure_PowerConfig_t* cfgs[] = {&cfg};
        power_ok = infra->perfInfra.setPowerConfig(power_id, cfgs) == 0;
    }
    std::printf("power config: %s\n", power_ok ? "fixed max corners" : "UNAVAILABLE (DCVS may ramp)");

    void* model = ::dlopen("libqnn_mem.so", RTLD_NOW | RTLD_LOCAL);
    if (!model) {
        std::printf("dlopen libqnn_mem.so=FAIL %s\n", dlerror() ? dlerror() : "?");
        return 6;
    }
    auto compose = reinterpret_cast<ComposeFn>(::dlsym(model, "QnnModel_composeGraphs"));
    if (!compose) return 7;
    GraphInfo** graphs = nullptr;
    uint32_t num_graphs = 0;
    if (compose(backend, api, context, nullptr, 0, &graphs, &num_graphs, true, nullptr, QNN_LOG_LEVEL_ERROR) != 0 ||
        num_graphs != 1) {
        std::printf("compose failed (graphs=%u)\n", num_graphs);
        return 8;
    }
    Qnn_GraphHandle_t graph = graphs[0]->graph;
    const uint64_t fin = api.graphFinalize(graph, nullptr, nullptr);
    std::printf("graph finalize rc=0x%llx inputs=%u outputs=%u\n", static_cast<unsigned long long>(fin),
                graphs[0]->numInputTensors, graphs[0]->numOutputTensors);
    if (fin != 0) return 9;

    // Input tensor shaped like the frame buffer, and output tensors sized from the graph's own description.
    Qnn_Tensor_t input_raw = graphs[0]->inputTensors[0];
    const uint32_t in_bytes = kWidth * kHeight * kChannels;
    std::vector<uint8_t> in_buf(in_bytes, 7);

    std::vector<std::vector<uint8_t>> out_bufs;
    std::vector<Qnn_Tensor_t> outputs;
    for (uint32_t i = 0; i < graphs[0]->numOutputTensors; ++i) {
        Qnn_Tensor_t t = graphs[0]->outputTensors[i];
        if (t.v1.type != QNN_TENSOR_TYPE_APP_READ) continue;
        size_t elems = 1;
        for (uint32_t d = 0; d < t.v1.rank; ++d) elems *= t.v1.dimensions[d];
        out_bufs.emplace_back(elems, 0);  // every tensor in this model is uint8
        t.v1.memType = QNN_TENSORMEMTYPE_RAW;
        t.v1.clientBuf.data = out_bufs.back().data();
        t.v1.clientBuf.dataSize = static_cast<uint32_t>(out_bufs.back().size());
        outputs.push_back(t);
        std::printf("app output %s elems=%zu\n", t.v1.name ? t.v1.name : "?", elems);
    }
    const uint32_t num_out = static_cast<uint32_t>(outputs.size());
    Qnn_Tensor_t* out_ptr = outputs.data();

    // 1. RAW path: exactly what the runtime does today when it hands the backend a client pointer.
    Qnn_Tensor_t input = input_raw;
    input.v1.memType = QNN_TENSORMEMTYPE_RAW;
    input.v1.clientBuf.data = in_buf.data();
    input.v1.clientBuf.dataSize = in_bytes;
    Qnn_Tensor_t in_arrays_raw[1] = {input};
    api.graphExecute(graph, in_arrays_raw, 1, out_ptr, num_out, nullptr, nullptr);

    // 2. MEMHANDLE path: a real AHardwareBuffer registered as a DMA-BUF, no host copy per execute.
    AHardwareBuffer_Desc desc = {};
    desc.width = kWidth;
    desc.height = kHeight;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    AHardwareBuffer* buffer = nullptr;
    if (AHardwareBuffer_allocate(&desc, &buffer) != 0 || !buffer) return 10;
    AHardwareBuffer_Desc got = {};
    AHardwareBuffer_describe(buffer, &got);
    std::printf("buffer %ux%u stride=%u\n", got.width, got.height, got.stride);

    void* android_lib = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    auto get_native_handle =
        android_lib ? reinterpret_cast<GetNativeHandleFn>(::dlsym(android_lib, "AHardwareBuffer_getNativeHandle"))
                    : nullptr;
    const NativeHandleLayout* handle = get_native_handle ? get_native_handle(buffer) : nullptr;
    if (!handle || handle->numFds < 1) return 11;
    const int fd = handle->data[0];

    void* mapped = nullptr;
    if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &mapped) != 0 || !mapped)
        return 12;
    std::memset(mapped, 7, in_bytes);
    AHardwareBuffer_unlock(buffer, nullptr);

    uint32_t dims[4] = {1, kHeight, kWidth, kChannels};
    Qnn_MemDescriptor_t mem = QNN_MEM_DESCRIPTOR_INIT;
    mem.memShape.numDim = 4;
    mem.memShape.dimSize = dims;
    mem.memShape.shapeConfig = nullptr;
    mem.dataType = QNN_DATATYPE_UINT_8;
    mem.memType = QNN_MEM_TYPE_DMA_BUF;
    mem.dmaBufInfo.fd = fd;
    mem.dmaBufInfo.data = nullptr;  // the backend maps from the fd; a stale CPU mapping would defeat the purpose
    Qnn_MemHandle_t mem_handle = nullptr;
    const uint64_t reg = api.memRegister(context, &mem, 1, &mem_handle);
    std::printf("memRegister(DMA_BUF) rc=0x%llx\n", static_cast<unsigned long long>(reg));
    if (reg != 0 || !mem_handle) return 13;

    Qnn_Tensor_t input_mem = input_raw;
    input_mem.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
    input_mem.v1.memHandle = mem_handle;
    Qnn_Tensor_t in_arrays_mem[1] = {input_mem};
    const uint64_t warm = api.graphExecute(graph, in_arrays_mem, 1, out_ptr, num_out, nullptr, nullptr);
    std::printf("graphExecute(MEMHANDLE) warm-up rc=0x%llx\n", static_cast<unsigned long long>(warm));
    if (warm != 0) return 14;

    // 3. Alternate the two paths so thermal and clock drift hit both equally.
    double t_raw = 0, t_mem = 0, min_raw = 1e9, min_mem = 1e9;
    for (int i = 0; i < kIters; ++i) {
        double a = now_ms();
        api.graphExecute(graph, in_arrays_raw, 1, out_ptr, num_out, nullptr, nullptr);
        double d = now_ms() - a;
        t_raw += d;
        if (d < min_raw) min_raw = d;

        a = now_ms();
        api.graphExecute(graph, in_arrays_mem, 1, out_ptr, num_out, nullptr, nullptr);
        d = now_ms() - a;
        t_mem += d;
        if (d < min_mem) min_mem = d;
    }
    std::printf("RAW       avg=%.3f ms min=%.3f ms\n", t_raw / kIters, min_raw);
    std::printf("MEMHANDLE avg=%.3f ms min=%.3f ms\n", t_mem / kIters, min_mem);
    std::printf("VERDICT=%s\n", t_mem < t_raw * 0.9 ? "MEMHANDLE_FASTER" : "NO_MEASURABLE_DIFFERENCE");

    api.memDeRegister(&mem_handle, 1);
    AHardwareBuffer_release(buffer);
    api.contextFree(context, nullptr);
    api.deviceFree(device);
    api.backendFree(backend);
    return 0;
}

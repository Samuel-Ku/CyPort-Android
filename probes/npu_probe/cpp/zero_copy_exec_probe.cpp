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
#include "QnnHtpDeviceConfigShared.h"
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
    QnnHtpDevice_CustomConfig_t htp_cfg = {};
    htp_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
    htp_cfg.arch.deviceId = 0;
    htp_cfg.arch.arch = QNN_HTP_DEVICE_ARCH_V81;
    QnnDevice_Config_t dev_cfg = QNN_DEVICE_CONFIG_INIT;
    dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
    dev_cfg.customConfig = &htp_cfg;
    const QnnDevice_Config_t* dev_cfgs[] = {&dev_cfg, nullptr};
    if (api.deviceCreate(nullptr, dev_cfgs, &device) != 0 || !device) return 4;
    std::printf("deviceCreate with arch=V81 config\n");
    if (api.contextCreate(backend, device, nullptr, &context) != 0 || !context) return 5;

    // Hold the DSP at its maximum corners for the whole comparison (the equivalent of qnn-net-run's "burst"): with
    // DCVS enabled the clock ramps between executes and swamps the difference we are trying to measure.
    QnnDevice_Infrastructure_t infra = nullptr;
    uint32_t power_id = 0;
    bool power_ok = false;
    const uint64_t infra_rc = api.deviceGetInfrastructure(&infra);
    std::printf("deviceGetInfrastructure rc=0x%llx infra=%p\n", static_cast<unsigned long long>(infra_rc),
                static_cast<void*>(infra));
    if (infra_rc == 0 && infra) {
        std::printf("infraType=%d (PERF=%d)\n", static_cast<int>(infra->infraType),
                    static_cast<int>(QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF));
    }
    if (infra_rc == 0 && infra && infra->infraType == QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) {
        const uint64_t id_rc = infra->perfInfra.createPowerConfigId(0, 0, &power_id);
        std::printf("createPowerConfigId rc=0x%llx id=%u\n", static_cast<unsigned long long>(id_rc), power_id);
        if (id_rc != 0) { /* fall through without power config */ }
        else {
        QnnHtpPerfInfrastructure_DcvsV3_t dcvs = {};
        dcvs.contextId = 0;
        dcvs.setDcvsEnable = 0;
        dcvs.dcvsEnable = 0;
        dcvs.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
        dcvs.setSleepLatency = 1;
        dcvs.sleepLatency = 100;   // microseconds; a zero latency fails validation on v79/v81
        dcvs.setSleepDisable = 0;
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
        // The net-run extension also votes for a long RPC polling window so the fastrpc thread does not sleep between
        // executes; v79/v81 validation appears to want it in the same call as the DCVS vote.
        QnnHtpPerfInfrastructure_PowerConfig_t rpc = {};
        rpc.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
        rpc.rpcPollingTimeConfig = 9999;
        QnnHtpPerfInfrastructure_PowerConfig_t ctl = {};
        ctl.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_CONTROL_LATENCY;
        ctl.rpcControlLatencyConfig = 100;
        const QnnHtpPerfInfrastructure_PowerConfig_t* cfgs[] = {&cfg, &rpc, &ctl, nullptr};
        const uint64_t set_rc = infra->perfInfra.setPowerConfig(power_id, cfgs);
        std::printf("setPowerConfig rc=0x%llx\n", static_cast<unsigned long long>(set_rc));
        power_ok = set_rc == 0;
        }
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

    // Input tensor shaped like an RGBA8888 512x512 frame buffer, output shaped like an RGBA8888 1024x512 buffer:
    // 512*512*8 uint8 == 1024*512*4 bytes, so the tensor maps one-to-one onto the buffer with no packing step.
    Qnn_Tensor_t input_raw = graphs[0]->inputTensors[0];
    const uint32_t in_elems = kWidth * kHeight * kChannels;
    const uint32_t out_elems = kWidth * kHeight * kOutChannels;
    std::vector<uint8_t> in_buf(in_elems, 7);
    std::vector<uint8_t> out_buf(out_elems, 0);
    input_raw.v1.memType = QNN_TENSORMEMTYPE_RAW;
    input_raw.v1.clientBuf.data = in_buf.data();
    input_raw.v1.clientBuf.dataSize = in_elems;

    Qnn_Tensor_t out_raw = graphs[0]->outputTensors[0];
    std::printf("app output %s type=%d elems=%u\n", out_raw.v1.name ? out_raw.v1.name : "?", out_raw.v1.type,
                out_elems);
    out_raw.v1.memType = QNN_TENSORMEMTYPE_RAW;
    out_raw.v1.clientBuf.data = out_buf.data();
    out_raw.v1.clientBuf.dataSize = out_elems;

    void* android_lib = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    auto get_native_handle =
        android_lib ? reinterpret_cast<GetNativeHandleFn>(::dlsym(android_lib, "AHardwareBuffer_getNativeHandle"))
                    : nullptr;
    if (!get_native_handle) return 10;

    auto alloc_buffer = [&](uint32_t w, uint32_t h, AHardwareBuffer** out) {
        AHardwareBuffer_Desc d = {};
        d.width = w;
        d.height = h;
        d.layers = 1;
        d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        d.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
        if (AHardwareBuffer_allocate(&d, out) != 0 || !*out) return false;
        AHardwareBuffer_Desc got = {};
        AHardwareBuffer_describe(*out, &got);
        std::printf("buffer %ux%u stride=%u\n", got.width, got.height, got.stride);
        return true;
    };

    AHardwareBuffer* in_buffer = nullptr;
    AHardwareBuffer* out_buffer = nullptr;
    if (!alloc_buffer(kWidth, kHeight, &in_buffer)) return 11;
    if (!alloc_buffer(kWidth * 2, kHeight, &out_buffer)) return 12;

    const NativeHandleLayout* in_handle_h = get_native_handle(in_buffer);
    const NativeHandleLayout* out_handle_h = get_native_handle(out_buffer);
    if (!in_handle_h || in_handle_h->numFds < 1 || !out_handle_h || out_handle_h->numFds < 1) return 13;

    auto register_fd = [&](int fd, uint32_t w, uint32_t h, uint32_t c, Qnn_MemHandle_t* out) {
        uint32_t d[4] = {1, h, w, c};
        Qnn_MemDescriptor_t m = QNN_MEM_DESCRIPTOR_INIT;
        m.memShape.numDim = 4;
        m.memShape.dimSize = d;
        m.memShape.shapeConfig = nullptr;
        m.dataType = QNN_DATATYPE_UINT_8;
        m.memType = QNN_MEM_TYPE_DMA_BUF;
        m.dmaBufInfo.fd = fd;
        m.dmaBufInfo.data = nullptr;
        return api.memRegister(context, &m, 1, out);
    };
    Qnn_MemHandle_t in_handle = nullptr;
    Qnn_MemHandle_t out_handle = nullptr;
    const uint64_t reg_in = register_fd(in_handle_h->data[0], kWidth, kHeight, kChannels, &in_handle);
    const uint64_t reg_out = register_fd(out_handle_h->data[0], kWidth, kHeight, kOutChannels, &out_handle);
    std::printf("memRegister in rc=0x%llx out rc=0x%llx\n", static_cast<unsigned long long>(reg_in),
                static_cast<unsigned long long>(reg_out));
    if (reg_in != 0 || reg_out != 0) return 14;

    Qnn_Tensor_t input_mem = input_raw;
    input_mem.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
    input_mem.v1.memHandle = in_handle;
    Qnn_Tensor_t out_mem = out_raw;
    out_mem.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
    out_mem.v1.memHandle = out_handle;

    Qnn_Tensor_t in_raw_arr[1] = {input_raw};
    Qnn_Tensor_t out_raw_arr[1] = {out_raw};
    Qnn_Tensor_t in_mem_arr[1] = {input_mem};
    Qnn_Tensor_t out_mem_arr[1] = {out_mem};
    const uint64_t warm_raw = api.graphExecute(graph, in_raw_arr, 1, out_raw_arr, 1, nullptr, nullptr);
    const uint64_t warm_mem = api.graphExecute(graph, in_mem_arr, 1, out_mem_arr, 1, nullptr, nullptr);
    std::printf("warm-up RAW rc=0x%llx MEM rc=0x%llx\n", static_cast<unsigned long long>(warm_raw),
                static_cast<unsigned long long>(warm_mem));
    if (warm_raw != 0 || warm_mem != 0) return 15;

    // 3. Alternate the two paths so thermal and clock drift hit both equally.
    double t_raw = 0, t_mem = 0, min_raw = 1e9, min_mem = 1e9;
    for (int i = 0; i < kIters; ++i) {
        double a = now_ms();
        api.graphExecute(graph, in_raw_arr, 1, out_raw_arr, 1, nullptr, nullptr);
        double d = now_ms() - a;
        t_raw += d;
        if (d < min_raw) min_raw = d;

        a = now_ms();
        api.graphExecute(graph, in_mem_arr, 1, out_mem_arr, 1, nullptr, nullptr);
        d = now_ms() - a;
        t_mem += d;
        if (d < min_mem) min_mem = d;
    }
    std::printf("RAW       avg=%.3f ms min=%.3f ms\n", t_raw / kIters, min_raw);
    std::printf("MEMHANDLE avg=%.3f ms min=%.3f ms\n", t_mem / kIters, min_mem);
    std::printf("VERDICT=%s\n", t_mem < t_raw * 0.9 ? "MEMHANDLE_FASTER" : "NO_MEASURABLE_DIFFERENCE");

    api.memDeRegister(&in_handle, 1);
    api.memDeRegister(&out_handle, 1);
    // buffers are released above
    AHardwareBuffer_release(out_buffer);
    api.contextFree(context, nullptr);
    api.deviceFree(device);
    api.backendFree(backend);
    return 0;
}

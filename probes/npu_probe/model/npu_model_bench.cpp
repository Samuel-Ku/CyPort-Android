// Minimal QNN model for the on-device HTP throughput probe (spec issue #4, decision D3).
//
// The SDK's converter path needs libc++.so.1 on the build host (not present, no root) and its model-lib generator is
// Windows-only in this release, so this model is written by hand against the same wrapper API the converter emits.
// It is one Conv2d + Relu, weights generated at compose time, which is enough to measure what the Hexagon does with a
// realistic tensor size.
//
// Shapes: input 1x64x64x16 (NHWC float32) -> conv 3x3, pad 1, stride 1, 32 filters -> 1x64x64x32 -> relu.
// The constants below scale the workload: the measured "big" variant used kInH=kInW=128, kInC=32, kOutC=64 (16x the
// FLOPs). Change them, rebuild, and regenerate the context binary; nothing else in the file depends on the size.
//
// Build (no SDK Python needed - the converter route wants libc++.so.1 on the host and a Windows object generator):
//   NDK/aarch64-linux-android34-clang++ -std=c++17 -O2 -shared -fPIC \
//     -I <QAIRT>/share/QNN/converter/jni -I <QAIRT>/include/QNN \
//     npu_model_bench.cpp QnnModel.cpp QnnModelPal.cpp(linux) QnnWrapperUtils.cpp \
//     -o libqnn_bench.so -ldl -llog -static-libstdc++
// On device:
//   qnn-context-binary-generator --model libqnn_bench.so --backend libQnnHtp.so --binary_file bench.bin --output_dir out
//   qnn-net-run --backend libQnnHtp.so --retrieve_context out/bench.bin.bin --input_list in_list.txt \
//               --num_inferences 500 --perf_profile high_performance

#include "QnnModel.hpp"
#include "QnnOpDef.h"

#define DO_GRAPH_NODE_VALIDATIONS 1

using namespace qnn_wrapper_api;

namespace {

constexpr uint32_t kInH = 64, kInW = 64, kInC = 16, kOutC = 32;
constexpr uint32_t kWeights = 3 * 3 * kInC * kOutC;

float g_weights[kWeights];
float g_bias[kOutC];
uint32_t g_conv_dilation[2] = {1, 1};
uint32_t g_conv_pad[4] = {1, 1, 1, 1};
uint32_t g_conv_stride[2] = {1, 1};
uint32_t g_dims_in[4] = {1, kInH, kInW, kInC};
uint32_t g_dims_w[4] = {3, 3, kInC, kOutC};
uint32_t g_dims_b[1] = {kOutC};
uint32_t g_dims_conv_out[4] = {1, kInH, kInW, kOutC};
uint32_t g_dims_out[4] = {1, kInH, kInW, kOutC};
uint32_t g_dims_2[1] = {2};
uint32_t g_dims_22[2] = {2, 2};

// Small deterministic values: the numbers do not matter, the dataflow does.
void fill_weights() {
    for (uint32_t i = 0; i < kWeights; ++i) {
        g_weights[i] = ((i % 17) - 8) * 0.001f;
    }
    for (uint32_t i = 0; i < kOutC; ++i) {
        g_bias[i] = (i % 5) * 0.01f;
    }
}

Qnn_Tensor_t tensor(const char* name, Qnn_TensorType_t type, Qnn_DataType_t dataType, uint32_t rank,
                    uint32_t* dims, void* data, uint32_t bytes) {
    Qnn_Tensor_t t = (Qnn_Tensor_t){
        .version = QNN_TENSOR_VERSION_1,
        .v1 = {.id = 0,
               .name = name,
               .type = type,
               .dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER,
               .dataType = dataType,
               .quantizeParams = {QNN_DEFINITION_UNDEFINED, QNN_QUANTIZATION_ENCODING_UNDEFINED,
                                  {.scaleOffsetEncoding = {.scale = 0.0f, .offset = 0}}},
               .rank = rank,
               .dimensions = dims,
               .memType = QNN_TENSORMEMTYPE_RAW,
               .clientBuf = {.data = (uint8_t*)data, .dataSize = bytes}}};
    return t;
}

Qnn_Param_t param_tensor(const char* name, Qnn_DataType_t dataType, uint32_t rank, uint32_t* dims, void* data,
                         uint32_t bytes) {
    return (Qnn_Param_t){.paramType = QNN_PARAMTYPE_TENSOR,
                         .name = name,
                         .tensorParam = tensor(name, QNN_TENSOR_TYPE_STATIC, dataType, rank, dims, data, bytes)};
}

}  // namespace

extern "C" {
QNN_API
ModelError_t QnnModel_composeGraphs(Qnn_BackendHandle_t backendHandle, QNN_INTERFACE_VER_TYPE interface,
                                    Qnn_ContextHandle_t contextHandle, const GraphConfigInfo_t** graphsConfigInfo,
                                    const uint32_t numGraphsConfigInfo, GraphInfoPtr_t** graphsInfo,
                                    uint32_t* numGraphsInfo, bool debug, QnnLog_Callback_t logCallback,
                                    QnnLog_Level_t maxLogLevel) {
    ModelError_t err = MODEL_NO_ERROR;
    fill_weights();

    QnnModel bench;
    const QnnGraph_Config_t** graphConfigs = nullptr;
    VALIDATE(getQnnGraphConfigFromInfo("benchConv", graphsConfigInfo, numGraphsConfigInfo, graphConfigs), err);
    VALIDATE(bench.initialize(backendHandle, interface, contextHandle, "benchConv", debug, DO_GRAPH_NODE_VALIDATIONS,
                              graphConfigs),
             err);

    VALIDATE(bench.addTensor("input_0",
                             tensor("input_0", QNN_TENSOR_TYPE_APP_WRITE, QNN_DATATYPE_FLOAT_32, 4, g_dims_in,
                                    nullptr, 0)),
             err);
    VALIDATE(bench.addTensor("conv_w",
                             tensor("conv_w", QNN_TENSOR_TYPE_STATIC, QNN_DATATYPE_FLOAT_32, 4, g_dims_w, g_weights,
                                    sizeof(g_weights))),
             err);
    VALIDATE(bench.addTensor("conv_b",
                             tensor("conv_b", QNN_TENSOR_TYPE_STATIC, QNN_DATATYPE_FLOAT_32, 1, g_dims_b, g_bias,
                                    sizeof(g_bias))),
             err);

    Qnn_Param_t conv_params[] = {
        param_tensor("dilation", QNN_DATATYPE_UINT_32, 1, g_dims_2, g_conv_dilation, sizeof(g_conv_dilation)),
        param_tensor("pad_amount", QNN_DATATYPE_UINT_32, 2, g_dims_22, g_conv_pad, sizeof(g_conv_pad)),
        param_tensor("stride", QNN_DATATYPE_UINT_32, 1, g_dims_2, g_conv_stride, sizeof(g_conv_stride)),
        {.paramType = QNN_PARAMTYPE_SCALAR, .name = "group", .scalarParam = {.dataType = QNN_DATATYPE_UINT_32,
                                                                            .uint32Value = 1}}};

    const char* conv_inputs[] = {"input_0", "conv_w", "conv_b"};
    Qnn_Tensor_t conv_out[] = {tensor("conv_out", QNN_TENSOR_TYPE_NATIVE, QNN_DATATYPE_FLOAT_32, 4,
                                      g_dims_conv_out, nullptr, 0)};
    VALIDATE(bench.addNode(QNN_OPCONFIG_VERSION_1, "conv1", "qti.aisw", "Conv2d", conv_params, 4, conv_inputs, 3,
                           conv_out, 1),
             err);

    const char* relu_inputs[] = {"conv_out"};
    Qnn_Tensor_t relu_out[] = {tensor("output_0", QNN_TENSOR_TYPE_APP_READ, QNN_DATATYPE_FLOAT_32, 4, g_dims_out,
                                      nullptr, 0)};
    VALIDATE(bench.addNode(QNN_OPCONFIG_VERSION_1, "relu1", "qti.aisw", "Relu", nullptr, 0, relu_inputs, 1, relu_out,
                           1),
             err);

    QnnModel* models[] = {&bench};
    VALIDATE(getGraphInfoFromModels(*models, 1, graphsInfo), err);
    *numGraphsInfo = 1;
    return err;
}

QNN_API
ModelError_t QnnModel_freeGraphsInfo(GraphInfoPtr_t** graphs, uint32_t numGraphsInfo) {
    return qnn_wrapper_api::freeGraphsInfo(graphs, numGraphsInfo);
}
}

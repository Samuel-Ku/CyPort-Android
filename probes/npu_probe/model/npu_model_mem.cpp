// Quantized QNN model for the on-device HTP throughput probe (spec issue #4, decision D3).
//
// Same skeleton as npu_model_bench.cpp, but every tensor is uint8 (per-tensor scale/offset) - the mode the Hexagon is
// actually built for. The float variant showed HTP roughly tying the GPU; this one answers whether quantization is
// where the NPU pulls ahead, at a size close to what an upscale pass would move.
//
// Memory-bridge model: the input tensor is shaped exactly like an RGBA8888 AHardwareBuffer of 512x512, so the buffer
// can be bound to the graph as a mem handle with no packing step. This is the shape an NPU upscaler would consume.
// Shapes: input 1x512x512x4 uint8 -> conv 3x3, pad 1, stride 1, 8 filters -> 1x512x512x8 uint8 -> relu.
// FLOPs/inference: 2 * 512 * 512 * 4 * 8 * 9 = 151 M.

#include "QnnModel.hpp"
#include "QnnOpDef.h"

#define DO_GRAPH_NODE_VALIDATIONS 1

using namespace qnn_wrapper_api;

namespace {

constexpr uint32_t kInH = 512, kInW = 512, kInC = 4, kOutC = 8;
constexpr uint32_t kWeights = 3 * 3 * kInC * kOutC;

// Per-tensor encodings. Activations live in [0, 1], weights are centred on -1..1 (offset 128), so the bias encoding is
// the product of the two scales.
constexpr float kActScale = 1.0f / 255.0f;
constexpr int32_t kActOffset = 0;
constexpr float kWeightScale = 2.0f / 255.0f;
constexpr int32_t kWeightOffset = 128;
constexpr float kBiasScale = kActScale * kWeightScale;
constexpr int32_t kBiasOffset = 0;

uint8_t g_weights[kWeights];
int32_t g_bias[kOutC];
uint32_t g_conv_dilation[2] = {1, 1};
uint32_t g_conv_pad[4] = {0, 0, 0, 0};
// Stride equal to the input size: a 3x3 kernel over 512x512 with stride 512 produces exactly one output pixel, so the
// execute cost is the input handoff rather than the output copy.
uint32_t g_conv_stride[2] = {512, 512};
uint32_t g_dims_in[4] = {1, kInH, kInW, kInC};
uint32_t g_dims_w[4] = {3, 3, kInC, kOutC};
uint32_t g_dims_b[1] = {kOutC};
uint32_t g_dims_conv_out[4] = {1, 1, 1, kOutC};
uint32_t g_dims_out[4] = {1, 1, 1, kOutC};
uint32_t g_dims_2[1] = {2};
uint32_t g_dims_22[2] = {2, 2};

void fill_values() {
    for (uint32_t i = 0; i < kWeights; ++i) {
        g_weights[i] = static_cast<uint8_t>((i * 37 + 11) % 256);
    }
    for (uint32_t i = 0; i < kOutC; ++i) {
        g_bias[i] = static_cast<int32_t>((i % 7) - 3);
    }
}

Qnn_QuantizeParams_t quant(float scale, int32_t offset) {
    return (Qnn_QuantizeParams_t){QNN_DEFINITION_DEFINED,
                                  QNN_QUANTIZATION_ENCODING_SCALE_OFFSET,
                                  {.scaleOffsetEncoding = {.scale = scale, .offset = offset}}};
}

Qnn_Tensor_t tensor(const char* name, Qnn_TensorType_t type, Qnn_DataType_t dataType, uint32_t rank, uint32_t* dims,
                    void* data, uint32_t bytes, Qnn_QuantizeParams_t q) {
    return (Qnn_Tensor_t){
        .version = QNN_TENSOR_VERSION_1,
        .v1 = {.id = 0,
               .name = name,
               .type = type,
               .dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER,
               .dataType = dataType,
               .quantizeParams = q,
               .rank = rank,
               .dimensions = dims,
               .memType = QNN_TENSORMEMTYPE_RAW,
               .clientBuf = {.data = (uint8_t*)data, .dataSize = bytes}}};
}

Qnn_Param_t param_tensor(const char* name, uint32_t rank, uint32_t* dims, void* data, uint32_t bytes) {
    return (Qnn_Param_t){.paramType = QNN_PARAMTYPE_TENSOR,
                         .name = name,
                         .tensorParam = tensor(name, QNN_TENSOR_TYPE_STATIC, QNN_DATATYPE_UINT_32, rank, dims, data,
                                               bytes, quant(0.0f, 0))};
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
    fill_values();

    QnnModel bench;
    const QnnGraph_Config_t** graphConfigs = nullptr;
    VALIDATE(getQnnGraphConfigFromInfo("benchMem", graphsConfigInfo, numGraphsConfigInfo, graphConfigs), err);
    VALIDATE(bench.initialize(backendHandle, interface, contextHandle, "benchMem", debug, DO_GRAPH_NODE_VALIDATIONS,
                              graphConfigs),
             err);

    VALIDATE(bench.addTensor("input_0",
                             tensor("input_0", QNN_TENSOR_TYPE_APP_WRITE, QNN_DATATYPE_UFIXED_POINT_8, 4, g_dims_in,
                                    nullptr, 0, quant(kActScale, kActOffset))),
             err);
    VALIDATE(bench.addTensor("conv_w",
                             tensor("conv_w", QNN_TENSOR_TYPE_STATIC, QNN_DATATYPE_UFIXED_POINT_8, 4, g_dims_w,
                                    g_weights, sizeof(g_weights), quant(kWeightScale, kWeightOffset))),
             err);
    VALIDATE(bench.addTensor("conv_b",
                             tensor("conv_b", QNN_TENSOR_TYPE_STATIC, QNN_DATATYPE_SFIXED_POINT_32, 1, g_dims_b,
                                    g_bias, sizeof(g_bias), quant(kBiasScale, kBiasOffset))),
             err);

    Qnn_Param_t conv_params[] = {
        param_tensor("dilation", 1, g_dims_2, g_conv_dilation, sizeof(g_conv_dilation)),
        param_tensor("pad_amount", 2, g_dims_22, g_conv_pad, sizeof(g_conv_pad)),
        param_tensor("stride", 1, g_dims_2, g_conv_stride, sizeof(g_conv_stride)),
        {.paramType = QNN_PARAMTYPE_SCALAR,
         .name = "group",
         .scalarParam = {.dataType = QNN_DATATYPE_UINT_32, .uint32Value = 1}}};

    const char* conv_inputs[] = {"input_0", "conv_w", "conv_b"};
    Qnn_Tensor_t conv_out[] = {tensor("conv_out", QNN_TENSOR_TYPE_NATIVE, QNN_DATATYPE_UFIXED_POINT_8, 4,
                                      g_dims_conv_out, nullptr, 0, quant(kActScale, kActOffset))};
    VALIDATE(bench.addNode(QNN_OPCONFIG_VERSION_1, "conv1", "qti.aisw", "Conv2d", conv_params, 4, conv_inputs, 3,
                           conv_out, 1),
             err);

    const char* relu_inputs[] = {"conv_out"};
    Qnn_Tensor_t relu_out[] = {tensor("output_0", QNN_TENSOR_TYPE_APP_READ, QNN_DATATYPE_UFIXED_POINT_8, 4,
                                      g_dims_out, nullptr, 0, quant(kActScale, kActOffset))};
    VALIDATE(bench.addNode(QNN_OPCONFIG_VERSION_1, "relu1", "qti.aisw", "Relu", nullptr, 0, relu_inputs, 1,
                           relu_out, 1),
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

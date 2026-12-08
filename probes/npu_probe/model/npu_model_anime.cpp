// Parametric compact CNN upscaler for the HTP latency budget (spec issue #4, decision D3/D4).
//
// Shape of an Anime4K-class spatial upscaler: 3x3 convolutions with a leaky-ReLU between them, then a final convolution
// to 4*block^2 channels and a DepthToSpace pack into RGBA. Weights are generated (the question here is latency, not
// quality); the topology is what determines the cost.
//
// Build with -DKIN_W/-DKIN_H/-DKLAYERS/-DKCH:
//   input  1 x KIN_H x KIN_W x 4   uint8
//   conv1  3x3 4 -> C              + prelu
//   conv2..N 3x3 C -> C            + prelu
//   convN+1 3x3 C -> 16            (4 channels x 2x2 for a x2 upscale)
//   depth_to_space block 2         -> 1 x (2*KIN_H) x (2*KIN_W) x 4

#include "QnnModel.hpp"
#include "QnnOpDef.h"

#include <algorithm>
#include <string>
#include <vector>

#define DO_GRAPH_NODE_VALIDATIONS 1

#ifndef KIN_W
#define KIN_W 960
#endif
#ifndef KIN_H
#define KIN_H 540
#endif
#ifndef KLAYERS
#define KLAYERS 2
#endif
#ifndef KCH
#define KCH 8
#endif

using namespace qnn_wrapper_api;

namespace {

constexpr uint32_t kInW = KIN_W, kInH = KIN_H, kLayers = KLAYERS, kCh = KCH;
constexpr uint32_t kOutCh = 16;  // 4 channels x 2x2 for the x2 upsample

constexpr float kActScale = 1.0f / 255.0f;
constexpr float kWeightScale = 2.0f / 255.0f;
constexpr int32_t kWeightOffset = 128;

std::vector<uint8_t> g_w1, g_wc, g_wlast;
std::vector<int32_t> g_b1, g_bc, g_blast;
std::vector<uint8_t> g_act_c, g_act_last;  // uint8 activations between layers
std::vector<int32_t> g_slope;              // prelu slopes, int32 (quantized)

void fill(std::vector<uint8_t>& w, size_t n, uint32_t seed) {
    w.resize(n);
#ifdef ZERO_RESIDUAL
    // Stub build (--npu-sdk without trained weights): every weight zero, so the graph output is the bias of the last
    // convolution, i.e. the quantized zero residual. The composite then shows the untouched base frame while the NPU
    // still executes the graph every frame - the path is verified without training.
    (void)seed;
    std::fill(w.begin(), w.end(), 0);
#else
    for (size_t i = 0; i < n; ++i) w[i] = static_cast<uint8_t>((i * 37 + seed * 11) % 256);
#endif
}
void fill_i32(std::vector<int32_t>& w, size_t n, int32_t base) {
    w.resize(n);
#ifdef ZERO_RESIDUAL
    // Bias 0 in the zero-point-128 domain: the dequantized output is exactly the zero residual.
    (void)base;
    std::fill(w.begin(), w.end(), 0);
#else
    for (size_t i = 0; i < n; ++i) w[i] = (static_cast<int32_t>(i % 5) - 2) + base;
#endif
}

Qnn_QuantizeParams_t quant(float scale, int32_t offset) {
    return (Qnn_QuantizeParams_t){QNN_DEFINITION_DEFINED,
                                  QNN_QUANTIZATION_ENCODING_SCALE_OFFSET,
                                  {.scaleOffsetEncoding = {.scale = scale, .offset = offset}}};
}

Qnn_Tensor_t tensor(const char* name, Qnn_TensorType_t type, Qnn_DataType_t dt, uint32_t rank, uint32_t* dims,
                    void* data, uint32_t bytes, Qnn_QuantizeParams_t q) {
    return (Qnn_Tensor_t){
        .version = QNN_TENSOR_VERSION_1,
        .v1 = {.id = 0,
               .name = name,
               .type = type,
               .dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER,
               .dataType = dt,
               .quantizeParams = q,
               .rank = rank,
               .dimensions = dims,
               .memType = QNN_TENSORMEMTYPE_RAW,
               .clientBuf = {.data = (uint8_t*)data, .dataSize = bytes}}};
}

Qnn_Param_t p_u32(const char* name, uint32_t rank, uint32_t* dims, void* data, uint32_t bytes) {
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

    // Weight layout is {out, in, kh, kw} (QNN Conv2d default for NHWC).
    fill(g_w1, 3 * 3 * 4 * kCh, 1);
    fill_i32(g_b1, kCh, 0);
    fill(g_wc, 3 * 3 * kCh * kCh, 2);
    fill_i32(g_bc, kCh, 0);
    fill(g_wlast, 3 * 3 * kCh * kOutCh, 3);
    fill_i32(g_blast, kOutCh, 0);
    g_act_c.assign(static_cast<size_t>(kInW) * kInH * kCh, 0);
    g_act_last.assign(static_cast<size_t>(kInW) * kInH * kOutCh, 0);
    fill_i32(g_slope, kCh, 0);

    uint32_t dims_in[4] = {1, kInH, kInW, 4};
    uint32_t dims_hw_c[4] = {1, kInH, kInW, kCh};
    uint32_t dims_w1[4] = {3, 3, 4, kCh};
    uint32_t dims_wc[4] = {3, 3, kCh, kCh};
    uint32_t dims_wlast[4] = {3, 3, kCh, kOutCh};
    uint32_t dims_b[1] = {kCh};
    uint32_t dims_blast[1] = {kOutCh};
    uint32_t dims_slope[1] = {kCh};
    uint32_t dims_out16[4] = {1, kInH, kInW, kOutCh};
    uint32_t dims_final[4] = {1, kInH * 2, kInW * 2, 4};
    uint32_t dims_1[1] = {1};
    uint32_t dims_2[1] = {2};
    uint32_t dims_22[2] = {2, 2};
    uint32_t pad[4] = {1, 1, 1, 1};
    uint32_t stride[2] = {1, 1};
    uint32_t dil[2] = {1, 1};

    QnnModel m;
    VALIDATE(m.initialize(backendHandle, interface, contextHandle, "anime", debug, DO_GRAPH_NODE_VALIDATIONS, nullptr),
             err);

    VALIDATE(m.addTensor("input_0", tensor("input_0", QNN_TENSOR_TYPE_APP_WRITE, QNN_DATATYPE_UFIXED_POINT_8, 4,
                                           dims_in, nullptr, 0, quant(kActScale, 0))),
             err);

    auto add_conv = [&](const std::string& name, const std::string& in, const std::string& out,
                        std::vector<uint8_t>& w, std::vector<int32_t>& b, uint32_t* wdims, uint32_t* bdims,
                        uint32_t out_ch, uint32_t* out_dims,
                        Qnn_TensorType_t out_type = QNN_TENSOR_TYPE_NATIVE) -> ModelError_t {
        const std::string wn = name + "_w", bn = name + "_b";
        VALIDATE(m.addTensor(wn.c_str(), tensor(wn.c_str(), QNN_TENSOR_TYPE_STATIC, QNN_DATATYPE_UFIXED_POINT_8, 4,
                                                wdims, w.data(), static_cast<uint32_t>(w.size()),
                                                quant(kWeightScale, kWeightOffset))),
                 err);
        VALIDATE(m.addTensor(bn.c_str(), tensor(bn.c_str(), QNN_TENSOR_TYPE_STATIC, QNN_DATATYPE_SFIXED_POINT_32, 1,
                                                bdims, b.data(), static_cast<uint32_t>(b.size() * 4),
                                                quant(kActScale * kWeightScale, 0))),
                 err);
        // Tensor names must be unique inside one graph, so they are prefixed with the node name while the *param*
        // names stay what the Conv2d op expects.
        const std::string stride_t = name + "_stride";
        const std::string pad_t = name + "_pad";
        const std::string dil_t = name + "_dil";
        Qnn_Param_t params[] = {
            p_u32(stride_t.c_str(), 1, dims_2, stride, sizeof(stride)),
            p_u32(pad_t.c_str(), 2, dims_22, pad, sizeof(pad)),
            p_u32(dil_t.c_str(), 1, dims_2, dil, sizeof(dil)),
            {.paramType = QNN_PARAMTYPE_SCALAR,
             .name = "group",
             .scalarParam = {.dataType = QNN_DATATYPE_UINT_32, .uint32Value = 1}}};
        params[0].name = "stride";
        params[1].name = "pad_amount";
        params[2].name = "dilation";
        const char* ins[] = {in.c_str(), wn.c_str(), bn.c_str()};
        Qnn_Tensor_t outs[] = {tensor(out.c_str(), out_type, QNN_DATATYPE_UFIXED_POINT_8, 4, out_dims, nullptr, 0,
                                      quant(kActScale, 0))};
        (void)out_ch;
        return m.addNode(QNN_OPCONFIG_VERSION_1, name.c_str(), "qti.aisw", "Conv2d", params, 4, ins, 3, outs, 1);
    };

    std::string prev = "input_0";
    for (uint32_t l = 0; l < kLayers; ++l) {
        const std::string conv = "conv" + std::to_string(l);
        const std::string act = "act" + std::to_string(l);
        std::vector<uint8_t>& w = (l == 0) ? g_w1 : g_wc;
        std::vector<int32_t>& b = (l == 0) ? g_b1 : g_bc;
        uint32_t* wd = (l == 0) ? dims_w1 : dims_wc;
        VALIDATE(add_conv(conv, prev, act + "_raw", w, b, wd, dims_b, kCh, dims_hw_c), err);
        // Activation: ElementWiseNeuron/RELU for the measurement (same cost as LeakyReLU on the HTP).
        Qnn_Param_t relu_param = {.paramType = QNN_PARAMTYPE_SCALAR,
                                  .name = "operation",
                                  .scalarParam = {.dataType = QNN_DATATYPE_UINT_32,
                                                  .uint32Value = QNN_OP_ELEMENT_WISE_NEURON_OPERATION_RELU}};
        const std::string raw_name = "act" + std::to_string(l) + "_raw";
        const char* ai[] = {raw_name.c_str()};
        Qnn_Tensor_t ao[] = {tensor(act.c_str(), QNN_TENSOR_TYPE_NATIVE, QNN_DATATYPE_UFIXED_POINT_8, 4, dims_hw_c,
                                    nullptr, 0, quant(kActScale, 0))};
        VALIDATE(m.addNode(QNN_OPCONFIG_VERSION_1, act.c_str(), "qti.aisw", "ElementWiseNeuron", &relu_param, 1, ai,
                           1, ao, 1),
                 err);
        prev = act;
    }

    VALIDATE(add_conv("conv_last", prev, "output_0", g_wlast, g_blast, dims_wlast, dims_blast, kOutCh, dims_out16,
                      QNN_TENSOR_TYPE_APP_READ),
             err);
    // The final RGBA packing (depth-to-space) is done in the GPU composite shader: QNN's DepthToSpace op does not
    // validate on this backend, and the pack is a free interleave in a shader we already run. The NPU's job is the
    // 16-channel activation map (4 channels x 2x2 for the x2 upsample).

    QnnModel* models[] = {&m};
    VALIDATE(getGraphInfoFromModels(*models, 1, graphsInfo), err);
    *numGraphsInfo = 1;
    return err;
}

QNN_API
ModelError_t QnnModel_freeGraphsInfo(GraphInfoPtr_t** graphs, uint32_t numGraphsInfo) {
    return qnn_wrapper_api::freeGraphsInfo(graphs, numGraphsInfo);
}
}

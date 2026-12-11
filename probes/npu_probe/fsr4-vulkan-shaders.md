# FSR4 shaders ported to Vulkan GLSL

Three compute shaders from the reference pipeline (MIT) now exist in the port's shader tree, compiled and validated
with glslangValidator for Vulkan 1.1. They produce and consume the exact tensor layouts our quantized model declares.

| file | derives from | what it does | SPIR-V |
|---|---|---|---|
| `runtime/graphics/metal/shaders/fsr4_features.comp` | `daemon/shaders/features_fused.comp` | builds the model input: motion-compensated history gather, mu-law decode of the raw LR frame, chroma distance, then the model's pass-0 conv + int8 quantization -> `input_i8` NHWC int8 | 41.5 KB |
| `runtime/graphics/metal/shaders/fsr4_post.comp` | `daemon/shaders/post_real.comp` | decodes the model's int8 output (4 scalars + 4 recurrent channels), Gaussian-upsamples the LR frame, blends with the rectified history, writes history/final/RGBA8/recurrent | 15.0 KB |
| `runtime/graphics/metal/shaders/fsr4_rcas.comp` | `daemon/shaders/rcas.comp` | FSR RCAS sharpening in mu-law, converts at the end | 12.3 KB |

Porting rules applied (mechanical, to keep the math character-identical):
- `#version 310 es` -> 450, ES `precision` statements dropped; `mediump` on the expressions that carried it stays
  (maps to RelaxedPrecision, same fp16 math on this Adreno).
- Loose uniforms -> one `layout(push_constant) uniform Push` block per shader.
- `std430` SSBO bindings keep the reference's slot numbers, so the descriptor-set layout can mirror their pipeline.
- `sampler2D` stays a combined image sampler (binding 7 in the feature pass), the recurrent storage image is rgba8
  (the SDK resource is R8G8B8A8_UNORM; the post pass already quantizes the sigmoid to 8-bit steps).

Two facts the integration has to respect:
1. The feature pass needs the model's **pass-0 weights** (256 fp16 pairs + 8 bias words, the reference's weight-order
   contract is documented at the top of the file) and the LR frame as **R11G11B10F**; our port has the game's colour
   and the MetalFX motion vectors, so the adapter layer has to convert both.
2. The model we built is the **1080p arm** (540x960 int8 -> 1080x1920 int8). Using it means the port targets 1080p
   output; a 720p output needs the reshaped 360p arm (reference step 6) - a separate model build, same pipeline.

Not done yet: the Vulkan-side driver code (buffers, descriptor sets, dispatch, AHB import) and the integration into
the port's MetalFX seam. The shaders are the math; that code is the plumbing.

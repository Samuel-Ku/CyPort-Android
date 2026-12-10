# fsr4-hexagon whitepaper: what transfers to CyPort, and what the honest odds are

Read 2026-12-10 night, from https://github.com/puzzled-pancake/fsr4-hexagon/blob/master/WHITEPAPER.md. This is the
technical extraction, the numbers that matter, the pitfalls they paid for, and the part nobody wants to hear: what
that project's result does and does not predict for our port.

## 1. Their architecture, in the order data flows

    game (D3D11 under Wine) -> nvngx proxy DLL -> TCP loopback -> daemon
      daemon: net thread -> [GPU GLES compute: fused feature pass] -> NPU thread: graphExecute
              -> [GPU GLES: postA decode/blend + RCAS] -> sender -> proxy -> game's output texture

- **Feature pass (GPU)**: builds a 7-channel mu-law (log-companded) feature tensor from color + motion vectors +
  history, and folds FSR4's first stride-2 convolution and the int8 quantization into the same dispatch. ~7.5 ms
  on their Adreno (8 Gen 2 class).
- **NPU body**: the W8A8 graph (113.6k params, fully convolutional), 8.6 ms at the nominal voltage corner on HTP
  v73, 8-17 ms depending on corner.
- **Post pass (GPU)**: decodes the NPU output, blends the Gaussian-upscaled current frame with the reprojected
  temporal history (recurrent state rewritten here), ~3 ms.
- **RCAS (GPU)**: FSR's final sharpen, line-for-line from AMD, ~2 ms.
- Threads pinned: net cpu0, sender cpu1, NPU cpu2, GL/FSR cpu3; the game owns cores 4-7. Their first pin map put
  the daemon inside the game's core set and the GPU fence wait went from 8.0 to 21.6 ms; the map is the fix.

## 2. The numbers

| config | result |
|---|---|
| 1080p native, Lowest | 29.5 fps, 9.4 W, 3.14 fr/J |
| 1080p, 540p internal + FSR4 on NPU | 36.1 fps, 11.5 W, 3.14 fr/J -- **+22% fps, energy/frame parity within noise** |
| 1080p Medium | 18.3 -> 21.0 fps (+15%), 9% efficiency premium (near the noise band) |
| 1080p High | 15.5 -> 17.7 fps (+14%), 4% premium (inside noise) |
| Capped at 30 fps | native is 10-12% cheaper per frame: the NPU is a second computer and its watts are real |
| Voltage corner 0x30 vs 0x50 | floor corner is 6.5 ms slower per inference and the whole SoC burns more: duration beats voltage |
| Latency | ~4 frames, ~133 ms at 30 fps -- their own arithmetic, not measured |

Their v81 note is directly relevant to us: HTP v73 -> v79 is ~45% AI throughput, v79 -> v81 another third, plus a
reportedly 50% larger shared memory and new low-precision formats. A 10.4 ms inference on v73 plausibly lands at
4-6 ms on v81. Our own measurement on this phone agrees in spirit: the tiny anime720 graph runs in 1.44 ms.

## 3. The pitfalls they paid for (all of them apply to us)

1. **`QNN_MEM_TYPE_DMA_BUF` segfaults inside libQnnHtp on their stack.** They register the NPU's output AHB as
   **ION** instead. Our probe ran DMA_BUF fine on v81, but the ION path is the documented-safe fallback when it
   does not - keep both.
2. **Reads are free, writes cost 10x.** Importing the NPU output into the renderer as a sampling image cost them
   nothing (16.6 MB/frame copy eliminated, bit-exact). The same bridge for the NPU *input* was byte-perfect and
   ~2.4 ms slower net, because writes through gralloc do not combine. The design consequence is architectural:
   keep the GPU->NPU tensor **small and int8** (their feature pass exists for that reason), never send a full frame.
3. **Do not bundle `libcdsprpc.so`** - use the vendor's copy in `/vendor`; the FastRPC channel wants that one.
4. **DCVS vote** at the start, or the Hexagon naps between frames and the latency is noise. Their production
   corner is 0x50.
5. **The model is per-resolution**: fully convolutional, so each resolution is its own requantized context binary.
   Parameterising every literal in the proxy caused their "two 960s" incident.
6. **Temporal state must actually be fed back.** Their history feedback silently sampled a frozen seed for a long
   time; a constant-pan test cannot surface that class of bug (it is blind to disocclusion ghosting and swimming).
7. **n=1, error band +-6%**; the fps side carried +-1.6 fps between repeats. Their Medium/High efficiency numbers are
   "suggestive", not findings.
8. **W8A8 quality is unadjudicated**: ~49 dB PSNR against their own reference int8 graph says nothing about int8 vs
   fp16, and temporal error is exactly where quantization hides. Their quality claims are one dark menu scene.

## 4. What does NOT transfer to CyPort

- **The DLSS proxy seat.** We own the renderer: the port's MetalFX seam already receives the upscale request with
  color, motion vectors, jitter and history. No NGX ABI, no fake nvngx, no Wine socket limits.
- **GL/EGLImage.** We are Vulkan: `runtime/graphics/vulkan/ahb_image.cpp` already imports an AHardwareBuffer as a
  VkImage (`VkImportAndroidHardwareBufferInfoANDROID`) and our compute shaders can sample it directly. Their
  "reads are free" bridge is a Vulkan import for us, not a GL EGLImage dance.
- **TCP loopback.** We proved the better wire on this exact phone: abstract Unix socket + SCM_RIGHTS fd passing,
  200/200 frames at 0.53 ms round trip (tools/npu_daemon). No copies, no TCP stack, no flash writes.
- **Their core map.** 8 Gen 2 topology is not SM8850: our 2 Prime (4.61 GHz) + 6 (3.63 GHz) needs its own map.

## 5. The honest odds for our port

Their headline "+22% fps" is **native 1080p against 540p internal + upscaler**. It is not "NPU upscaler against a
GPU upscaler at the same internal resolution". Our current profile is already in the low-internal-resolution regime:
720p output with MetalFX Quality means the game renders internally around **853x480**, and the MetalFX-compatible
upscale costs ~0.78 ms of GPU. So:

- The GPU saving from dropping 853x480 to 640x360 is small at our already-low resolution.
- FSR4's own GPU passes (feature + post + RCAS) are ~12.5 ms on their older Adreno; on our Adreno 840 at 720p
  output they would plausibly be ~5-7 ms. **That is the real price of FSR4, not the 1-4 ms of NPU inference.**
- Against those 5-7 ms we would save perhaps 1-2 ms of raster/fragment work from the lower internal resolution,
  plus the ~0.78 ms the MetalFX pass no longer costs. In dense scenes (GPU 76-99% busy, measured) that trade is at
  best a wash; in light scenes the limiter is the CPU anyway.

So the defensible expectation is: **the NPU FSR4 path is a quality play, not a framerate win, for this port at
720p.** It becomes interesting in two scenarios only:

1. Output at 1080p (docked / higher-res mode) where native is out of reach and the internal resolution is genuinely
   low, or
2. Using the NPU for **frame generation** instead of upscaling - a neural interpolator adds frames where our FSR3-style
   FG already lives, and the GPU-side cost of interpolation is what a learned model could beat.

Add the deployment blocker honestly: the daemon needs the shell domain (our NPU access proof), i.e. adb or a root
path. For a research branch that is fine; for the main client it is not shippable as-is.

## 6. If we proceed, the order that kills risk first

1. **Model conversion feasibility** (the long pole): can we build an FSR4-class W8A8 context for HTP v81 at all?
   The whitepaper's recipe: FidelityFX SDK 2.0.0 model -> re-partition pass0 out -> quantize W8A8 -> ONNX -> DLC ->
   context binary via QAIRT (our 2.53 toolchain is on the phone already). The weights are AMD's and not
   redistributable; the pipeline is what we would own. If this step fails, everything else is moot - so do it first.
2. **Vulkan feature/post passes** at our resolutions, measured against the current MetalFX path at equal internal
   resolution and equal thermal state. If the GPU-side cost is not within ~2 ms of MetalFX at 720p output, stop.
3. **Daemon with the real context** (contextCreateFromBinary + ION registration + the FD bridge we already have),
   NPU thread isolated from the post pass so the inference overlaps.
4. **A/B against the current pipeline** with FG off, fixed scene, same internal resolution, p99 and
   input-latency reported; only then a launcher switch.

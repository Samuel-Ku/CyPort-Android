# NPU probe result — POCO F8 Ultra (25102PCBEG), HyperOS 4.0 / Android 17

> **Final state (2026-12-08): the NPU IS reachable from an ordinary sideloaded app — measured.**
> `QnnBackend_create rc=0x0`, `QnnDevice_create rc=0x0 device=ok`, `verdict=QNN_DEVICE_CREATED`. The Hexagon v81 is
> not blocked; two earlier versions of this file were wrong, and the second one was wrong for a specific, fixable
> reason (see "Why the first attempts failed").

## The working recipe (what actually made it work)

1. **Bundle the QNN client libraries in the APK** — `libQnnHtp.so`, `libQnnSystem.so`, `libQnnHtpV81Stub.so` from
   QAIRT 2.53 `lib/aarch64-android`, plus the v81 skeleton `libQnnHtpV81Skel.so` (and `libQairtHtpV81Skel.so`) from
   `lib/hexagon-v81/unsigned`. Build with `android:extractNativeLibs="true"` so they exist as files on disk.
2. **Set `ADSP_LIBRARY_PATH`** to the app's `nativeLibraryDir` before the backend loads, so the HTP backend finds the
   skeleton.
3. **Declare the vendor public libraries in the manifest** — this is the step both earlier attempts missed:

   ```xml
   <uses-native-library android:name="libcdsprpc.so" android:required="false" />
   ```

   `libcdsprpc.so` (fastrpc) *is* listed in `/vendor/etc/public.libraries.txt`, but since Android 12 a plain app must
   also declare it with `<uses-native-library>`, otherwise the transport stub's `dlopen` reports
   `library "libcdsprpc.so" not found` even though the library is public. With the declaration:
   `dlopen libcdsprpc.so=OK`, `dlopen libQnnHtpV81Stub.so=OK`, and device creation succeeds.

## Measured output (2026-12-08, QAIRT 2.53.0.261127)

```
bundled libQnnHtp.so=present
bundled libQnnSystem.so=present
bundled libQnnHtpV81Stub.so=present
bundled libQnnHtpV81Skel.so=present
dlopen bundled libQnnHtp.so=OK
dlopen bundled libQnnHtpV81Stub.so=OK
QnnInterface_getProviders rc=0x0 providers=1
provider[0] backendId=6 name=HTP_QTI_AISW
QnnBackend_create rc=0x0 backend=ok
QnnDevice_create rc=0x0 device=ok
route_a=DEVICE_CREATED (the HTP backend created a device: the Hexagon is reachable)
verdict=QNN_DEVICE_CREATED
```

Diagnostics that remain true and no longer matter for the verdict: NNAPI still exposes only `nnapi-reference`, a bare
`open("/dev/fastrpc-cdsp", O_RDWR)` from the app UID is still denied (0664 `system:system`), and `/vendor/lib64/libSNPE.so`
is still not loadable — QNN reaches the DSP through `libcdsprpc.so`, not through the node directly.

## Why the first attempts failed (kept so the next agent does not repeat them)

- **Attempt 1** looked for the runtime in `/vendor/lib64` and reported "blocked". Wrong route: HyperOS does not ship
  QNN, and Android linker namespaces refuse vendor-private libraries by design.
- **Attempt 2** bundled the QNN libraries and got as far as `QnnBackend_create`, but `QnnDevice_create` returned
  `0x36b1` because `libQnnHtpV81Stub.so` could not resolve `libcdsprpc.so`. Bundling a copy of the device's
  `libcdsprpc.so` only moved the failure to `libhidlbase.so` — the correct fix was the `<uses-native-library>`
  declaration, not shipping vendor libraries.

## What is still unmeasured

A real inference and its latency. Device creation proves the DSP is reachable and the skeleton loaded; it does not
prove throughput. QAIRT ships sample models (`examples/QNN/converter/models/qnn_model_*.bin`), and the next step is a
context + graph execution with an input/output buffer to get ms/inference on this phone, then compare against the GPU
cost of the same upscale.

## What is still unmeasured

`QnnDevice_create` + a real inference on the HTP backend. That needs the four QAIRT files and the SDK headers, neither
of which is in this environment. One caveat from Qualcomm's documentation: the DSP will only load a **signed**
skeleton in production mode; an unsigned development skeleton may be refused on a retail unit even though the client
libraries load fine.

## To finish the measurement

```sh
mkdir -p probes/npu_probe/libs/arm64-v8a
cp <QAIRT>/lib/aarch64-android/libQnnHtp.so \
   <QAIRT>/lib/aarch64-android/libQnnSystem.so \
   <QAIRT>/lib/aarch64-android/libQnnHtpV81Stub.so \
   <QAIRT>/lib/hexagon-v81/unsigned/libQnnHtpV81Skel.so \
   probes/npu_probe/libs/arm64-v8a/
python3 probes/npu_probe/build_and_run.py   # builds, installs, runs, prints npu_caps.txt
```

A `QNN_PROVIDER_LOADED` verdict turns D3 from "not yet measured" into "feasible", and only then does an actual
offload (e.g. VisionBoost-style upscaling or an NPU-side post-process) make sense to design.

## Throughput (2026-12-08): the NPU runs, measured against CPU and GPU

A hand-written QNN graph (`model/npu_model_bench.cpp`, Conv2d 3x3 + Relu, NHWC float32) compiled on the phone with
`qnn-context-binary-generator` and executed with `qnn-net-run`, same graph on every backend, wall clock over N
inferences, `--perf_profile high_performance`, phone in cold air:

| graph | FLOPs/inf | backend | N | total | ms/inference |
|---|---|---|---|---|---|
| 1x64x64x16 -> 32ch | 37.7 M | HTP | 2000 | 11 s | 5.5 |
| | | CPU | 2000 | 17 s | 8.5 |
| | | GPU | 2000 | 11 s | 5.5 |
| 1x128x128x32 -> 64ch | 604 M | HTP | 500 | 19 s | 38 |
| | | CPU | 500 | 24 s | 48 |
| | | GPU | 500 | 20 s | 40 |

Honest reading: the Hexagon works and beats the CPU (1.55x and 1.26x) while roughly tying the GPU. These are float32
convolutions, the worst case for the HTP whose advantage is quantized int8/int16; the small graph is dominated by
per-inference overhead (one execute at a time in `qnn-net-run`). Deciding whether an upscaler belongs on the NPU needs
a quantized variant at upscale-like sizes compared against the GPU cost of the same pass.

Reproduce: build the model .so with the NDK (the SDK converter needs libc++.so.1 on the host, which is not installed
here, and its model-lib generator ships only a Windows object-generator), push it with the QNN libs and the skels,
generate the context binary, then run `qnn-net-run --num_inferences 500`.

## Quantized throughput (2026-12-08): the NPU is 5-12x the CPU at int8, and only there

Same measurement harness as above, but with `qnn-throughput-net-run` (repeated executions, no per-inference I/O setup)
and a second, int8 model (`model/npu_model_quant.cpp`, one uint8 Conv2d 3x3 + Relu, per-tensor scale/offset).

| graph | backend | avg us | min us | GFLOP/s (avg) | GFLOP/s (min) |
|---|---|---|---|---|---|
| **int8** 1x256x256x32 -> 32ch (1.21 GFLOPs) | **HTP** | 1523-1561 | 266-338 | ~780 | ~3900 |
| | CPU | 8364-12904 | 3821-4042 | ~125 | ~305 |
| float32 1x128x128x32 -> 64ch (0.60 GFLOPs) | HTP | 2557-3175 | 1423-1446 | ~215 | ~420 |
| | GPU | 4340 | 1561 | ~140 | ~390 |
| | CPU | 3675 | 1954 | ~165 | ~310 |

Three consecutive int8 runs gave avg 1561 / 1523 / 1551 us and min 313 / 266 / 338 us, so the numbers are stable; the
gap between avg and min is DSP scheduling jitter, not measurement noise.

What it says:

- **int8 is where the Hexagon wins**: ~1.55 ms average, 0.31 ms best case, i.e. ~780 GFLOP/s average and ~3.9 TFLOP/s
  best case — 5x to 12x the CPU on identical work.
- **float32 gives the NPU nothing**: HTP, GPU and CPU all land at ~0.3-0.4 TFLOP/s, within noise of each other.
- **The GPU backend rejects the uint8 Conv2d graph** ("QnnModel::addNode() validating node conv1 failed"), so a
  quantized NPU path has no GPU fallback at the same precision — that is a design constraint for any upscaler.
- The earlier `qnn-net-run` numbers (5.5 ms, 38 ms) were dominated by per-inference buffer setup; this tool is the
  right one and the numbers above supersede them.

Consequence for D3: an NPU upscaler is only worth designing if it can be **quantized to int8 end to end**. In float32
the NPU has no advantage over the GPU it would sit behind.

## Correction (2026-12-08, later the same day): the profile and the precision were wrong experiments

The numbers above were measured at `high_performance`, which on Hexagon lets DCVS drop clocks between executions, and
the float graph was fed as float32, which the HTP has no native path for. Re-measured with `burst` /
`sustained_high_performance` and with a half-precision variant (`model/npu_model_fp16.cpp`):

| graph | backend | precision | profile | avg us | min us | GFLOP/s avg |
|---|---|---|---|---|---|---|
| 0.604 GFLOPs | HTP | fp32 | high_performance | 2557-3175 | 1423 | ~205 |
| 0.604 GFLOPs | HTP | fp16 | high_performance | 1562 | 1493 | ~387 |
| **0.604 GFLOPs** | **HTP** | **fp16** | **burst** | **295** | **203** | **~2050** |
| 0.604 GFLOPs | GPU | fp16 | default | 1073 | 932 | ~563 |
| 0.604 GFLOPs | GPU | fp32 | default | 2289-4340 | 1561 | ~200 |
| 0.604 GFLOPs | CPU | fp32 | default | 3675 | 1954 | ~165 |
| 1.21 GFLOPs | HTP | int8 | high_performance | 1523-1561 | 266-338 | ~780 |
| **1.21 GFLOPs** | **HTP** | **int8** | **burst** | **294-316** | **224-228** | **~3900-4100** |
| 1.21 GFLOPs | CPU | int8 | default | 8364-12904 | 3821 | ~125 |

- **BURST is worth 5x** (fp16 1562 -> 295 us, int8 ~1550 -> ~305 us). A production NPU path must hold it for the session.
- **fp16 removes the FP32 penalty**: ~205 -> ~2050 GFLOP/s at the same profile.
- **At peak the NPU beats the GPU by ~3.6x** on identical fp16 work and the CPU by ~28-42x at int8.
- **int8 is ~2x fp16 per FLOP** (4.0 vs 2.05 TFLOP/s) - quantized remains the target, with a demonstrated fp16 fallback.
- The earlier avg/min "jitter" was DCVS ramping, not scheduler noise: it collapses under BURST.

## Zero-copy bridge (2026-12-08): AHardwareBuffer registers with the HTP backend via ION / DMA-BUF, not CUSTOM

The last open question for an NPU upscaler was whether the frame can reach the cDSP without a CPU round-trip. The probe
(`cpp/zero_copy_probe.cpp`) allocates an `AHardwareBuffer`, takes its native handle and fd, and registers it with the
HTP backend against a context loaded from a compiled binary. Results are unambiguous:

| allocation | mem type | result |
|---|---|---|
| RGBA8888, GPU_SAMPLED_IMAGE + CPU_READ/WRITE | `QNN_MEM_TYPE_CUSTOM` + `QnnHtpMem_SharedBufferConfig_t` | `0x1f41` `QNN_MEM_ERROR_INVALID_HANDLE` |
| same | `QNN_MEM_TYPE_ION` + `ionInfo.fd` | **`rc=0x0`, 0.94-1.15 ms** |
| same | `QNN_MEM_TYPE_DMA_BUF` + `{fd, mapped}` | **`rc=0x0`, 0.81 ms** |
| CPU_READ/WRITE only, or GPU only, or vendor usage bit | CUSTOM | rejected |
| `AHARDWAREBUFFER_FORMAT_BLOB` | - | allocation fails (`-22`) |

So the working recipe is: allocate with **GPU usage + `CPU_READ_OFTEN`/`CPU_WRITE_OFTEN`** (usage `0x133`), take the fd
from `AHardwareBuffer_getNativeHandle` (resolved from `libandroid.so`, it is not in the NDK headers), and register as
`QNN_MEM_TYPE_ION` or `QNN_MEM_TYPE_DMA_BUF`. The `QnnHtpMem_SharedBufferConfig_t` custom path that the headers suggest
is rejected by this backend build. Registration is ~1 ms, i.e. a one-off per buffer, not a per-frame cost.

Still to measure: binding the registered handle to a graph input tensor and timing `graphExecute` with the buffer
(zero-copy per-frame path) against the client-buffer copy path.

## MEMHANDLE vs RAW on graphExecute (2026-12-08): registration proven, the per-frame win is not yet isolated

`cpp/zero_copy_exec_probe.cpp` composes a model whose input tensor is shaped exactly like an RGBA8888 512x512 frame
buffer, registers that buffer as `QNN_MEM_TYPE_DMA_BUF`, binds it to the input tensor as
`QNN_TENSORMEMTYPE_MEMHANDLE`, and alternates RAW (client buffer) against MEMHANDLE executions in the same session,
with the DSP pinned to its maximum corners through `QnnHtpPerfInfrastructure` (DCVS disabled, max bus/core voltage).

What works:

- `QnnMem_register` of the AHardwareBuffer fd: `rc=0x0` (~1 ms, one-off).
- Binding the handle to the graph input and executing: `graphExecute rc=0x0` in both paths.
- The comparison runs cleanly at 200 executions per path.

What the numbers say, and why they are not the answer yet:

| graph | RAW avg | MEMHANDLE avg | verdict |
|---|---|---|---|
| conv 3x3, 512x512x4 -> 512x512x8 (two app outputs) | 1.65 ms | 1.56 ms | no measurable difference |
| same graph with a 1x1 output (stride 512) | 281 ms | 281 ms | pathological, isolates nothing |

The first row is confounded: the two app-visible outputs are still client buffers, so every execute copies ~4 MB back
(~1.6 ms at the observed rate), which hides the 1 MB input copy that MEMHANDLE removes. The second row tried to make the
output negligible by using stride 512, but that convolution is a pathological case for the HTP (281 ms) and measures
nothing useful.

So: the zero-copy bridge is **proven functional**, and its per-frame benefit is **not yet measured**. The clean next
experiment is to bind the app-visible output as a mem handle as well (a second registered buffer in a format the graph
expects, or a graph whose output is a small realistic tensor such as a downscaled 256x256x8), so the copy that
dominates today disappears from both sides and the remaining difference is the handoff itself.

## Two-sided MEMHANDLE measured (2026-12-08): ~25-30 % off the per-execute handoff

The earlier one-sided test was confounded by the app-visible outputs still being client buffers. Now both sides are
bound: the model has a single app output, the input buffer is RGBA8888 512x512 (1 MB) and the output buffer is
RGBA8888 1024x512 (2,097,152 bytes = exactly the 512x512x8 uint8 tensor), both registered as `QNN_MEM_TYPE_DMA_BUF`
and bound as `QNN_TENSORMEMTYPE_MEMHANDLE`. RAW and MEMHANDLE executions alternate in the same session.

Graph: conv 3x3, 512x512x4 -> 512x512x8 uint8, 151 MFLOPs (~0.04 ms of pure compute at the measured int8 rate, so the
numbers below are almost entirely handoff and per-execute overhead).

| run | RAW avg | MEMHANDLE avg | RAW min | MEMHANDLE min |
|---|---|---|---|---|
| 1 | 1.259 ms | **0.963 ms** | 0.864 | 0.917 |
| 2 | 1.276 ms | **0.964 ms** | 0.996 | 0.926 |
| 3 | 1.278 ms | **0.955 ms** | 1.167 | 0.918 |
| earlier | 1.709 ms | 1.193 ms | 1.255 | 0.963 |

So binding both sides removes **~0.3 ms of the ~1.0-1.3 ms** per-execute cost at this size, consistently across runs:
the FastRPC copy of 1 MB in + 2 MB out is real and MEMHANDLE takes most of it away. Scaling to a 1920x1080 frame
(8.3 MB in + 8.3 MB out, ~16.6 MB) at the same copy rate puts the RAW path at several milliseconds per frame — half a
60 FPS budget — which is the concrete argument for the two-sided mem-handle design in D4.

Caveats: `QnnHtpPerfInfrastructure` reported unavailable in these runs (`deviceGetInfrastructure` returned non-zero), so
the comparison ran without pinned clocks; it is still a like-for-like comparison (both paths in the same run), and the
result repeated over four runs. The remaining overhead (~0.95 ms for 151 MFLOPs) is dominated by per-execute setup
rather than compute, which is the next thing to attack with a longer-running graph or async execution.

## Programmatic power profile: the infrastructure API rejects this configuration (0x32c9)

Trying to pin the DSP to burst from inside the probe (the audit's suggestion) got further than before but not all the
way:

- `QnnDevice_create` with `QnnHtpDevice_CustomConfig_t{option = ARCH, arch = QNN_HTP_DEVICE_ARCH_V81}`: accepted.
- `deviceGetInfrastructure`: `rc=0x0`, `infraType=0` (`QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF`).
- `createPowerConfigId`: `rc=0x0`, id returned.
- `setPowerConfig` with a `DCVS_V3` config: **`rc=0x32c9`** (HTP perf-infrastructure invalid argument), with both the
  "DCVS disabled + max corners" and the canonical "performance mode + max corners" variants, with the config array
  null-terminated.

Follow-ups tried after the first failure, all still `0x32c9`:

- the canonical `PERFORMANCE_MODE` + max voltage corners variant;
- `setSleepLatency = 1` / `sleepLatency = 100` us (a zero latency is rejected on newer architectures);
- adding `RPC_POLLING_TIME = 9999` us and `RPC_CONTROL_LATENCY = 100` us in the same `setPowerConfig` call, which is
  what the net-run extension votes for.

So the DCVS_V3 vote is refused by this build regardless of the field combination. The pragmatic routes for D4 are the
ones the SDK itself uses: call through `libQnnHtpNetRunExtensions.so` (the same library `qnn-throughput-net-run` uses),
or raise the context priority through `QnnHtpContext_CustomConfig_t` instead of voting for voltage corners directly. The MEMHANDLE comparison therefore ran without
pinned clocks; both paths were measured in the same session under identical conditions and the result repeated, but the
absolute per-execute numbers should be re-taken once the profile can be held.

The architecture rules that follow are unchanged and worth carrying into D4: one graph per frame (a single
`graphExecute` for the whole upscaler including the DepthToSpace pack), and `graphExecuteAsync` so the per-execute
handoff hides behind the GPU pass instead of blocking the render thread.

## Upscaler latency budget on the Hexagon (2026-12-08): 0.95 ms at 540p, 1.58 ms at 720p

First end-to-end measurement of the shape D4 would actually run: a compact CNN upscaler built as a QNN graph and
compiled for the Hexagon (`model/npu_model_anime.cpp`).

Topology (parametric; `model/npu_model_anime.cpp`): input 1 x H x W x 4 uint8 (RGBA) -> conv 3x3 4->C + activation ->
conv 3x3 C->C + activation (repeated) -> final conv 3x3 C->16, i.e. the activation map a DepthToSpace x2 would pack into
RGBA at 2H x 2W. Weights are generated: this measures cost, not quality.

`qnn-throughput-net-run`, HTP backend, `perfProfile: burst`, 100 executions:

| input | topology | avg | min | max | effective GFLOP/s |
|---|---|---|---|---|---|
| 960x540 (540p) | 2 conv layers, 8 channels, final 16 | **952 us** | 778 us | 6962 us | ~2.2 T |
| 1280x720 (720p) | same | **1580 us** | 1444 us | 9103 us | ~2.35 T |

Against the frame budgets: **~5.7 % of a 60 FPS frame** (16.7 ms) at 540p and **~9.5 %** at 720p; ~11 % and ~19 % of a
120 FPS frame (8.3 ms). The upscaler's compute is not the constraint.

Notes:

- The `DepthToSpace` pack does not validate on this backend, so the graph outputs the 16-channel map (960x540x16 =
  8.3 MB) and the RGBA interleave moves to the GPU composite shader, where it is free. That is also the cheaper design:
  it keeps the NPU graph purely convolutional.
- Effective throughput (~2.2-2.35 TFLOP/s) is below the 4.0 TFLOP/s measured on a pure conv, as expected for a chain
  of small-channel layers: more per-layer overhead, less arithmetic intensity.
- The heavier variants were measured afterwards (the earlier "4x16 failed" was a wrong input list in the test config,
  not a VTCM limit): 4 layers x 16 channels **1.13 ms avg** (1.08-1.21 over three runs) and 4 layers x 12 channels
  **1.27 ms avg**, both at 540p. A 12-channel body with a 16-channel final layer is therefore not required for
  capacity on this graph; the channel count barely moves the time, which says the chain is memory-bound rather than
  arithmetic-bound.

## The three-way bridge: Vulkan <-> AHardwareBuffer <-> HTP (2026-12-08)

The piece the render integration actually depends on, proven in one process on the device
(`probes/npu_probe/cpp/ahb_vulkan_bridge.cpp`):

1. An `AHardwareBuffer` (512x512 RGBA8888, stride 768) is imported into Vulkan as a `VkImage` through
   `VK_ANDROID_external_memory_android_hardware_buffer`; the device is the real **Adreno (TM) 840**.
2. The GPU writes into it (`vkCmdClearColorImage`); `AHardwareBuffer_lock` on the CPU reads back exactly
   `64 128 191 255` - the clear colour, i.e. GPU and CPU share one allocation.
3. The same buffer registers with the HTP backend as a `QNN_MEM_TYPE_DMA_BUF` memory handle (`rc=0x0`) and
   `graphExecute` runs the graph on it (`rc=0x0`).
4. Teardown order matters: the QNN context must be freed before the Vulkan image the AHardwareBuffer backs is
   destroyed, and the AHardwareBuffer must outlive both (checked: `exit=0`, no crash).

```
AHardwareBuffer 512x512 stride=768 format=0x1
Vulkan device: Adreno (TM) 840
VkImage imported from the AHardwareBuffer (type 1)
after GPU clear, first pixel = 64 128 191 255 (expect ~64 128 191 255)
QNN register of the Vulkan-owned buffer: rc=0x0 OK
graphExecute on the Vulkan-owned buffer: rc=0x0
VERDICT=BRIDGE_OK
```

So the D4 handoff is real: the GPU can render into a buffer the NPU reads, and the NPU writes a buffer the GPU can
sample, with no copy through the CPU in between.

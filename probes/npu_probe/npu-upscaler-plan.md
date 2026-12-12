# NPU upscaler for CyPort: what was measured, what the plan is

Status 2026-12-10 (night): capability proven on the phone, no integration written yet. This document is the
hand-over for the next session.

## 1. The NPU is usable - only from the shell domain

Our in-app probes always failed (`0x3f1` QNN_COMMON_ERROR_LOADING_BINARIES, SELinux `untrusted_app_34` denied on
the vendor DSP paths), which is why the port gave up on the Hexagon. That conclusion was too broad:

    # from adb shell (shell domain), /data/local/tmp/qnn
    ./zero_copy_exec_probe
    deviceCreate with arch=V81 config
    graph finalize rc=0x0 inputs=1 outputs=1
    RAW       avg=1.441 ms min=1.131 ms
    MEMHANDLE avg=1.061 ms min=0.818 ms

`/dev/fastrpc-cdsp` and `/dev/fastrpc-nsp1000` exist and are open to the shell domain. So the block is the app's
SELinux domain, not the hardware and not a device-tree flipper - the `rp6-npu-unlock` approach (unlocked bootloader,
EDL, modified dtbo) does not apply to this phone and must not be attempted.

## 2. A learned upscale on this HTP costs ~1.2-1.4 ms

The cached `anime720` model (1280x720x4 uint8 input, small conv net, the earlier Anime4K-style experiment) through
`qnn-throughput-net-run`, 100 executions, HTP burst profile:

    htp_thread:anime:graphExecute:  avg 1444 us, min 1233 us, max 5295 us

So the inference budget is not the problem: a 720p learned upscale is ~1.4 ms, an order of magnitude under a
16.7 ms frame. A heavier FSR4 W8A8 graph (the reference project reports 2.8 ms for 640x360 on HTP v73) would land
around 5-10 ms at 1080p on v81 and still fit a 30 fps budget. Frame exchange, not inference, is the risk.

## 3. What the reference project actually gained (honest reading)

`fsr4-hexagon` (Retroid Pocket 6, QCM8550/HTP v73, QAIRT 2.50, Wine/Box64 + DXVK) reports +22% fps at the Lowest
preset. Read closely, that is **native 1080p against rendering at 540p and upscaling to 1080p** - not "GPU
upscaler vs NPU upscaler with the same inputs". Energy per frame in the hybrid path actually rose at a 30 fps cap
(365 -> 410 mJ at 1080p, 291 -> 319 mJ at 720p), and the added latency is about four frames (~133 ms at 30 fps).
Their own methodology section says so. The interesting engineering is the architecture: a native daemon, zero-copy
buffers, ring buffers, several requests in flight.

## 4. Where the gain could come from for CyPort

Our MetalFX-compatible upscale costs ~0.78 ms of GPU per frame at 853x480 -> 1280x720 (measured in the FG-off
run). Replacing it with the NPU saves at most that ~0.8 ms if the internal resolution stays the same - not worth
the added latency. The real lever is the one the reference project uses:

    render 960x540 (or 853x480) -> present 1280x720 / 1920x1080 with a better upscaler

i.e. drop the internal resolution by one step and win back the sharpness with the NPU model instead of the GPU
scaler. That is a quality-vs-frametime trade, not a free speedup, and it must be proven against the current
pipeline at the same internal size before it goes anywhere near the main client.

The other honest option: keep the internal resolution and use the NPU for a **neural frame interpolator** instead
(our FG path already doubles frames; INT8 DP4A on the GPU is the cheaper experiment there - see the DP4A probe).

## 5. Plan (in the order the risks die)

Milestone 0 - daemon skeleton, no GPU involved (half a day)
- `tools/npu_upscaler_daemon.cpp`: native ARM64 binary, listens on a Unix socket under `/data/local/tmp`, speaks a
  tiny protocol: `{w, h, stride, frame_id, fd}` in, `{frame_id, fd}` out. Runs the existing `anime720` context for
  now, so the whole loop can be measured before any model work.
- Launch: `adb shell` one process per session, `LD_LIBRARY_PATH`/`ADSP_LIBRARY_PATH` to `/data/local/tmp/qnn`.
- Accept: 100 frames round-tripped at 1280x720 with correct hashes and p99 latency reported.

Milestone 1 - shared memory both ways (one day)
- The port allocates the input/output buffers as AHardwareBuffer (dmabuf) and passes the fds over the socket with
  `SCM_RIGHTS`; the daemon registers them with `QnnMem_register` (the probe already does exactly this, and
  MEMHANDLE measured faster than RAW). No copies.
- Validate: fd numbers, strides, format, and cache coherency in both directions; a wrong stride here is the classic
  silent corruption.
- Accept: end-to-end 1280x720 process (GPU readback -> NPU -> GPU upload) measured on device, p99 under one frame.

Milestone 2 - the model worth running (the long pole)
- FSR4 W8A8 is not redistributable: the AMD FidelityFX SDK 2.0.0 checkout must be converted with the QAIRT
  toolchain to an HTP v81 context (qnn-onnx-converter + qnn-context-binary-generator, both on the phone already).
  Until that pipeline exists, the `anime720` model is a stand-in and its quality is not FSR4.
- Fallback while building it: our own INT8 upscaler (the GPU CNN weights we already have), quantized and converted -
  a worse model, but it exercises the full path.
- Accept: a model that beats the current MetalFX output at the same internal resolution, judged on moving frames.

Milestone 3 - integration behind a marker
- Marker `cyport_npu_upscale`, launcher switch later. The port's MetalFX seam already receives the upscale request;
  the NPU path returns the frame instead of running the GPU shader. Daemon death must fall back to the GPU scaler
  within one frame, never freeze the game.
- Accept: A/B against the current pipeline at equal internal resolution and equal thermal state; report fps, p99,
  input latency, and the daemon's share of CPU.

## 6. Risks, stated plainly

- The daemon is outside the app: a user-facing product cannot require `adb shell`. Integration into the APK would
  need either a different SELinux domain (root/rootless unlock) or a vendor-sanctioned path. For our own testing
  this is fine; for the main client it is a blocker to decide on deliberately.
- Latency: the reference project's ~4 frames of added delay is real. At 30 fps that is 133 ms, which FG hides badly
  and input feels. The bridge must stay one frame behind, not queue.
- Energy per frame rose in the reference measurements; do not claim "same energy" without our own measurement.
- Model quality is unknown until the FSR4 conversion works; the anime model is a placeholder.
- Screen and game already run at 30 fps capped in the current profile: measure with FG off and a fixed scene, or the
  effect will be invisible in the noise (see the VRS experiment for how that goes wrong).

## Milestone 0 result (2026-12-10 night): the bridge works

`tools/npu_daemon/npu_daemon.cpp` runs as a shell-domain process, composes the HTP graph (arch V81, the test model
from `libqnn_mem.so`), listens on an **abstract** Unix socket and exchanges AHardwareBuffer dmabuf fds with a client
over `SCM_RIGHTS`. Measured on the phone:

    client buffers: in fd=7 out fd=9
    round trip: 200/200 frames, avg 527 us, worst 1940 us
    (daemon side: 200 frames, avg 528 us, worst 1940 us)

0.53 ms per frame for fd handoff + QNN registration reuse + HTP execute (512x512 -> 1024x512 graph). That is the
whole mechanism the upscaler needs, at a third of a 16.7 ms frame.

Two findings worth keeping:

- **SELinux blocks a filesystem Unix socket in /data/local/tmp** (`bind` -> EACCES 13) even though ordinary files
  there are writable. The abstract namespace (`@cyport_npu_upscaler`, `sun_path[0] = 0`) has no inode and needs no
  directory permission - that is what the daemon uses.
- **QNN's teardown faults** (`libQnnHtpPrepare.so`, null deref) when the process exits after a graph was prepared;
  the daemon exits through `_exit()` instead of returning from main. It also needs a warm-up execute right after
  `graphFinalize` - without it the prepare path faults while the process waits for a client.

Build and run:

    $NDK/aarch64-linux-android34-clang++ -std=c++17 -O2 -fPIE -pie tools/npu_daemon/npu_daemon.cpp \
        -o npu_daemon -I work/qairt/include -landroid -llog -ldl -static-libstdc++
    adb push npu_daemon /data/local/tmp/qnn/
    adb shell 'cd /data/local/tmp/qnn && LD_LIBRARY_PATH=$PWD ADSP_LIBRARY_PATH=$PWD ./npu_daemon --serve &'
    adb shell 'cd /data/local/tmp/qnn && LD_LIBRARY_PATH=$PWD ADSP_LIBRARY_PATH=$PWD ./npu_daemon --client 200'

Next: milestone 1 (the port's real frames, correct formats/strides both ways) and milestone 2 (a model worth
running - the composed test graph is a placeholder; the FSR4 W8A8 context for v81 is the long pole).

## The next technical unknown: a real model in the daemon

The daemon executes the composed test graph. The model worth running is a **cached context binary** (`out/anime720.bin.bin`
on the phone for the placeholder, a regenerated FSR4 W8A8 context for the real thing), which needs a different load
path than the compose-from-model-library one:

1. `api.contextCreateFromBinary(backend, device, nullptr, bin.data(), bin.size(), &context, nullptr, nullptr)`
2. discover the graph names (`QnnContext_getBinaryInfo` in the interface table), `api.graphRetrieve(context, name, &graph)`
3. create the IO tensors for the graph - this is the part without a documented one-call answer in QAIRT 2.53: the
   interface has `QnnTensor_createContextTensor` / `createGraphTensor` but no obvious graph-tensor enumeration, so
   the tensor names/ids have to be read from the DLC or from `qnn-context-binary-generator` output.

`qnn-net-run --retrieve_context out/anime720.bin.bin --backend libQnnHtp.so ...` does exactly this and works on the
phone, so its argument handling is the reference to copy. Until that path is wired, the daemon's bridge numbers
(0.53 ms round trip, 200/200) stand on the test graph, and the anime720 inference itself is measured separately at
~1.4 ms (qnn-throughput-net-run).

Milestone 1 (the port's real frames) does not depend on this: it only needs the daemon to accept two dmabufs of the
right size, which it already does.

## After reading the fsr4-hexagon whitepaper (2026-12-11, night)

Full extraction in `fsr4-whitepaper-extract.md`. The short version that changes this plan:

- Their +22% is **native 1080p vs 540p internal + upscaler**, not NPU-upscaler vs GPU-upscaler at equal internal
  resolution. Our profile already renders internally at ~853x480 for a 720p output, so the raster saving left on the
  table is small, while FSR4's GPU-side passes (feature + post + RCAS, ~12.5 ms on their older Adreno) would be the
  new cost. At 720p output the honest expectation is a **quality play, not a framerate win**.
- Their pitfalls are ours to avoid: ION rather than DMA_BUF registration when the latter misbehaves; keep the
  GPU->NPU tensor small and int8 (writes cost ~10x, reads are free); do not bundle libcdsprpc; DCVS vote; per-
  resolution model builds; temporal history must actually be fed back.
- Our Vulkan port is strictly better placed than their GL stack for the bridge (AHB imported as a VkImage already
  exists, and the abstract-socket fd bridge is proven at 0.53 ms), and our v81 HTP should be ~2x their v73.
- The deployment blocker stands: the daemon needs the shell domain.

Consequence: before writing any port-side pass, do step 1 of `fsr4-whitepaper-extract.md` section 6 - prove the
FSR4 W8A8 context can be built for HTP v81 at all (AMD FidelityFX SDK 2.0.0 -> W8A8 -> ONNX -> DLC -> context
binary). If that pipeline does not work, the rest of the plan is moot.

Alternative use of the same NPU budget, if the upscaler turns out to be a quality-only play: a **neural frame
interpolator** behind our existing FG seam. A learned in-between frame adds a presented frame where our FSR3-style FG
already operates, and the NPU's 1-4 ms is cheap next to the GPU passes an upscaler needs. No model exists for it in
our tree yet - that is the same "model" risk as FSR4, but the integration surface is simpler.

## Milestone 2 progress (2026-12-11, night): the FSR4 model is recovered, not converted yet

The FSR4 weights are **not** in the public FidelityFX SDK tags any more (v2.0.0's tree has no `fsr4_model_v07_*`
directory; the internals appeared briefly under MIT and were removed). They survive in a reference mirror,
`Rolaand-Jayz/FSR-4.0.2-reference`, which carries the MIT snapshot with
`Kits/FidelityFX/upscalers/fsr4/internal/shaders/fsr4_model_v07_i8_quality/`: `initializers.bin`, `passes_1080.hlsl`,
`pre.hlsl`, `post.hlsl`. The reference project's extractor (`model/extract/build_weights.py`) runs against it
unchanged:

    FIDELITYFX_SDK_ROOT=<mirror> python build_weights.py
    ...
    ALL GATES PASSED
    wrote artifacts/fsr4_quality_weights.npz (100 arrays) and graph_spec.json
    total int8 weight tensors: 42; biases: 44

(`work/fsr4-model/build_weights.py`, `work/artifacts/` - both gitignored, the weights are AMD's MIT snapshot and stay
out of the repo.)

The ONNX stage also works: `build_onnx.py` (+ the reference `model/sim/fsr4_sim.py`) produces
`work/artifacts/fsr4_i8_1080.onnx` - a static-shape QDQ graph, opset 17, 352 nodes, 460 initializers:

    input  input_i8  [1, 16, 540, 960]  uint8
    output cast_812  [1, 8, 1080, 1920] float16

15.97 GMACs and 113,600 parameters per the QAIRT converter's own statistics - the whitepaper's "113.6k params"
exactly. This is the real FSR4 quality network, 540p -> 1080p, not a placeholder.

### The QAIRT converter runs (patched) on Linux

Our QAIRT 2.53 host toolkit is missing the clip-free/quantizer pieces and needed four fixes, all local to `work/`:

1. Python 3.12 exactly (the SDK ships libDlModelToolsPy312), plus numpy/onnx/pyyaml/packaging/setuptools.
2. `libpython3.12.so.1.0` from the uv Python install in `LD_LIBRARY_PATH`, and `libc++.so.1`/`libc++abi.so.1` from
   the Arch `libc++`/`libc++abi` packages.
3. `libunwind.so.1` is not shipped anywhere here; the only symbol the native modules need is `_Unwind_Resume`, which
   libgcc_s exports, so a `libunwind.so.1 -> libgcc_s.so.1` symlink in the loader path is enough.
4. The converter hands one-element numpy arrays to the pybind IR (`addFloat`/`addInt32`), which faults; `stripped_enc`
   in `onnx/data_translations.py` now scalarizes size-1 arrays.

### Where it stops: quantization

`qairt-converter -i fsr4_i8_1080.onnx --output_path fsr4_a8.dlc --quantization_overrides encodings.json` converts and
writes a DLC (315,424 bytes) but logs "Following OPs fallback to float" for every op - the QDQ encodings are not
picked up from the graph or from a hand-built overrides file (89 activation + 40 param entries, `make_overrides.py`).
The reference pipeline does not use overrides either: it converts a float graph and then runs **`qairt-quantizer`
with a calibration list** to produce the A8 DLC. That tool is not in our QAIRT staging (we have qairt-converter,
qnn-model-lib-generator, qnn-context-binary-generator, qnn-net-run).

Next, in order of likelihood of working:

1. Get `qairt-quantizer` (full QAIRT release) and run the reference step 3-4 chain as written: build_qdq_clipfree with
   an encoding dump, then quantizer with a calibration list generated from synthetic 540p frames.
2. Or teach the converter the overrides: dump the DLC's internal tensor names (the DLC container API needs a working
   handle; `dlcontainer.Container` has no constructor in the pybind build) and key the encodings by those names.
3. Or quantize in the ONNX itself into a form the converter accepts (the reference's clipfree graph exists precisely
   because bare QDQ was not enough).

After the A8 DLC exists: `qnn-context-binary-generator` on the phone (arch V81, O:3, vtcm 8 MB) -> context binary ->
`qnn-net-run` latency on device -> then the daemon (milestone 0, working) and the port-side Vulkan feature/post
passes. The daemon's cached-context load path (contextCreateFromBinary + graphRetrieve + IO tensor creation) is the
other open piece named earlier.

Artifacts on this machine, gitignored: `work/fsr4-model/` (scripts + i8_quality sources), `work/artifacts/`
(`fsr4_quality_weights.npz`, `graph_spec.json`, `fsr4_i8_1080.onnx`), `/tmp/ffx-mirror/` (SDK layout for the
extractor), `/tmp/qairt-libs/` (the loader shims), `/tmp/qairt-venv/` (Python 3.12 env).

### The remaining blocker, precisely

`qairt-quantizer` is the only missing tool. Our QAIRT 2.53 staging has qairt-converter, qnn-model-lib-generator,
qnn-context-binary-generator, qnn-net-run - not the quantizer, the DLC info/prepare tools. The public
`qualcomm/qai-appbuilder` releases carry only a renamed Genie subset (the 2.51.40 asset is 4 MB of Windows arm64
Genie DLLs), so the full SDK still comes from the Qualcomm Software Center (account required, Community Edition
free): https://softwarecenter.qualcomm.com/catalog/item/Qualcomm_AI_Runtime_Community

With the full SDK the reference chain applies directly:
`qairt-converter` (float DLC) -> `qairt-quantizer` (A8/A8 with a calibration list of synthetic 540p frames) ->
`qnn-context-binary-generator` on the phone (V81, O:3, vtcm 8 MB) -> `qnn-net-run` latency -> daemon -> port passes.

Tried and ruled out tonight: encodings via `--quantization_overrides` (hand-built from the QDQ nodes, keyed by every
edge spelling - the converter still leaves every op in float); DLC record editing through the pybind container
(`open_container` exposes only raw records, not tensor encodings); a public QAIRT zip (not the full SDK).

## Milestone 2 progress (2026-12-11, morning): the FSR4 A8 DLC is built

The user's link to the QAIRT Community Edition zip (no account needed) closed the blocker: the full SDK 2.53.40
ships `qairt-quantizer`, `qairt-dlc-info` and `qairt-dlc-prepare`, which our partial 2.53 staging lacked. It lives
at `work/qairt-full/2.53.40.261203` (gitignored), and the host tooling needs the same libpython/libc++/libc++abi/
libunwind shims as before (now kept in `work/qairt-libs`, out of /tmp this time).

The chain that now works end to end on the Linux host:

1. `build_weights.py` (reference extractor, mirror of the MIT FSR4 snapshot) -> npz + graph_spec, all gates pass.
2. `build_onnx.py --fp16` -> `fsr4_f16.onnx` (float16 graph; the QDQ variant trips a numpy-array bug in the
   converter's pybind IR in this SDK build too).
3. `add_dummy_output.py` -> `fsr4_f16_dum.onnx` (the second tiny output the HTP graph planner needs; singles-output
   DLCs of this network misplan).
4. `qairt-converter -i fsr4_f16_dum.onnx --output_path fsr4_f16.dlc --source_model_input_layout input_i8 NCHW
   --desired_input_layout input_i8 NHWC --source_model_output_layout cast_332 NCHW --desired_model_output... NHWC`
   -> **fsr4_f16.dlc**, 608,488 bytes, 15.97 GMACs, 113,600 params.
5. `make_calib.py` -> 8 synthetic 16x540x960 float32 frames (gradients, hard edges, checkerboard, 0-2 px pan).
6. `qairt-quantizer --input_dlc fsr4_f16.dlc --output_dlc fsr4_a8.dlc --act_bitwidth 8 --weights_bitwidth 8
   --bias_bitwidth 32 --act_quantizer_calibration min-max --act_quantizer_schema symmetric
   --param_quantizer_calibration min-max --param_quantizer_schema symmetric --input_list calib/calib_list.txt`
   -> **fsr4_a8.dlc**, 247,184 bytes. `qairt-dlc-info` confirms it: graph name `fsr4_f16`, Conv_0 input_i8
   sFxp_8 [1,540,960,16] NHWC, weights sFxp_8, bias sFxp_32, per-tensor encodings present.

The remaining step is the HTP v81 context binary, which must run on the phone (the Community Edition has no x86_64
HTP backend, so offline host preparation cannot work):

    tools/npu_context_prepare.sh [serial]

pushes `qairt-dlc-prepare` + the aarch64 HTP libraries + `fsr4_a8.dlc` + `wrapper.json`
(`{"graphs":[{"graph_names":["fsr4_f16"],"O":3,"vtcm_mb":8}]}`) and runs

    qairt-dlc-prepare --input_dlc fsr4_a8.dlc --backend libQairtHtp.so --config_file wrapper.json \
        --binary_file bin_cfnhwc.bin --output_dir v

which produces the context binary the daemon will load. Then `qnn-net-run` measures it on device, and the daemon's
`contextCreateFromBinary` path takes over.

## Milestone 2 progress (2026-12-11, morning, part 2): a quantized model LIBRARY exists

The QAIRT Community Edition ships the legacy `qnn-onnx-converter`, which (unlike `qairt-converter`) can emit a C++
wrapper-API model with in-line quantization. That sidesteps both the context-binary path and the QDQ converter bug:

    qnn-onnx-converter --input_network fsr4_f16_dum.onnx -o fsr4_model.cpp \
      --input_list calib/calib_list.txt --act_bitwidth 8 --weights_bitwidth 8 --bias_bitwidth 32 \
      --act_quantizer_calibration min-max --act_quantizer_schema symmetric \
      --param_quantizer_calibration min-max --param_quantizer_schema symmetric

-> `fsr4_model.cpp` (591,810 bytes) + `fsr4_model.bin` (194,560). The declared IO (NHWC, spatial-first order):
`input_i8` {1,540,960,16} SFIXED_POINT_8 -> `cast_332` {1,1080,1920,8}, `dummy_out` {1,1,1,8}.

    qnn-model-lib-generator -c fsr4_model.cpp -b fsr4_model.bin -t aarch64-android \
      -l fsr4_model -o work/artifacts/modellib

-> `modellib/aarch64-android/libfsr4_model.so` (744,496 bytes, exports `QnnModel_composeGraphs`). The generator needs
the SDK `share/` directory (jni makefiles) and the Android NDK in PATH; both are now extracted/configured.

This model library is the daemon's existing load path (`QnnModel_composeGraphs` + `graphFinalize`), so no
`contextCreateFromBinary`/QnnSystem metadata work is required to run it. `tools/npu_fsr4_test.sh` pushes it with
`qnn-net-run` to the phone and measures inference on the HTP; the context-binary route (tools/npu_context_prepare.sh)
stays as the faster-loading alternative.

## Evening runbook (phone available again)

1. `tools/npu_fsr4_test.sh --build [serial] 20`
   - builds the daemon against the FSR4 model (NHWC int8 540x960x16 in, 1080x1920x8 out, dummy second output on a
     host buffer), pushes model + QNN runtime + qnn-net-run + daemon, generates a synthetic int8 input;
   - step 1 prints `qnn-net-run` inference latency on the HTP (this is the whole-model number the whitepaper quotes
     as 8.6 ms on v73; v81 should be faster);
   - step 2 starts the daemon and runs its client, printing the socket + dmabuf round trip (bridge overhead on top
     of the inference).
2. If step 2 passes, the port-side work starts: the Vulkan feature pass (port of `features_fused.comp`, downloaded to
   `work/fsr4-model/shaders/`) builds the int8 input tensor into an AHB, the daemon consumes it and returns the int8
   output AHB, and the post pass (port of `post_real.comp` + `rcas.comp`) turns it into the final frame.
3. Optional faster load: `tools/npu_context_prepare.sh` builds the HTP context binary from the A8 DLC; the daemon
   would then use `contextCreateFromBinary` instead of compose+finalize.

Model facts to code against (from `work/artifacts/fsr4_model.cpp`):
  input  `input_i8`  {1,540,960,16}  QNN_DATATYPE_SFIXED_POINT_8  (NHWC)
  output `cast_332`  {1,1080,1920,8} QNN_DATATYPE_SFIXED_POINT_8  (NHWC)
  output `dummy_out` {1,1,1,8}       QNN_DATATYPE_SFIXED_POINT_8
The int8 output matches `post_real.comp`'s `s8ch()`/`S_OUT = 0.303211569786` decode exactly - the post shader already
expects this packing.

## The port side now has a pipeline module and a self-test (2026-12-11, before the phone is back)

`runtime/graphics/metal/fsr4_pipeline.{hpp,cpp}` holds the whole FSR4 chain on the port side:

- state buffers in the shaders' exact layouts (pass-0 weights, raw LR R11G11B10F, motion vectors, mu-law LR,
  history, rectified history, chroma distance, final fp16 colour, RGBA8 mirror, recurrent image);
- the three compute pipelines from the ported SPIR-V (densely bound 0..7 so the port's descriptor helper applies);
- the two cross-engine tensors as AHardwareBuffers **imported as VkBuffers** (`VK_ANDROID_external_memory_
  android_hardware_buffer`, graciously sized so `w*h*4` equals the int8 tensor bytes) and their dmabuf fds;
- the daemon bridge: abstract socket, SCM_RIGHTS of both fds, one request/reply per frame, NPU latency statistics.

`run_selftest()` exercises the full chain with a synthetic LR frame: feature dispatch -> fence -> daemon ->
post + RCAS dispatches -> wait -> readback summary. It is gated by the marker `cyport_fsr4_selftest`, wired in
`register_metal_framework` next to the DP4A probe, so the normal game path is untouched.

Evening sequence for the self-test (APK 0.1.369):

    adb shell "mkdir -p /data/local/tmp/fsr4"
    tools/npu_fsr4_test.sh --build            # pushes model + QNN + daemon, runs qnn-net-run and the daemon client
    adb shell "cd /data/local/tmp/fsr4 && (LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD ./npu_daemon --serve --arm 1080 &)"
    adb install -r work/CyPort-Android-ludashi.apk
    adb shell "touch /storage/emulated/0/Download/games/cyport_fsr4_selftest"
    # launch the game; logcat -s CYP_MTL / FSR4 lines show init, AHB import, NPU latency and the readback summary

What it proves in one run: the AHB->VkBuffer import on Turnip, the feature shader on the real driver, the bridge
fd handoff from the app domain to the shell daemon, the model executing with registered client buffers, the post and
RCAS shaders, and the state layouts. If the AHB import is what Turnip refuses, the log says so at init and the rest
can still be tested through the daemon's own client.

Not done: the real-frame path (`run_frame` is a stub) and the MetalFX seam integration. That needs the game's colour
in the feature pass's R11G11B10F buffer form and the seam's encode hook - the next piece after the self-test passes.

## How FSR4 has to sit inside the MetalFX seam (design, before touching it)

The seam is `metal_runtime_mtlfx.inl`: `MTLFXTemporalScaler::encodeToCommandBuffer` hands us the game's colour, depth,
motion, exposure, jitter and the output texture, and picks an implementation (`g_impl`): ours (the FSR1/FSR3-style
chain), SGSR2, the GPU residual path, or the parked NPU residual path.

The parked NPU path is the template for FSR4 because it solves the same structural problem: a compute pass cannot
submit the game's command buffer mid-recording, so the NPU work for frame N completes *outside* it and a **ring of
slots** (with a one-frame lag) feeds the composite pass of a later frame. It blits the game's colour into a ring slot,
a worker owns the NPU round trip, and `npu_pass` composites the returned residual with the current colour.

FSR4 cannot simply copy that lag. Its post pass writes the recurrent state and the mu-law history that the *next*
frame's feature pass reads, so a slot that arrives one frame late would pair frame N's reprojection with frame N-1's
output and the history would drift (exactly the "frozen seed" class of bug the reference whitepaper warns about).

So the integration has two honest options:

1. **Mid-frame sync (correct, slower):** at an FSR4 encode, record the feature pass, submit it on a dedicated queue,
   wait for it, do the blocking bridge round trip, then record post+RCAS into the game's command buffer. Cost: one
   GPU submit + one host wait per frame. The NPU round trip is ~1-5 ms (to be measured), so this is where the
   reference's "few frames of latency" comes from, but the state stays consistent.
2. **Two-stage frame pipeline (faster, complex):** keep per-frame slots but split the passes: feature( N) records
   into the game cb; a worker sends N's slot to the daemon after the cb's fence; when N's output arrives, N+1's
   encode records post(N) *then* feature(N+1) in the same cb. The state stays one frame behind but consistent, no
   mid-frame wait; the cost is one extra frame of displayed latency.

Either way the real-frame path also needs an adapter from the game's colour format to the feature pass's raw
R11G11B10F buffer (the reference's LR frame) and from the game's motion texture to the fp16 velocity buffer; the
feature shader reads SSBOs, so a small conversion compute pass (or sampling variants of the shader) sits in front.

Not started: the seam wiring and the adapter pass. The self-test call is in place, so the evening run answers the
questions the design depends on (AHB import on Turnip, bridge fds from the app domain, model latency with registered
buffers) before any of this is written.

## Milestone 2 DONE: the model runs on the HTP at 4.7 ms (720p arm) / 10.5 ms (1080p arm)

Measured on the phone (POCO F8 Ultra, SM8850, HTP v81), 100-frame bridge runs, zero-copy AHB dmabufs:

| arm | inference only | bridge round trip |
|---|---|---|
| 720p (360x640 int8 -> 720x1280 int8) | 4.9 ms | **4.7 ms avg**, worst 7.1 ms |
| 1080p (540x960 int8 -> 1080x1920 int8) | 11.1 ms | **10.5 ms avg**, worst 12.3 ms |

At 60 fps the 720p arm takes 28% of the frame budget, at 30 fps 14%; the 1080p arm 63% / 32%. The bridge itself adds
essentially nothing, so the NPU is no longer the bottleneck.

The three things that got us there, in order of impact:

1. **The HTP power vote.** `QnnHtpPerfInfrastructure` DCVS V3 with `contextId = powerConfigId`, `dcvsEnable = 0`,
   `setSleepDisable = 1`, `sleepLatency = 40`, the voltage corner in min/target/max (0x50 SVS_PLUS or 0x60 NOM), plus
   RPC control latency 100 and polling 9999. This is the vote the reference project's `qnn_service.c` uses; our earlier
   attempts (contextId 0, dcvsEnable 1, MAX corner, no sleepDisable) were rejected with
   QNN_DSP_PERF_INFRASTRUCTURE_ERROR_INVALID_INPUT and left the DSP in a low corner: **13.0 ms -> 4.9 ms** on the 720p
   arm. Corner 0x50 gives 5.8 ms, 0x60 4.9 ms (the reference measured 10.4 / 8.6 ms on v73, so v81 is ~2x faster).
2. **A context binary with a graph config.** The composed model library reports all 133 intermediate tensors as graph
   outputs (a wrapper-API artifact) - unusable for a per-frame bridge and 81 ms to execute. `qnn-context-binary-generator`
   with `{"graphs":[{"graph_names":["fsr4_model"],"vtcm_mb":8,"O":3}]}` produces a binary whose graph carries exactly
   the two outputs; the O3 optimisation level and VTCM reservation cut 81 ms to 34 ms on the 1080p arm.
   Note: the `devices`/`context` sections of the HTP extensions config make this backend version fail graph finalize;
   the `graphs` section alone works.
3. **The classic QAIRT 2.53 runtime set.** The Community Edition 2.53.40 ships no DSP skel (`libQnnHtpV81Skel.so`) and
   its classic backend fails device creation; the 2.53.0 staging from the earlier probes has the full set and works.

The context binary's tensors are matched by **id**, not name (input_i8 = 1, cast_332 = 343, dummy_out = 345 for the
1080p arm). The daemon discovers them from the backend's own "Expected Tensor ID" diagnostics and retries, so a
regenerated binary needs no hardcoded ids.

Next: the port-side integration (the self-test in `runtime/graphics/metal/fsr4_pipeline.cpp` is ready behind the
`cyport_fsr4_selftest` marker) and the MetalFX seam wiring.

## The app cannot reach the daemon over a unix socket (SELinux), so the bridge is TCP

The port-side pipeline initialises on the device: the log shows `FSR4: pipeline ready: arm 1080p, 960x540 ->
1920x1080, NPU buffers in 7.9 MB out 15.8 MB` - the shaders compile, the state buffers exist and the
AHardwareBuffer-to-VkBuffer import works on Turnip. The first self-test then failed at the bridge:

    FSR4: bridge: connect(@cyport_npu_upscaler) failed errno=13 (Permission denied)

SELinux forbids an app (untrusted_app) a unix socket into the shell domain, and dmesg is restricted so the AVC denial
is not even visible. That is why the reference implementation ships a TCP transport with copied tensors instead of
shared dmabufs. The bridge is now:

- `npu_daemon --tcp 47555`: listens on 127.0.0.1, per frame receives a 12-byte header + the int8 input tensor
  (8.3 MB for the 1080p arm), executes, replies with a header + the int8 output (16.6 MB).
- The port's `fsr4_pipeline` keeps both tensors in host-visible storage buffers (the feature pass writes the input,
  the post pass reads the output) and copies them over loopback. The app declares the INTERNET permission.
- The abstract-socket/SCM_RIGHTS path stays in the daemon for shell-only experiments.

The cost of the copies (readback + loopback + upload) is the next thing to measure on the device; the reference
project pays the same and still runs 30+ fps. A cheaper future path would be a SELinux-compatible shared buffer, but
that needs policy changes only a rooted device allows.

State: the phone dropped off the network before the TCP end-to-end test ran. Next session: start
`npu_daemon --tcp 47555 --corner 0x60 --context /data/local/tmp/fsr4old/ctx_1080/fsr4_ctx.bin.bin`, launch the
game with the `cyport_fsr4_selftest` marker, and read the FSR4 log lines (the self-test logs the NPU latency and a
readback summary).

## END-TO-END ON THE DEVICE: feature -> NPU 1080p -> post -> RCAS produces a real frame

The marker-gated self-test (`cyport_fsr4_selftest`) now runs the whole chain inside the game process on the phone and
the log proves each stage:

    FSR4: pass-0 weights: 1056 of 1056 bytes loaded
    FSR4: pipeline ready: arm 1080p, 960x540 -> 1920x1080, NPU buffers in 7.9 MB out 15.8 MB
    FSR4: selftest feature: npu_in 2025/2025 nonzero, mulr 1039/1039
    FSR4: selftest npu output: 16588800 bytes, 3217/4050 sampled nonzero, sum 121945
    FSR4: selftest buffers: hist 4159/4159 nonzero, outf 0/4159, out8 2080/2079
    FSR4: selftest frame: npu 19114 us, out8 nonzero 21378/21378 sampled, 21378 distinct runs

`out8` is the final RGBA8 frame: every sampled word is non-zero and all 21378 sampled values differ - a real image,
not a constant. The chain: the feature pass builds the int8 tensor from the synthetic colour, the daemon runs the
1080p model over loopback TCP, the post pass decodes the int8 output and blends it with the mu-law LR, RCAS sharpens.

What it took to get there, in the order the bugs appeared:

1. **SELinux blocks the app's unix socket into the shell domain** (EACCES, invisible in dmesg). The bridge is TCP with
   copied tensors; the daemon's `--tcp 47555` mode.
2. **The feature pass needs the model's pass-0 weights.** They are AMD's, so they are not in the repo:
   `tools/fsr4_gen_weights.py` emits `pass0_wb.raw` and the runner drops it next to the markers.
3. **The feature pass never wrote the mu-law LR buffer (`mulr`)** the post pass's Gaussian upsample reads - it now
   publishes it at binding 8.
4. **The post pass's push constants read as zero on this driver.** The same block as a uniform buffer also read zero;
   as a storage buffer (binding 8, words with float bits) it works. `PostPush` is memcpy'd into a host-visible buffer.
5. **The post pass trusted a zero history** and blended to black: it now falls back to the current frame when the
   reprojection buffer has no valid history (the reprojection pass itself is still missing - a real integration item).

Not yet done: the MetalFX seam wiring (`run_frame` is still a stub). The self-test proves the GPU/NPU/GPU round trip
and the tensor layouts inside the real game process; wiring it into `encodeToCommandBuffer` is the next step.

## Live in the game (2026-12-12): the asynchronous bridge works

`MTLFX FSR4/NPU ran (encode 8, 1280x720 -> 1920x1080)` in the game log, sustained: 1800+ worker round trips without
a stall, the screen shows gameplay. The synchronous first version deadlocked (`vkQueueSubmit` + fence wait inside the
game's frame recording); the shipped design records everything into the caller's command buffer:

- **Ring of 4 slots**, each with its own feature/post descriptor sets (binding 0 = the slot tensor). A slot is
  claimed for post (Ready -> InUse) before a free one is acquired for feature - the reverse order deadlocks the ring
  when the worker is slower than the frame rate, which was the first live bug.
- **Stamp dispatch** (`fsr4_stamp.comp`) after the feature dispatch in the same command buffer; the worker polls the
  slot's word in a host-visible coherent buffer. No fence, no submit, no wait on the render thread.
- **Worker thread** owns the TCP round trip (mutex-serialised with the self-test). Measured steady state on the
  device: ~40 ms per round trip end to end (stamp latency across 1-2 frames + ~25 MB loopback transfer + 11-13 ms
  daemon execute) - the pipeline latency the whitepaper budgets at ~4 frames. When the worker is behind, a frame
  presents the claimed ready result without recording a new feature pass instead of stalling.
- **TCP_NODELAY + 4 MB socket buffers** on both ends: without them Nagle/delayed-ACK made a round trip ~300 ms.
- Seam textures are sampled in their home layouts (no transitions by this module), velocity scale converted from the
  seam's pixel space to UV by dividing by the content size.

Known quality gaps (next steps, in order): the reprojection pass is still missing, so history feedback is the post
pass's own write sampled by the next feature pass with the game's MVs - visible as grain in motion; feature skipping
when the worker is behind reuses stale mulr for a few frames; two requests in flight (whitepaper) would double the
bridge throughput. The 720p arm (4.7 ms execute) would also fit the current frame budget far better than 1080p.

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

# NPU trial: the evening procedure (one pass, ~10 minutes)

Everything is built and committed; this is the order to run it when the phone is back on the network.

## 0. Phone back

```bash
adb connect 192.168.2.233:5555      # if the IP changed, use the new one
adb devices                         # must show "device", not "offline"
```

## 1. The DSP process-domain trial (the open question)

```bash
tools/npu_trial.sh 192.168.2.233:5555
```

Installs build 0.1.334 and runs the three variants in a row (unsigned app-dir skel, signed process domain,
driver's own system skel), dumping `/tmp/npu_trial_<variant>.log` for each with the NPU lines and the SELinux
denials. It finds the START button from the UI dump, so the launcher layout does not matter.

**Decision tree from the logs:**

| what the log says | what it means | next |
|---|---|---|
| `ring: 2 slots` / `graph retrieved` / `MTLFX NPU composite ran` | the DSP accepted the app: the path is alive | step 2, then the weights |
| `graphCreate`/`contextCreateFromBinary` rc=0x3f1 | skel still not loadable from the app | try the other two variants; if all fail, the firmware blocks it (then NNAPI or a vendor-signed skel) |
| `deviceCreate rc=0x36b1` | device config refused before the DSP | check the avc denials in the same log |
| `NPU upscaler: unavailable (...)` with a dlopen reason | packaging problem | the reason names the file |

## 1b. Resolution: the graph is compiled for ONE frame size

The launcher renders at 720p by default (`RENDER: 720p - 1280x720`), so the model and its AOT binary must be built for
**1280x720**, otherwise the graph rejects the tensors. `tools/npu_weights.py` defaults to 1280x720 for this reason; pass
`--width/--height` if the game is set to another resolution. The runtime looks for `anime_<W>x<H>.bin` first and only
then falls back to `anime.bin` (with a warning), so a mismatched binary cannot be used silently.

## 2. Make the residual visible (sharpen preset)

The shipped `anime.bin` still carries the **zero-residual** weights (generated before the sharpen model), so a
working NPU would look identical to the base frame. To see it work:

```bash
tools/npu_weights.py --preset sharpen -o probes/npu_probe/model/npu_model_gen.cpp
tools/npu_build_context.sh 192.168.2.233:5555          # compiles on the device, pulls anime.bin back
CYPORT_DEPS_DIR=/home/stealth/src/CyPort-Android/.deps \
  python3 tools/build_apk.py --ludashi --ludashi-package com.cyport.android.test --npu-sdk work/qairt
adb -s 192.168.2.233:5555 install -r work/CyPort-Android-ludashi.apk
```

Then run the game with `cyport_upscaler` = `npu unsigned` and compare with the same scene without the NPU: the
sharpen preset adds a Laplacian delta on top of the bilinear base frame, so the difference is visible to the eye.

## 2b. Check any weights offline before flashing them

`tools/npu_ref.py` runs the same model in numpy with the graph's quantisation, so a wrong weight layout, a forgotten
ReLU or a bad zero point shows up on the desk instead of on the phone:

```bash
uv run --with numpy python tools/npu_ref.py --weights /tmp/weights.bin --size 64 --step --out /tmp/ref
```

A correct Laplacian sharpen on a step edge prints a signed residual with a mean near zero and only a few percent of
non-zero pixels (measured: min -0.47, max +0.19, mean -0.009, 6.9% non-zero). A positive DC or a saturated maximum
means the weights are wrong - the reference caught three such bugs (a clipping kernel, a transposed weight layout and
an unsigned encoding applied to the signed output).

## 2c. GPU fallback: prove the fp16 convolution on the Adreno without the game

If the NPU stays closed, the same network runs on the Adreno in half precision. The probe checks that shader on the
device and prints the same statistics as the numpy reference:

```bash
# once, on the desk:
python3 tools/npu_weights.py --preset sharpen --export-fp16 /tmp/weights.bin -o /tmp/gen.cpp
# on the device:
adb push probes/npu_probe/../.. # build first: see below
```

Build and run:

```bash
NDK=/home/stealth/src/CyPort-Android/.deps/android-sdk/ndk/26.3.11579264/toolchains/llvm/prebuilt/linux-x86_64/bin
$NDK/aarch64-linux-android34-clang++ -std=c++17 -O2 probes/npu_probe/cpp/gpu_conv_probe.cpp \
  -o /tmp/gpu_conv_probe -lvulkan -I runtime/graphics/metal/shaders -static-libstdc++
adb -s 192.168.2.233:5555 push /tmp/gpu_conv_probe /tmp/weights.bin /data/local/tmp/
adb -s 192.168.2.233:5555 shell 'cd /data/local/tmp && ./gpu_conv_probe weights.bin 1280 720'
```

Expected (the reference's numbers for the same step-edge frame): `min -0.47 max +0.19 mean ~-0.009 nonzero ~7%` and
`VERDICT=CONV_RAN`. Different numbers mean the shader's weight layout or padding disagrees with the reference - which
is exactly what the probe is for.

## 3. Trained weights (after step 2 shows the residual)

`tools/npu_weights.py` takes the trained arrays (int8 weights, biases, zero_point 128 on the output) and writes the
same generated source; `tools/npu_build_context.sh` regenerates the AOT binary; the APK ships it. No host-side QNN
converter is involved at any point.

## 3b. A/B while the game runs

The runtime now re-reads `cyport_upscaler` every second and switches the upscaler live (no restart), so fps can be
compared arm by arm on the same scene:

```bash
tools/npu_ab.py --serial 192.168.2.233:5555 --arms taau,npu --seconds 30 --rounds 3
```

It rewrites the marker, waits out the settle time (the upscaler history restarts), then parses the runtime's own
10-second frame-pacing windows from logcat and prints fps average/min/max and GPU busy per arm.

## 3c. The 2026 stack: what this phone actually exposes (two probes, ~2 minutes)

```bash
adb logcat -d | grep "Device extensions"        # the driver's whole extension list, logged by the port
tools/anf_probe.sh 192.168.2.233:5555           # Adreno Neural Fusion: neural SR + frame generation, verdict per technique
```

The first command says whether `VK_QCOM_image_processing`, `VK_QCOM_tile_memory_heap`, `VK_ARM_data_graph` and
`VK_QCOM_data_graph_model` exist on this HyperOS build - that decides which of the surveyed technologies is worth
implementing. The second answers whether Qualcomm's official neural SR/FG is usable despite the README's
"Snapdragon 8 Elite Gen 6 and higher".

## 4. The console preset (the 30 fps floor)

`cyport_console` = `1` (or `30`) turns on the governor's frame-time floor: the cheapest upscaler starts, the governor
downgrades when a window is slow *or* stutters (more than 5% of frames over 50 ms), and gives quality back only after
12 s of a cool device with a comfortable frame time. `60` tightens the thresholds to 18/14 ms.

```bash
adb shell "printf '30' > /storage/emulated/0/Download/games/cyport_console"
```

The state machine is verified without the phone: `probes/gov_test/run.sh` runs eight scenarios against the real
governor source on the host (one second, no device, no Vulkan).

## What is already proven (do not re-test)

- Vulkan <-> AHardwareBuffer <-> QNN bridge: `BRIDGE_OK` (probe, shell domain).
- Two-sided MEMHANDLE: 0.96 ms vs 1.27 ms per execute.
- Upscaler latency: 0.95 ms at 540p, 1.58 ms at 720p (int8, burst).
- Thermal governor: both transitions on the device, calibrated 0.85/0.75.
- Everything in the app up to `graphCreate`: the marker, the libraries, the model, the stub preload.

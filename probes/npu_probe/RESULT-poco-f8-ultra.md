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

# NPU probe result — POCO F8 Ultra (25102PCBEG), HyperOS 4.0 / Android 17

> **Correction (2026-12-08).** The first version of this file concluded "NPU blocked, no SDK can change it". That was
> wrong, and the probe behind it was testing the wrong route. It only looked at the phone's own vendor libraries
> (`/vendor/lib64/libSNPE.so`, a hypothetical `/vendor/lib64/libQnnHtp.so`) and never at the supported one: shipping
> the QNN client libraries **inside the APK**. Android's linker namespace blocking a `/vendor` `dlopen()` is standard
> isolation, not a hardware verdict. The probe now tests the bundled path; what it can and cannot establish is below.

## What the measurements do establish

Measured on 2026-12-07 with `build_and_run.py`, package `com.cyport.android.npuprobe`, ordinary app UID, no root,
SELinux enforcing:

| Check | Result | Reading |
|---|---|---|
| `ANeuralNetworks_getDeviceCount` | 1 device, `nnapi-reference`, type 2 (CPU) | NNAPI has no vendor accelerator here. Google deprecated NNAPI in Android 15+, so OEMs stopped writing HTP drivers for it — this says nothing about QNN. |
| `dlopen("/vendor/lib64/libSNPE.so")` | `not accessible for the namespace "clns-10"` | Expected Android isolation. A normal app cannot load a vendor private library, and it should not try. |
| `libQnnHtp.so` in `/vendor/lib64` | absent | Normal: HyperOS does not ship the QNN runtime. QAIRT is a developer SDK, not a system component. |
| `open("/dev/fastrpc-cdsp", O_RDWR)` | `EACCES` for the app UID | The bare device-node route is closed to an app; QNN reaches the cDSP through its own transport and the signed skeleton, which is exactly what route A tests. |

None of these four rows is evidence that the Hexagon is unreachable from an app.

## Route A — the supported path (what the probe now tests)

The way QNN/LiteRT/ONNX Runtime reach the HTP on a retail phone without root:

1. the app packages the QNN client libraries in `jniLibs/arm64-v8a` — `libQnnHtp.so`, `libQnnSystem.so`,
   `libQnnHtpV81Stub.so` (Hexagon v81 = SM8850) and the `libQnnHtpV81Skel.so` skeleton;
2. before the backend loads, the app sets `ADSP_LIBRARY_PATH` to its own native library directory (the libraries must
   be extracted to real files, hence `android:extractNativeLibs="true"` in the probe manifest);
3. the HTP backend loads the skeleton onto the cDSP over fastrpc and exposes a QNN device to the app.

The probe now implements steps 1-2 and the first half of 3: it dlopens `libQnnHtp.so` from the APK, loads the v81
transport stub, and calls `QnnInterface_getProviders`. Verdicts it reports:

- `NEEDS_QNN_LIBS` — no QNN files were packaged (the current state of this checkout: QAIRT is Qualcomm-licensed and is
  not committed);
- `QNN_BUNDLE_INCOMPLETE` — files are there but `libQnnHtp.so` did not load;
- `QNN_LOADED_NO_PROVIDER` — the runtime loaded but returned no backend;
- `QNN_PROVIDER_LOADED` — the HTP provider is reachable in-process; the next step is `QnnDevice_create` and an
  inference, which needs the SDK headers.

The NNAPI and `/vendor` checks stay in the report as diagnostics, explicitly marked as "not the verdict".

## Run of the corrected probe (2026-12-08, no QAIRT files supplied)

```
native_lib_dir=/data/app/~~u_V7hde2J8UWNRyDagnENA==/com.cyport.android.npuprobe-c8E3sy1yNYo9PUfKLWysew==/lib/arm64
ADSP_LIBRARY_PATH=/data/app/~~u_V7hde2J8UWNRyDagnENA==/com.cyport.android.npuprobe-c8E3sy1yNYo9PUfKLWysew==/lib/arm64
bundled libQnnHtp.so=MISSING
bundled libQnnSystem.so=MISSING
bundled libQnnHtpV81Stub.so=MISSING
bundled libQnnHtpV81Skel.so=MISSING
dlopen bundled libQnnHtp.so=FAIL dlopen failed: library "libQnnHtp.so" not found
route_a=NOT_TESTED (the QNN client libraries are not in this APK)
--- diagnostics (not the verdict) ---
nnapi_device_count=1 (rc=0)
nnapi_device[0]=nnapi-reference type=2 feature=1000008
dlopen /vendor/lib64/libSNPE.so=FAIL ... is not accessible for the namespace "clns-10"
node /dev/fastrpc-cdsp readable=1 open(RDWR)=FAIL Permission denied
verdict=NEEDS_QNN_LIBS (put libQnnHtp.so, libQnnSystem.so, libQnnHtpV81Stub.so and libQnnHtpV81Skel.so into
probes/npu_probe/libs/arm64-v8a/ and rebuild)
```

What this run proves about the mechanism: with `extractNativeLibs="true"` the app's native libraries really are on
disk in `nativeLibraryDir`, `ADSP_LIBRARY_PATH` can be pointed at that directory, and `dlopen()` by bare name resolves
from it (the probe's own `libnpuprobe.so` loads that way). The only missing piece is the four QAIRT files.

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

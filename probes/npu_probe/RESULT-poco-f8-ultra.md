# NPU probe result — POCO F8 Ultra (25102PCBEG), HyperOS 4.0 / Android 17

Measured with `build_and_run.py` on 2026-12-07, app package `com.cyport.android.npuprobe`, ordinary app UID, no root,
no vendor SDK installed, SELinux enforcing.

```
sdk=37
device=Xiaomi 25102PCBEG
soc=QTI SM8850
nnapi_device_count=1 (rc=0)
nnapi_device[0]=nnapi-reference type=2 feature=1000008
dlopen libQnnHtp.so=FAIL dlopen failed: library "libQnnHtp.so" not found
dlopen libQnnHtpV81Stub.so=FAIL dlopen failed: library "libQnnHtpV81Stub.so" not found
dlopen libSNPE.so=FAIL dlopen failed: library "libSNPE.so" not found
dlopen libcdsprpc.so=FAIL dlopen failed: library "libcdsprpc.so" not found
dlopen /vendor/lib64/libSNPE.so=FAIL ... is not accessible for the namespace "clns-10"
file /vendor/lib64/libSNPE.so readable=1
file /vendor/lib/rfsa/adsp/libSnpeHtpV81Skel.so readable=1
file /odm/lib/rfsa/adsp/libSnpeHtpV81Skel.so readable=1
file /system_ext/lib64/litert/libQnnHtpV75Skel.so readable=1
node /dev/fastrpc-cdsp readable=1 open(RDWR)=FAIL Permission denied
node /dev/fastrpc-adsp readable=0 (no access at all)
node /dev/fastrpc-cdsp-secure readable=0 (no access at all)
verdict=BLOCKED
```

## What it means

- **NNAPI is not a route.** The framework exposes exactly one device, `nnapi-reference` (type 2 = CPU). There is no
  vendor NPU accelerator for an app to use, so NNAPI cannot offload anything to the Hexagon on this build.
- **The vendor stack exists but is out of reach.** SNPE (`/vendor/lib64/libSNPE.so`) and the HTP v81 DSP skeleton
  (`/vendor/lib/rfsa/adsp/libSnpeHtpV81Skel.so`) are on the phone and world-readable, but an app cannot load them:
  the sonames are not in the app's search path, and the absolute path is refused by the dynamic-linker namespace
  (`clns-10`). QNN (`libQnnHtp.so`) is not on the phone at all.
- **The DSP device node is denied.** `/dev/fastrpc-cdsp` is readable but `open(O_RDWR)` returns `EACCES` for the app
  UID; the adsp and secure nodes are not readable at all. Even with the libraries loadable, the DSP channel is closed
  by SELinux / device permissions.

## Consequence for the spec

The NPU pillar of issue #4 is **closed with evidence, before any QNN SDK, model or runtime code was needed**. The gate
was not about latency or quality: a normal sideloaded app on this retail HyperOS build cannot reach the Hexagon at all.
Only a system-signed/privileged app, a vendor allow-list entry, or root could change that, and all three are outside
this project's scope.

The probe stays in the tree: rerun it after a HyperOS update (it takes seconds) — if a future build exposes an NNAPI
accelerator or opens the fastrpc node, the NPU work in the spec becomes worth revisiting.

# QNN client libraries (QAIRT SDK) go here

Not committed: Qualcomm-licensed. The probe packages whatever `*.so` sits in this directory into the APK and points
`ADSP_LIBRARY_PATH` at it, which is the supported way to reach the Hexagon from an ordinary app.

Expected files for POCO F8 Ultra (SM8850, Hexagon v81):

- `libQnnHtp.so` — the HTP backend
- `libQnnSystem.so` — the system interface
- `libQnnHtpV81Stub.so` — the ARM-side transport stub
- `libQnnHtpV81Skel.so` — the DSP skeleton (must be **signed** for production mode)

Then: `python3 probes/npu_probe/build_and_run.py`

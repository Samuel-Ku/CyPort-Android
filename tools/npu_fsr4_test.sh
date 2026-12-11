#!/usr/bin/env bash
# End-to-end FSR4 preparation and test on the phone's HTP.
#
#   tools/npu_fsr4_test.sh [--build] [serial] [iters]
#
# --build    (re)build the daemon with the NDK before pushing.
#
# Pushes the quantized model library, the QNN runtime, qnn-net-run and the frame-bridge daemon, then:
#   1. qnn-net-run measures plain inference latency on the HTP;
#   2. the daemon --client measures the same work through the socket + dmabuf bridge (the number that matters
#      for the port).
#
# Prerequisites (host, all gitignored): work/artifacts/modellib/aarch64-android/libfsr4_model.so,
# work/qairt-full/2.53.40.261203 (QAIRT Community Edition), the Android NDK.
set -eu
SERIAL_DEFAULT="${ADB_SERIAL:-adb-a36efb5a-3IvuCI._adb-tls-connect._tcp}"
BUILD=0
if [ "${1:-}" = "--build" ]; then BUILD=1; shift; fi
SERIAL="${1:-${SERIAL_DEFAULT}}"
ITERS="${2:-20}"
ADB="adb -s ${SERIAL}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ROOT}/work/qairt-full/2.53.40.261203"
LIB="${ROOT}/work/artifacts/modellib/aarch64-android/libfsr4_model.so"
NDK="${NDK:-/home/stealth/src/CyPort-Android/.deps/android-sdk/ndk/26.3.11579264}"
DST=/data/local/tmp/fsr4

if [ "$BUILD" = "1" ]; then
  "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang++" -std=c++17 -O2 -fPIE -pie \
    "${ROOT}/tools/npu_daemon/npu_daemon.cpp" -o "${ROOT}/work/artifacts/npu_daemon" \
    -I "${SDK}/include/QNN" -I "${SDK}/include/QNN/HTP" -landroid -llog -ldl -static-libstdc++
fi

"$ADB" shell "mkdir -p ${DST}"
for f in bin/aarch64-android/qnn-net-run bin/aarch64-android/qnn-throughput-net-run; do
  "$ADB" push "${SDK}/$f" "${DST}/" >/dev/null
done
for l in libQairtHtp.so libQairtHtpPrepare.so libQairtHtpBackendExtensions.so libQairtHtpV81Skel.so libQairtHtpV81Stub.so; do
  [ -f "${SDK}/lib/aarch64-android/${l}" ] && "$ADB" push "${SDK}/lib/aarch64-android/${l}" "${DST}/" >/dev/null || true
done
"$ADB" push "${LIB}" "${DST}/" >/dev/null
[ -f "${ROOT}/work/artifacts/npu_daemon" ] && "$ADB" push "${ROOT}/work/artifacts/npu_daemon" "${DST}/" >/dev/null || true

# Input: int8 NHWC [1,540,960,16] = 8,294,400 bytes. The real tensor comes from the GPU feature pass; a structured
# checkerboard in int8 range is enough to exercise every channel for a latency measurement.
"${ROOT}/work/qairt-venv/bin/python" - "${ROOT}/work/artifacts/fsr4_in.raw" <<'PY'
import sys, numpy as np
p = sys.argv[1]
h, w, c = 540, 960, 16
yy, xx = np.mgrid[0:h, 0:w]
base = ((xx // 7 + yy // 5) % 2) * 120 - 60
x = np.zeros((h, w, c), np.int8)
for ch in range(c):
    x[:, :, ch] = np.clip(base + ch * 4, -128, 127).astype(np.int8)
x.tofile(p)
PY
"$ADB" push "${ROOT}/work/artifacts/fsr4_in.raw" "${DST}/in_00.raw" >/dev/null
"$ADB" shell "echo ${DST}/in_00.raw > ${DST}/input_list.txt"

echo "=== 1. qnn-net-run (plain inference) ==="
"$ADB" shell "cd ${DST} && chmod 755 qnn-net-run qnn-throughput-net-run npu_daemon 2>/dev/null; \
  LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD ./qnn-net-run --backend libQairtHtp.so \
    --model libfsr4_model.so --input_list input_list.txt --output_dir out --num_inferences ${ITERS} 2>&1 | tail -20"

if "$ADB" shell "test -x ${DST}/npu_daemon" 2>/dev/null; then
  echo "=== 2. daemon bridge (socket + dmabuf, the port's path) ==="
  "$ADB" shell "pkill -f npu_daemon 2>/dev/null; cd ${DST} && (LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD ./npu_daemon --serve > daemon.log 2>&1 &)"
  sleep 8
  "$ADB" shell "cd ${DST} && LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD ./npu_daemon --client ${ITERS} 2>&1 | tail -6"
  "$ADB" shell "tail -6 ${DST}/daemon.log 2>/dev/null; pkill -f npu_daemon 2>/dev/null || true"
fi

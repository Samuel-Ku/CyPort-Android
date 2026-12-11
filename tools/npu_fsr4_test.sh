#!/usr/bin/env bash
# Test the FSR4 A8 model on the phone's HTP: push the model library and the tools, run qnn-net-run, report latency.
#
# Prerequisites (all on this host, gitignored):
#   work/artifacts/modellib/aarch64-android/libfsr4_model.so   (qnn-model-lib-generator)
#   work/qairt-full/2.53.40.261203                            (QAIRT Community Edition)
#
#   tools/npu_fsr4_test.sh [serial] [iters]
set -eu
SERIAL="${1:-${ADB_SERIAL:-adb-a36efb5a-3IvuCI._adb-tls-connect._tcp}}"
ITERS="${2:-20}"
ADB="adb -s ${SERIAL}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ROOT}/work/qairt-full/2.53.40.261203"
LIB="${ROOT}/work/artifacts/modellib/aarch64-android/libfsr4_model.so"
DST=/data/local/tmp/fsr4

"$ADB" shell "mkdir -p ${DST}"
"$ADB" push "${SDK}/bin/aarch64-android/qnn-net-run" "${DST}/" >/dev/null
"$ADB" push "${SDK}/bin/aarch64-android/qnn-throughput-net-run" "${DST}/" >/dev/null
for l in libQairtHtp.so libQairtHtpPrepare.so libQairtHtpBackendExtensions.so libQnnSystem.so \
         libQnnHtpNetRunExtensions.so libQairtHtpV81Skel.so libQairtHtpV81Stub.so libQairtHtpV81Stub.so; do
  [ -f "${SDK}/lib/aarch64-android/${l}" ] && "$ADB" push "${SDK}/lib/aarch64-android/${l}" "${DST}/" >/dev/null || true
done
"$ADB" push "${LIB}" "${DST}/" >/dev/null

# Input: int8 NHWC [1,540,960,16] = 8,294,400 bytes. The network normalises internally; a mid-gray ramp is enough
# for a latency measurement (the 16 channels are the fused feature tensor, values are signed int8).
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
print(f"wrote {p}: {x.size} bytes")
PY
"$ADB" push "${ROOT}/work/artifacts/fsr4_in.raw" "${DST}/in_00.raw" >/dev/null
"$ADB" shell "echo ${DST}/in_00.raw > ${DST}/input_list.txt"

"$ADB" shell "cd ${DST} && chmod 755 qnn-net-run qnn-throughput-net-run && \
  LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD ./qnn-net-run --backend libQairtHtp.so \
    --model libfsr4_model.so --input_list input_list.txt --output_dir out --num_inferences ${ITERS} 2>&1 | tail -25"
echo "--- output files ---"
"$ADB" shell "ls -la ${DST}/out 2>/dev/null | tail -4"

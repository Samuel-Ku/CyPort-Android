#!/usr/bin/env bash
# End-to-end FSR4-on-HTP measurement on the phone.
#
#   tools/npu_fsr4_test.sh [--arm 720|1080] [--corner 0x60] [serial] [frames]
#
# 1. pushes the classic QAIRT 2.53 set (the Community Edition has no DSP skel, the earlier partial staging does),
#    the daemon and the model library;
# 2. builds the HTP context binary with the vtcm/O3 graph config (tools/npu_fsr4_prepare_context.sh);
# 3. measures: --bench (host buffers) and the bridge round trip through the daemon (zero-copy AHB dmabufs).
#
# Measured on the POCO F8 Ultra (SM8850, HTP v81), corner 0x60: 720p arm 4.9 ms bench / 4.7 ms bridge,
# 1080p arm 11.1 ms / 10.5 ms.
set -eu
ARM=1080; CORNER=0x60
while [ $# -gt 0 ]; do
  case "$1" in
    --arm) ARM="$2"; shift 2;;
    --corner) CORNER="$2"; shift 2;;
    *) break;;
  esac
done
SERIAL="${1:-${ADB_SERIAL:-192.168.1.13:5555}}"
FRAMES="${2:-100}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OLD="${ROOT}/work/qairt"
DST=/data/local/tmp/fsr4old
if [ "$ARM" = "720" ]; then
  MODEL_LIB="${ROOT}/work/artifacts/modellib720/aarch64-android/libfsr4_model_720.so"; BIN=fsr4_720.bin
else
  MODEL_LIB="${ROOT}/work/artifacts/modellib/aarch64-android/libfsr4_model.so"; BIN=fsr4_ctx.bin
fi
adb_s() { adb -s "${SERIAL}" "$@"; }

"${ROOT}/tools/npu_fsr4_prepare_context.sh" --arm "${ARM}" "${SERIAL}" >/dev/null
adb_s push "${OLD}/bin/qnn-net-run" "${DST}/" >/dev/null
adb_s push "${ROOT}/work/artifacts/npu_daemon" "${DST}/" >/dev/null
CTX="${DST}/ctx_${ARM}/${BIN}.bin"

echo "=== 1. npu-only (host buffers, ${FRAMES} frames) ==="
adb_s shell "cd ${DST} && chmod 755 npu_daemon && LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD \
  ./npu_daemon --bench ${FRAMES} --arm ${ARM} --corner ${CORNER} --context ${CTX} 2>&1 | grep -E 'HTP vote|npu-only'"

echo "=== 2. bridge round trip (zero-copy dmabuf, ${FRAMES} frames) ==="
adb_s shell "pkill -f npu_daemon; sleep 1" >/dev/null 2>&1 || true
adb_s shell "cd ${DST} && nohup env LD_LIBRARY_PATH=${DST} ADSP_LIBRARY_PATH=${DST} ./npu_daemon --serve --arm ${ARM} \
  --corner ${CORNER} --context ${CTX} > ${DST}/daemon.log 2>&1 &"
sleep 9
adb_s shell "cd ${DST} && LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD ./npu_daemon --client ${FRAMES} --arm ${ARM} 2>&1 | tail -2"

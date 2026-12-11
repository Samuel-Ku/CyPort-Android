#!/usr/bin/env bash
# Build the HTP context binary for an FSR4 arm ON THE DEVICE.
#
# The context binary is what the bridge daemon loads (the composed model reports every intermediate tensor as a graph
# output, which is unusable for a per-frame bridge; the binary keeps exactly the two outputs). The graph config is
# essential: vtcm_mb 8 + O 3 cut inference from 81 ms to 34 ms on the 1080p arm, and the power vote in the daemon
# takes the 720p arm from 13 ms to 4.7 ms.
#
#   tools/npu_fsr4_prepare_context.sh [--arm 720|1080] [serial]
#
# Requires the classic QAIRT 2.53 set on the device (the Community Edition ships no DSP skel; the earlier partial
# staging does) - see tools/npu_fsr4_test.sh.
set -eu
ARM=1080
if [ "${1:-}" = "--arm" ]; then ARM="${2:-1080}"; shift 2; fi
SERIAL="${1:-${ADB_SERIAL:-192.168.1.13:5555}}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ROOT}/work/qairt-full/2.53.40.261203"
OLD="${ROOT}/work/qairt"          # the 2.53.0 staging with the V81 skel
DST=/data/local/tmp/fsr4old
if [ "$ARM" = "720" ]; then
  MODEL_LIB="${ROOT}/work/artifacts/modellib720/aarch64-android/libfsr4_model_720.so"
  GRAPH=fsr4_model_720; BIN=fsr4_720.bin
else
  MODEL_LIB="${ROOT}/work/artifacts/modellib/aarch64-android/libfsr4_model.so"
  GRAPH=fsr4_model; BIN=fsr4_ctx.bin
fi
adb_s() { adb -s "${SERIAL}" "$@"; }

adb_s shell "mkdir -p ${DST}"
adb_s push "${OLD}/bin/qnn-context-binary-generator" "${DST}/" >/dev/null
adb_s push "${MODEL_LIB}" "${DST}/" >/dev/null
for l in libQnnHtp.so libQnnHtpV81Skel.so libQnnHtpV81Stub.so libQnnHtpNetRunExtensions.so libQnnSystem.so libcdsprpc.so; do
  adb_s push "${OLD}/lib/${l}" "${DST}/" >/dev/null
done
# The graph config: VTCM and the HTP compiler's optimisation level. The devices/context sections are rejected by this
# backend version (finalize failure), the graphs section alone is what matters.
printf '{"graphs":[{"graph_names":["%s"],"vtcm_mb":8,"O":3}]}\n' "${GRAPH}" > /tmp/htp_cfg.json
printf '{"backend_extensions":{"shared_library_path":"libQnnHtpNetRunExtensions.so","config_file_path":"%s/htp_cfg.json"}}\n' "${DST}" > /tmp/gen_cfg.json
adb_s push /tmp/htp_cfg.json "${DST}/" >/dev/null
adb_s push /tmp/gen_cfg.json "${DST}/" >/dev/null
adb_s shell "cd ${DST} && rm -rf ctx_${ARM} && mkdir -p ctx_${ARM} && \
  LD_LIBRARY_PATH=\$PWD ADSP_LIBRARY_PATH=\$PWD ./qnn-context-binary-generator --backend=libQnnHtp.so \
    --model=$(basename "${MODEL_LIB}") --binary_file=${BIN} --output_dir=${DST}/ctx_${ARM} \
    --config_file=${DST}/gen_cfg.json 2>&1 | tail -3; ls -la ${DST}/ctx_${ARM}/"

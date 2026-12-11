#!/usr/bin/env bash
# Build the HTP v81 context binary for the FSR4 A8 model, on the phone.
#
# Offline host preparation is not possible with the Community Edition (it ships no x86_64 HTP backend), so the
# aarch64 qairt-dlc-prepare runs on the device, exactly as the reference project does it.
#
#   tools/npu_context_prepare.sh [serial]
#
# Prerequisites: work/artifacts/fsr4_a8.dlc produced by
#   qairt-quantizer --input_dlc fsr4_f16.dlc --output_dlc fsr4_a8.dlc --act_bitwidth 8 --weights_bitwidth 8 \
#     --bias_bitwidth 32 --act_quantizer_calibration min-max --act_quantizer_schema symmetric \
#     --param_quantizer_calibration min-max --param_quantizer_schema symmetric --input_list calib/calib_list.txt
# and the SDK at work/qairt-full/2.53.40.261203.
set -eu
SERIAL="${1:-${ADB_SERIAL:-adb-a36efb5a-3IvuCI._adb-tls-connect._tcp}}"
ADB="adb -s ${SERIAL}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ROOT}/work/qairt-full/2.53.40.261203"
DST=/data/local/tmp/qairt

"$ADB" shell "mkdir -p ${DST}"
"$ADB" push "${SDK}/bin/aarch64-android/qairt-dlc-prepare" "${DST}/" >/dev/null
"$ADB" push "${SDK}/bin/aarch64-android/qnn-context-binary-generator" "${DST}/" >/dev/null
"$ADB" push "${SDK}/lib/aarch64-android/libQairtHtp.so" "${DST}/" >/dev/null
"$ADB" push "${SDK}/lib/aarch64-android/libQairtHtpPrepare.so" "${DST}/" >/dev/null
"$ADB" push "${SDK}/lib/aarch64-android/libQairtHtpBackendExtensions.so" "${DST}/" >/dev/null
"$ADB" push "${ROOT}/work/artifacts/fsr4_a8.dlc" "${DST}/" >/dev/null
"$ADB" push "${ROOT}/work/fsr4-model/wrapper.json" "${DST}/" >/dev/null

"$ADB" shell "cd ${DST} && chmod 755 qairt-dlc-prepare qnn-context-binary-generator && rm -rf v bin_cfnhwc.bin && \
  LD_LIBRARY_PATH=\$PWD ./qairt-dlc-prepare --input_dlc fsr4_a8.dlc --backend libQairtHtp.so \
    --config_file wrapper.json --binary_file bin_cfnhwc.bin --output_dir v 2>&1 | tail -20"
"$ADB" shell "ls -la ${DST}/v ${DST}/bin_cfnhwc.bin 2>/dev/null | tail -6"

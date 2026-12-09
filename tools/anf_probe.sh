#!/usr/bin/env bash
# Builds and runs the Adreno Neural Fusion support probe on the phone.
#
# The probe answers one question that no document can: does this device support Qualcomm's neural super resolution and
# frame generation? ANF's README names "Snapdragon 8 Elite Gen 6 and higher" and this phone is Gen 5, but the runtime
# check (IsTechniqueSupported) is the authority - and the probe also prints the exact Vulkan extensions and queue flags
# the techniques would require, which is what an integration would have to satisfy.
#
# Usage: tools/anf_probe.sh [serial]
set -eu
SERIAL="${1:-192.168.2.233:5555}"
NDK="${NDK:-/home/stealth/src/CyPort-Android/.deps/android-sdk/ndk/26.3.11579264/toolchains/llvm/prebuilt/linux-x86_64/bin}"
SDK_DIR="${SDK_DIR:-/tmp/anf}"
ADB="adb -s ${SERIAL}"
export MSYS_NO_PATHCONV=1

if [ ! -f "$SDK_DIR/lib/arm64-v8a/libanf.so" ]; then
  echo ">> fetching the ANF SDK (public, BSD-3 headers + QTI binary license)"
  rm -rf "$SDK_DIR"
  git clone --depth 1 https://github.com/SnapdragonGameStudios/adreno-neural-fusion.git "$SDK_DIR"
fi

echo ">> building the probe"
"$NDK/aarch64-linux-android34-clang++" -std=c++17 -O2 \
  probes/anf_probe/anf_probe.cpp -o /tmp/anf_probe -I"$SDK_DIR/public" -lvulkan -ldl -static-libstdc++

$ADB get-state >/dev/null 2>&1 || { echo "device ${SERIAL} is not connected"; exit 1; }
echo ">> pushing and running"
$ADB shell mkdir -p /data/local/tmp/anf >/dev/null 2>&1 || true
$ADB push /tmp/anf_probe "$SDK_DIR/lib/arm64-v8a/libanf.so" /data/local/tmp/anf/ >/dev/null
$ADB shell "cd /data/local/tmp/anf && chmod 755 ./anf_probe libanf.so && ./anf_probe ./libanf.so" \
  | tee /tmp/anf_probe_$(date +%H%M%S).log

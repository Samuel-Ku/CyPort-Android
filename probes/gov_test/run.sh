#!/usr/bin/env bash
# Host harness for the thermal/frame-time governor: the real thermal_governor.cpp runs against stub logger, ADPF and
# upscaler hooks, with the test driving time and inputs by hand. No device, no Vulkan, one second to run.
#
# What it proves: the state machine keeps the frame-time floor (a slow frame on a cool device downgrades quality), gives
# quality back only when the device is cool AND the frame time is comfortable, never switches inside the cooldown, and
# still reacts to heat alone.
#
# Usage: probes/gov_test/run.sh
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
WORK=/tmp/cyport_gov_test
rm -rf "$WORK"
mkdir -p "$WORK/runtime/graphics/metal" "$WORK/runtime/graphics/vulkan" "$WORK/runtime/core"
cp "$ROOT/runtime/graphics/metal/thermal_governor.cpp" "$ROOT/runtime/graphics/metal/thermal_governor.hpp" \
   "$WORK/runtime/graphics/metal/"
cp "$ROOT/probes/gov_test/test_main.cpp" "$WORK/"

cat > "$WORK/runtime/core/logger.hpp" <<'STUB'
#pragma once
#include <cstdio>
#define CYP_LOGI(tag, ...) (::printf("[%s] ", tag), ::printf(__VA_ARGS__), ::printf("\n"))
#define CYP_LOGW(tag, ...) CYP_LOGI(tag, __VA_ARGS__)
#define CYP_LOGE(tag, ...) CYP_LOGI(tag, __VA_ARGS__)
STUB
cat > "$WORK/runtime/graphics/vulkan/perf_hint.hpp" <<'STUB'
#pragma once
namespace cyport::gfx::vulkan::perf_hint {
extern float g_test_headroom;
inline float thermal_headroom() { return g_test_headroom; }
}
namespace vk = ::cyport::gfx::vulkan;
STUB
cat > "$WORK/runtime/graphics/metal/metal_api.hpp" <<'STUB'
#pragma once
#include <cstdint>
#include "../vulkan/perf_hint.hpp"
namespace cyport::gfx::metal {
struct MtlfxUpscaleState { uint32_t chosen = 0; };
inline uint32_t g_test_chosen = 0;
inline void get_mtlfx_upscale_state(MtlfxUpscaleState& s) { s.chosen = g_test_chosen; }
inline void set_mtlfx_upscaler(uint32_t v) { g_test_chosen = v; }
}
STUB

echo ">> building the harness"
g++ -std=c++20 -O1 -I"$WORK" "$WORK/test_main.cpp" -o "$WORK/govtest"
echo ">> running"
"$WORK/govtest"

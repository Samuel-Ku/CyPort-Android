#!/usr/bin/env bash
# Lightweight host checks for the 018 batch (no device, no APK build): governor
# state machine, MV-calibration mirror, FSR4 descriptor layout + pool budget,
# embedded-SPIR-V freshness, and daemon syntax. The heavy Android whole-tree
# syntax/link checks stay manual (tools/build_apk.py; see work/astra-ember/028).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

echo "== governor harness =="
probes/gov_test/run.sh | tail -1

echo "== MV calibration mirror (025) =="
python3 probes/npu_probe/mv_calibration_test.py | tail -1

echo "== FSR4 descriptor layout + pool budget (023) =="
python3 probes/npu_probe/fsr4_layout_check.py --self-test
python3 probes/npu_probe/fsr4_layout_check.py | tail -1

echo "== 018 matrix reader self-test =="
python3 probes/npu_probe/matrix018_check.py --self-test
python3 probes/npu_probe/matrix018_check.py probes/npu_probe/fixtures/sample018.txt > /tmp/matrix018_fixture.out
grep -q "BRIDGE_LIMITED" /tmp/matrix018_fixture.out
grep -q "FRESHNESS_OK" /tmp/matrix018_fixture.out
grep -q "dominant=feature" /tmp/matrix018_fixture.out
grep -q "available for a rewrite" /tmp/matrix018_fixture.out
echo "matrix fixture OK"

echo "== embedded SPIR-V freshness (fsr4 shaders) =="
python3 tools/shaders_rebuild.py --check fsr4_features_tex fsr4_post fsr4_rcas \
    fsr4_present fsr4_present16 fsr4_stamp fsr4_post_lite fsr4_rcas_direct fsr4_rcas_direct16 fsr4_post_compact fsr4_mvstats

NDK_CLANG="${NDK_CLANG:-/home/stealth/src/CyPort-Android/.deps/android-sdk/ndk/26.3.11579264/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang++}"
if [ -x "$NDK_CLANG" ]; then
    echo "== daemon link (NDK clang++) =="
    "$NDK_CLANG" -O2 -std=c++17 -o /tmp/npu_daemon_hostcheck tools/npu_daemon/npu_daemon.cpp -I work/qairt/include -landroid -ldl -llog
    echo "daemon link OK"
else
    echo "== daemon syntax SKIPPED (NDK clang++ not found at $NDK_CLANG) =="
fi
echo "== zero-copy spike shape (host, 042 phase B) =="
cc -O2 -Wall -Wextra -o /tmp/zc_spike_hostcheck probes/npu_probe/zerocopy_spike_host.c && /tmp/zc_spike_hostcheck
if [ -x "$NDK_CLANG" ]; then
    echo "== zero-copy daemon stub syntax (NDK, 030 transport revision) =="
    "$NDK_CLANG" -fsyntax-only -std=c++20 -I work/qairt/include probes/npu_probe/zerocopy_daemon_stub.cpp
    echo "stub syntax OK"
fi
echo "== M1 per-pool parser self-test (041 buffer-burst legs) =="
python3 probes/npu_probe/m1_pool_parse.py --self-test
echo "== compile-budget scheduler policy (049, spec pipeline budgeting) =="
c++ -std=c++20 -Wall -Wextra -I probes/npu_probe -o /tmp/compile_budget_hostcheck \
    probes/npu_probe/compile_budget_test.cpp && /tmp/compile_budget_hostcheck
echo "== texture-pool guard policy (050, spec pool discipline) =="
c++ -std=c++20 -Wall -Wextra -I probes/npu_probe -o /tmp/pool_guard_hostcheck \
    probes/npu_probe/pool_guard_test.cpp && /tmp/pool_guard_hostcheck
echo "== device-tier selection policy (053, spec preset tiers) =="
c++ -std=c++20 -Wall -Wextra -I probes/npu_probe -o /tmp/device_tier_hostcheck \
    probes/npu_probe/device_tier_test.cpp && /tmp/device_tier_hostcheck
echo "== FG gate policy (056, spec frame-generation gating) =="
c++ -std=c++20 -Wall -Wextra -I probes/npu_probe -o /tmp/fg_gate_hostcheck \
    probes/npu_probe/fg_gate_test.cpp && /tmp/fg_gate_hostcheck
echo "== thermal ladder policy (057, spec governor step-down) =="
c++ -std=c++20 -Wall -Wextra -I probes/npu_probe -o /tmp/thermal_ladder_hostcheck \
    probes/npu_probe/thermal_ladder_test.cpp && /tmp/thermal_ladder_hostcheck

echo "HOST CHECKS: PASS"

#!/usr/bin/env bash
# One device cycle: build + install + markers + launch + wait for the log lines.
#
# This session repeated the same eight calls ~75 times (build, install, force-stop, write markers, start the
# launcher, tap START, sleep, grep logcat), and the build tool already has an --install flag that was never used.
# One command replaces the sequence and polls the log instead of sleeping a fixed minute.
#
#   tools/device_cycle.sh                       # build, install, launch with the current markers, print FSR4 lines
#   tools/device_cycle.sh --no-build            # just install the APK that is already built and relaunch
#   tools/device_cycle.sh --upscaler fsr4 --selftest --wait 90
#   tools/device_cycle.sh --serial 192.168.1.13:5555 --grep 'FSR4|Frame pacing'
#
# Exit: 0 when the wait pattern appeared, 1 when it timed out (the collected log is printed either way).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SERIAL="${ADB_SERIAL:-192.168.1.13:5555}"
BUILD=1
UPSCALER=""
SELFTEST=0
WAIT=90
GREP='FSR4|MTLFX FSR4|Frame pacing|FSR4 chosen'
TAP_X=600
TAP_Y=1254
GAMES=/storage/emulated/0/Download/games

while [ $# -gt 0 ]; do
  case "$1" in
    --no-build) BUILD=0; shift;;
    --serial) SERIAL="$2"; shift 2;;
    --upscaler) UPSCALER="$2"; shift 2;;
    --selftest) SELFTEST=1; shift;;
    --wait) WAIT="$2"; shift 2;;
    --grep) GREP="$2"; shift 2;;
    *) echo "unknown option $1" >&2; exit 2;;
  esac
done
adb_s() { adb -s "${SERIAL}" "$@"; }

if [ "$BUILD" = "1" ]; then
  # --install is part of the build tool: a separate adb install is a second round trip.
  CYPORT_DEPS_DIR=/home/stealth/src/CyPort-Android/.deps \
    python3 "${ROOT}/tools/build_apk.py" --ludashi --ludashi-package com.cyport.android.test --install || exit 1
else
  adb_s install -r "${ROOT}/work/CyPort-Android.apk" | tail -1
fi

adb_s shell "am force-stop com.cyport.android; sleep 1"
[ -n "$UPSCALER" ] && adb_s shell "echo -n '${UPSCALER}' > ${GAMES}/cyport_upscaler"
if [ "$SELFTEST" = "1" ]; then
  adb_s shell "touch ${GAMES}/cyport_fsr4_selftest"
else
  adb_s shell "rm -f ${GAMES}/cyport_fsr4_selftest"
fi
adb_s logcat -c
adb_s shell "am start -n com.cyport.android/.MainActivity" >/dev/null
sleep 6
adb_s shell "input tap ${TAP_X} ${TAP_Y}" >/dev/null

# Poll the log instead of sleeping the whole budget: the first matching line usually lands within ~20 s.
deadline=$((SECONDS + WAIT))
found=0
while [ $SECONDS -lt $deadline ]; do
  sleep 10
  if adb_s logcat -d 2>/dev/null | grep -qE "$GREP"; then
    found=1
    break
  fi
done
echo "=== log (${GREP}) ==="
adb_s logcat -d 2>/dev/null | grep -E "$GREP" | tail -12 | cut -c1-220
[ "$found" = "1" ] || { echo "pattern not seen within ${WAIT}s" >&2; exit 1; }

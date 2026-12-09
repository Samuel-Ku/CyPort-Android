#!/usr/bin/env bash
# NPU upscaler trial on a connected device, one command for all three DSP process domains.
#
# The QAIRT SDK ships only an unsigned skel, so whether the cDSP accepts it from an untrusted app is the open question;
# this runs the three variants (unsigned app-dir skel, signed process domain, driver's system skel) and prints the NPU
# lines of each, so one flash of the phone answers the whole question.
#
# Usage: tools/npu_trial.sh [serial] [variant...]
#   variant: unsigned | signed | system   (default: all three)
set -u
SERIAL="${1:-192.168.2.233:5555}"
shift || true
VARIANTS=("$@")
[ ${#VARIANTS[@]} -eq 0 ] && VARIANTS=(unsigned signed system)

APK="${APK:-work/CyPort-Android-ludashi.apk}"
PKG="${PKG:-com.cyport.android.test}"
MARKER_DIR="${MARKER_DIR:-/storage/emulated/0/Download/games}"
ADB="adb -s ${SERIAL}"
export MSYS_NO_PATHCONV=1

command -v adb >/dev/null || { echo "adb is not on PATH"; exit 1; }
$ADB get-state >/dev/null 2>&1 || { echo "device ${SERIAL} is not connected: adb connect ${SERIAL}"; exit 1; }
[ -f "$APK" ] || { echo "APK not found: $APK (build with --npu-sdk first)"; exit 1; }

echo ">> installing $(basename "$APK")"
$ADB install -r "$APK" | tail -1

for variant in "${VARIANTS[@]}"; do
  echo
  echo "================ variant: ${variant} ================"
  printf 'npu %s\n' "$variant" | tr -d '\n' > /tmp/npu_marker
  $ADB shell "printf 'npu %s' '${variant}' > ${MARKER_DIR}/cyport_upscaler"
  $ADB shell "printf '0' > ${MARKER_DIR}/cyport_thermal_gov"
  $ADB shell input keyevent KEYCODE_WAKEUP
  $ADB shell am force-stop "$PKG"
  $ADB logcat -c
  $ADB shell monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
  sleep 8
  # Find START from the UI dump rather than assuming its position (the launcher layout moves between builds).
  $ADB shell uiautomator dump /sdcard/npu_ui.xml >/dev/null 2>&1
  BOUNDS=$($ADB shell "grep -oE 'text=\"START\"[^>]*bounds=\"[^\"]+\"' /sdcard/npu_ui.xml" 2>/dev/null |
           grep -oE '\[[0-9]+,[0-9]+\]\[[0-9]+,[0-9]+\]' | head -1)
  if [ -n "${BOUNDS}" ]; then
    X1=$(echo "$BOUNDS" | sed -E 's/\[([0-9]+),.*/\1/')
    Y1=$(echo "$BOUNDS" | sed -E 's/\[[0-9]+,([0-9]+)\].*/\1/')
    X2=$(echo "$BOUNDS" | sed -E 's/.*,([0-9]+)\]/\1/')
    Y2=$(echo "$BOUNDS" | sed -E 's/.*\[([0-9]+)\]$/\1/')
    $ADB shell input tap $(( (X1 + X2) / 2 )) $(( (Y1 + Y2) / 2 )) >/dev/null 2>&1
    echo ">> tapped START at $(( (X1 + X2) / 2 )),$(( (Y1 + Y2) / 2 ))"
  else
    echo ">> START not found in the UI dump: start the game by hand"
  fi
  sleep 40
  $ADB logcat -d > "/tmp/npu_trial_${variant}.log" 2>/dev/null
  echo "-- NPU lines --"
  grep -E "NPU     |NPUPass|AhbImage|MetalFX temporal upscaler|cyport_upscaler" "/tmp/npu_trial_${variant}.log" | tail -12
  echo "-- selinux denials (if any) --"
  grep -oE 'avc:  denied  \{[^}]*\} for +(name|path)="[^"]+"' "/tmp/npu_trial_${variant}.log" | sort -u | head -6
  echo "full log: /tmp/npu_trial_${variant}.log"
done

echo
echo ">> done. Verdict table: which variant printed 'ring: 2 slots' / 'graph retrieved' wins."

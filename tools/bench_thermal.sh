#!/usr/bin/env bash
# Thermal context for a benchmark run (device: POCO F8 Ultra / SM8850).
#
# A Cyberpunk benchmark result is only comparable when the phone is in the same thermal state: the same configuration
# measured 59.55 average on a cool phone and 53.55 while the system reported throttling status 2 (battery 46.6 C,
# CPU cores 84.9-93.5 C). This script records that state next to the result.
#
#   tools/bench_thermal.sh                 # print the current state and the port's last ADPF line
#   tools/bench_thermal.sh --csv FILE      # append a row: time,battery,skin,thermal_status,adpf_line
#   tools/bench_thermal.sh --watch 65      # sample every second for 65 s and print min/max of the battery and the
#                                          # hottest CPU sensor, plus how many samples were throttled
#
# The serial comes from $ADB_SERIAL or the only attached device.

set -u

SERIAL="${ADB_SERIAL:-}"
if [[ -z "$SERIAL" ]]; then
    SERIAL="$(adb devices | awk 'NR>1 && $2=="device" {print $1; exit}')"
fi
if [[ -z "$SERIAL" ]]; then
    echo "no device: set ADB_SERIAL or connect one" >&2
    exit 1
fi
adb_cmd() { adb -s "$SERIAL" "$@"; }

battery_temp() {
    adb_cmd shell 'dumpsys battery 2>/dev/null | grep -m1 temperature' | tr -d '\r' | awk '{print $2/10}'
}

# The hottest CPU sensor the thermal service reports, and the overall thermal status.
thermal_snapshot() {
    adb_cmd shell 'dumpsys thermalservice 2>/dev/null | grep -E "Thermal Status|mName=CPU" | head -12' | tr -d '\r' |
        awk '
            /Thermal Status/ { status=$3 }
            /mName=CPU/ {
                match($0, /mValue=[0-9.]+/); v=substr($0, RSTART+7, RLENGTH-7)+0;
                if (v > cpu) cpu = v
            }
            END { printf "%.1f %.1f %s", cpu, 0, status }
        '
}

skin_temp() {
    adb_cmd shell 'dumpsys thermalservice 2>/dev/null | grep -m1 "mName=skin"' | tr -d '\r' |
        awk '{ match($0, /mValue=[0-9.]+/); print substr($0, RSTART+7, RLENGTH-7)+0 }'
}

adpf_line() {
    adb_cmd logcat -d 2>/dev/null | grep -E "CYP_ADPF|Device state: thermal" | tail -1 | tr -d '\r' |
        sed -E 's/^.*CYP_[A-Z]+ *: //' | cut -c1-140
}

mode="${1:-}"
case "$mode" in
    --csv)
        out="${2:?--csv needs a file}"
        battery="$(battery_temp)"; skin="$(skin_temp)"; status="$(adb_cmd shell 'dumpsys thermalservice 2>/dev/null | grep -m1 "Thermal Status" | tr -d "\r" | awk "{print \$3}"')"
        printf '%s,%s,%s,%s,"%s"\n' "$(date +%H:%M:%S)" "$battery" "$skin" "$status" "$(adpf_line)" >>"$out"
        echo "appended to $out: battery ${battery} C, skin ${skin} C, status ${status}"
        ;;
    --watch)
        secs="${2:-65}"
        hot_batt=0; hot_cpu=0; throttled=0; n=0
        for ((i = 0; i < secs; i++)); do
            b="$(battery_temp)"
            read -r cpu _ status <<<"$(thermal_snapshot)"
            [[ -z "$b" ]] && b=0
            ((n++))
            awk -v a="$b" -v b="$hot_batt" 'BEGIN { exit !(a > b) }' && hot_batt="$b"
            awk -v a="$cpu" -v b="$hot_cpu" 'BEGIN { exit !(a > b) }' && hot_cpu="$cpu"
            [[ "$status" != "0" && -n "$status" ]] && ((throttled++))
            sleep 1
        done
        echo "samples=$n max_battery=${hot_batt}C max_cpu=${hot_cpu}C throttled_samples=${throttled}"
        adpf_line
        ;;
    *)
        echo "battery $(battery_temp) C | skin $(skin_temp) C | $(thermal_snapshot) | $(adpf_line)"
        ;;
esac

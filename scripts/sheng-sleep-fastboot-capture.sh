#!/bin/sh
# sheng-sleep-fastboot-capture.sh -- read-only fastboot capture for sheng deep sleep.
#
# Run this on the HOST machine that has USB access to the tablet in fastboot mode.
# It never flashes, erases, or writes to the device. It records fastboot getvar
# output and (optionally) derives sleep-dtb.json + the staged stress plan from a
# DTB/DTS file you already have locally (firmware package / boot.img / dtb dump).
#
# Usage:
#   sudo sh scripts/sheng-sleep-fastboot-capture.sh
#   sudo sh scripts/sheng-sleep-fastboot-capture.sh --dtb path/to/sheng.dtb
#   sudo sh scripts/sheng-sleep-fastboot-capture.sh --dts path/to/sheng.dts
#   OUT=/tmp/sheng-capture sudo sh scripts/sheng-sleep-fastboot-capture.sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT=${OUT:-$ROOT/reports/fastboot-capture}
mkdir -p "$OUT"

DTB=
DTS=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --dtb) [ "$#" -ge 2 ] || { echo "missing argument for --dtb" >&2; exit 2; }; DTB=$2; shift 2 ;;
        --dts) [ "$#" -ge 2 ] || { echo "missing argument for --dts" >&2; exit 2; }; DTS=$2; shift 2 ;;
        -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

echo "== 1. fastboot device =="
fb=$(fastboot devices -l 2>&1) || true
echo "$fb" | tee "$OUT/fastboot-devices.txt"
if ! echo "$fb" | grep -qi fastboot; then
    echo "ERROR: no fastboot device visible to this shell." >&2
    echo "  Check: lsusb | grep 18d1:d00d ; /dev/bus/usb must exist and be writable." >&2
    echo "  On the host, try running with sudo or install 51-android.rules udev rules." >&2
    exit 1
fi

echo
echo "== 2. fastboot getvar all (read-only) =="
fastboot getvar all 2>&1 | tee "$OUT/getvar-all.txt" || true

echo
echo "== 3. DTB idle-states / TCS =="
if [ -n "$DTB" ] || [ -n "$DTS" ]; then
    if [ -n "$DTB" ]; then
        python3 "$ROOT/scripts/sheng-sleep-dtb-states.py" \
            --dtb "$DTB" --out "$OUT/sleep-dtb.json"
    else
        python3 "$ROOT/scripts/sheng-sleep-dtb-states.py" \
            --dts "$DTS" --out "$OUT/sleep-dtb.json"
    fi
    echo
    echo "== 4. staged sleep plan (C4 -> CL5 -> SS3) =="
    python3 "$ROOT/scripts/sheng-sleep-stress.py" \
        --dtb-report "$OUT/sleep-dtb.json" --plan | tee "$OUT/stress-plan.txt"
    python3 "$ROOT/scripts/sheng-sleep-stress.py" \
        --dtb-report "$OUT/sleep-dtb.json" --out "$OUT/stress-report.md" >/dev/null
else
    cat <<'EOF'
No --dtb / --dts supplied, so sleep-dtb.json was not generated yet.
Once the tablet boots into UniXNU (or via adb/SSH into /proc/device-tree), run:

  python3 scripts/sheng-sleep-dtb-states.py \
      --proc-device-tree /proc/device-tree --out reports/fastboot-capture/sleep-dtb.json
  python3 scripts/sheng-sleep-stress.py \
      --dtb-report reports/fastboot-capture/sleep-dtb.json --plan

Note: fastboot mode cannot run the sleep stress test; it requires a booted
UniXNU system with `sysctl -n kern.sheng.sleep_status` and `pmset sleepnow`.
EOF
fi

echo
echo "Capture saved to: $OUT"

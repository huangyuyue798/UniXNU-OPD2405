#!/usr/bin/env bash
# OPPO Pad 3 (OPD2405) read-only hardware collector - macOS/Linux variant.
# Companion to collect-opd2405.ps1 (Windows). NEVER writes to the device.
set -u
set -o pipefail

STAMP="$(date +%Y%m%d-%H%M%S)"
OUT="${1:-./collected/OPD2405_${STAMP}}"
ADB="${ADB:-adb}"
FASTBOOT="${FASTBOOT:-fastboot}"
TIMEOUT="${TIMEOUT:-30}"
SKIP_PARTITIONS="${SKIP_PARTITIONS:-0}"

mkdir -p "$OUT"/{props,cpu,memory,storage,display,touch,power,audio,wireless,firmware,partitions,dtb,logs}
LOG="$OUT/logs/collect.log"
: > "$LOG"
log()  { printf '[%s] %-7s %s\n' "$(date +%H:%M:%S)" "$1" "${*:2}" | tee -a "$LOG"; }
run()  { # run <label> <relative-path> <adb shell args...>
  local label="$1" rel="$2"; shift 2
  local dest="$OUT/$rel"
  if timeout "${TIMEOUT}" "$ADB" shell "$@" > "$dest" 2>>"$LOG"; then
    log INFO "$label -> $rel ($(wc -c < "$dest") bytes)"
  else
    log WARN "$label FAILED (see log)"
  fi
}

log INFO "=== Device state ==="
"$ADB" devices > "$OUT/logs/adb-devices.txt" 2>&1
online="$(grep -c $'\tdevice$' "$OUT/logs/adb-devices.txt" || true)"
if [ "$online" -eq 0 ]; then log ERROR "No device in 'device' state"; exit 4; fi
SERIAL="$(grep $'\tdevice$' "$OUT/logs/adb-devices.txt" | head -1 | cut -f1)"
log INFO "Using device: $SERIAL"

"$ADB" root > "$OUT/logs/adb-root.txt" 2>&1 || true
log INFO "adb root: $(grep -qiE 'cannot run as root|permission denied' "$OUT/logs/adb-root.txt" && echo 'NOT available' || echo 'available')"

log INFO "=== Properties ==="
run 'getprop-all' 'props/getprop-all.txt' getprop
for p in ro.board.platform ro.soc.model ro.soc.manufacturer ro.build.display.id \
         ro.build.version.release ro.build.version.incremental ro.build.date \
         ro.product.model ro.product.device ro.product.board ro.boot.meminfo \
         ro.boot.hardware ro.hardware ro.zygote ro.treble.enabled; do
  printf '%s=%s\n' "$p" "$("$ADB" shell getprop "$p" 2>/dev/null | tr -d '\r')"
done > "$OUT/props/key-props.txt"

log INFO "=== CPU / memory / storage / display / touch / power / audio / wireless / firmware ==="
run 'cpuinfo'        'cpu/cpuinfo.txt'          cat /proc/cpuinfo
run 'iomem'          'memory/iomem.txt'         cat /proc/iomem
run 'meminfo'        'memory/meminfo.txt'       cat /proc/meminfo
run 'partitions'     'storage/partitions.txt'   cat /proc/partitions
run 'mounts'         'storage/mounts.txt'       cat /proc/mounts
run 'block-by-name'  'storage/block-by-name.txt' ls -l /dev/block/by-name
run 'drm-modes'      'display/drm-modes.txt'    sh -c 'cat /sys/class/drm/card0/*/modes 2>/dev/null; echo ===; cat /sys/class/drm/card0/*/status 2>/dev/null'
run 'wm-size'        'display/wm-size.txt'      sh -c 'wm size; wm density'
run 'dumpsys-display' 'display/dumpsys-display.txt' dumpsys display
run 'getevent'       'touch/getevent.txt'       sh -c 'getevent -il 2>/dev/null | head -200'
run 'input-devices'  'touch/input-devices.txt'  cat /proc/bus/input/devices
run 'power-supply'   'power/power-supply.txt'   sh -c 'for p in /sys/class/power_supply/*; do echo "== $p"; for f in type model_name manufacturer capacity; do echo -n "$f="; cat $p/$f 2>/dev/null; echo; done; done'
run 'asound-cards'   'audio/asound-cards.txt'   cat /proc/asound/cards
run 'firmware-list'  'firmware/firmware-list.txt' sh -c 'find /vendor/firmware /odm/firmware -maxdepth 3 -type f 2>/dev/null | sort'
run 'firmware-key'   'firmware/firmware-key.txt' sh -c 'find /vendor/firmware -iname "*mali*" -o -iname "*csffw*" -o -iname "*connsys*" -o -iname "*nt36532*" -o -iname "*focaltech*" 2>/dev/null | sort'
run 'dtb-nodes'      'dtb/nodes.txt'            sh -c 'ls -l /dev/dtb 2>/dev/null; ls /proc/device-tree 2>/dev/null | head -100'

if [ "$SKIP_PARTITIONS" -eq 0 ]; then
  log INFO "=== Partitions ==="
  for part in boot vendor_boot dtbo lk logo preloader; do
    if "$ADB" pull "/dev/block/by-name/$part" "$OUT/partitions/$part.img" >>"$LOG" 2>&1; then
      log INFO "pulled $part ($(wc -c < "$OUT/partitions/$part.img") bytes)"
    else
      log WARN "pull $part failed; trying dd"
      timeout $((TIMEOUT+180)) "$ADB" exec-out "dd if=/dev/block/by-name/$part 2>/dev/null" > "$OUT/partitions/$part.img" 2>>"$LOG" || true
      [ "$(wc -c < "$OUT/partitions/$part.img")" -gt 1024 ] && log INFO "dd $part OK" || log WARN "dd $part failed (needs root?)"
    fi
  done
fi

if command -v "$FASTBOOT" >/dev/null 2>&1; then
  "$FASTBOOT" getvar all > "$OUT/logs/fastboot-getvar-all.txt" 2>&1 || true
  # unlock_ability is the single most important OPD2405 feasibility value.
  "$FASTBOOT" getvar unlock_ability >> "$OUT/logs/fastboot-getvar-all.txt" 2>&1 || true
  log INFO "unlock_ability: $(grep -i unlock_ability "$OUT/logs/fastboot-getvar-all.txt" | tail -1)"
fi

log INFO "=== Done ==="
echo "Kit: $OUT"
echo "Next: bash scripts/check-collected.sh \"$OUT\""
exit 0

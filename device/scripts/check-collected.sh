#!/usr/bin/env bash
# Validate an OPD2405 collection kit. Read-only.
set -u
KIT="${1:-./collected/OPD2405_latest}"
STRICT="${STRICT:-0}"
[ -d "$KIT" ] || { echo "Kit not found: $KIT" >&2; exit 2; }

ok=0; miss=0
check() { # check <key> <relpath> <regex> <hint>
  local key="$1" rel="$2" pat="$3" hint="$4" p="$KIT/$2" found='-'
  if [ -f "$p" ] && grep -qiE "$pat" "$p"; then
    found="$(grep -iEm1 "$pat" "$p" | head -c 60)"; ok=$((ok+1)); st=OK
  else
    miss=$((miss+1)); st=MISSING
  fi
  printf '%-28s %-8s %-50s %s\n' "$key" "$st" "$found" "$hint"
}

echo "=== OPD2405 collection kit check: $KIT ==="
check 'getprop present'       props/getprop-all.txt       'ro\.board\.platform'        'rerun collector'
check 'key-props present'     props/key-props.txt         'ro\.build\.display\.id'     'rerun collector'
check 'cpuinfo'               cpu/cpuinfo.txt             'Hardware|Processor'         'verify 4xA715+4xA510'
check 'iomem'                 memory/iomem.txt            'System RAM|reserved'        'measure LK reserved regions'
check 'partitions'            storage/partitions.txt      'sd[a-z]|mmcblk|ufshc'       'identify UFS block device'
check 'block-by-name'         storage/block-by-name.txt   'boot|vendor_boot|dtbo'      'need these for fastboot'
check 'drm modes'             display/drm-modes.txt       '2800|144|120'               'confirm panel + refresh'
check 'wm size'               display/wm-size.txt         '2800x2000'                  'physical vs override'
check 'touch firmware'        firmware/firmware-key.txt   'nt36532|novatek|focaltech'  'confirm touch IC'
check 'mali csffw'            firmware/firmware-key.txt   'mali|csffw'                 'needed for G615'
check 'power supply'          power/power-supply.txt      'battery|usb|ac'             'find charger node'
check 'dtb nodes'             dtb/nodes.txt               'soc|chosen|memory'          'device tree survey'

for part in boot vendor_boot dtbo lk; do
  p="$KIT/partitions/$part.img"
  if [ -f "$p" ] && [ "$(wc -c < "$p")" -gt 1024 ]; then
    printf '%-28s %-8s %s bytes\n' "partition:$part" OK "$(wc -c < "$p")"; ok=$((ok+1))
  else
    printf '%-28s %-8s %s\n' "partition:$part" MISSING 'rerun with dd/root'; miss=$((miss+1))
  fi
done

echo
echo "Coverage: $ok OK / $miss MISSING"
echo "Report: $KIT/check-report.txt"
{
  echo "OK=$ok MISSING=$miss"
  echo "Generated: $(date -Iseconds)"
} > "$KIT/check-report.txt"

if [ "$STRICT" -eq 1 ] && [ "$miss" -gt 0 ]; then
  echo "STRICT: $miss required items missing" >&2
  exit 1
fi
exit 0

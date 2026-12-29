<#
.SYNOPSIS
    OPPO Pad 3 (OPD2405) read-only hardware data collector for the UniXNU macOS port.

.DESCRIPTION
    Collects every on-device value that the board.toml / DTS / SoC layer needs,
    replacing the VERIFY / REQUIRED placeholders in the repository. STRICTLY
    READ-ONLY: the script never writes to the device. Partition images are read
    with `adb pull` from /dev/block/... where permitted, or dumped via
    `adb shell dd ... > file` into the local output directory. It never flashes,
    never unlocks, never changes system state.

    Designed for PowerShell 5.1+ on Windows (no pwsh / no admin required for
    collection itself). All commands degrade gracefully: a failed collection is
    recorded as FAILED in the manifest rather than aborting the whole run, so a
    partial kit is still useful.

.PARAMETER OutDir
    Local directory to write the collection kit. Default: .\collected\OPD2405_<timestamp>

.PARAMETER AdbPath
    Full path to adb.exe. Default: resolved from PATH, then common platform-tools locations.

.PARAMETER FastbootPath
    Full path to fastboot.exe. Default: resolved from PATH.

.PARAMETER SkipPartitions
    Skip pulling large partition images (boot/vendor_boot/dtbo/lk). Useful for a
    fast first pass; you can rerun with -OnlyPartitions later.

.PARAMETER OnlyPartitions
    Only pull partition images, skipping the property/tree survey. Useful to
    resume after a first pass.

.PARAMETER TimeoutSec
    Per-command timeout in seconds (default 30).

.PARAMETER DumpViaDd
    Use `adb shell dd` to dump partitions instead of `adb pull /dev/block/...`.
    Falls back automatically when a direct pull is denied.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\collect-opd2405.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\collect-opd2405.ps1 -OutDir C:\opd2405-kit -SkipPartitions

.NOTES
    Author: UniXNU OPD2405 port
    License: MIT (project scripts)
    Safety: read-only on the device; all writes are local to OutDir.
#>

[CmdletBinding()]
param(
    [string]$OutDir,
    [string]$AdbPath,
    [string]$FastbootPath,
    [switch]$SkipPartitions,
    [switch]$OnlyPartitions,
    [int]$TimeoutSec = 30,
    [switch]$DumpViaDd
)

$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'

# ---------------------------------------------------------------------------
# 0. Setup
# ---------------------------------------------------------------------------
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
if (-not $OutDir) { $OutDir = Join-Path (Get-Location) "collected\OPD2405_$stamp" }
$OutDir = [System.IO.Path]::GetFullPath($OutDir)
$subDirs = @('props', 'cpu', 'memory', 'storage', 'display', 'touch', 'power', 'audio', 'wireless', 'firmware', 'partitions', 'dtb', 'logs')
foreach ($d in $subDirs) {
    New-Item -ItemType Directory -Force -Path (Join-Path $OutDir $d) | Out-Null
}

$manifest = New-Object System.Collections.Generic.List[object]
$warnings = New-Object System.Collections.Generic.List[string]
$startTime = Get-Date

function Write-Log {
    param([string]$Msg, [string]$Level = 'INFO')
    $line = "[{0}] {1,-7} {2}" -f (Get-Date -Format 'HH:mm:ss'), $Level, $Msg
    Write-Host $line
    Add-Content -Path (Join-Path $OutDir 'logs\collect.log') -Value $line -Encoding UTF8
}

function Record-Result {
    param([string]$Name, [string]$Status, [string]$Detail, [string]$File, [string]$Source)
    $manifest.Add([pscustomobject]@{
        item     = $Name
        status   = $Status          # OK | EMPTY | FAILED | SKIPPED
        detail   = $Detail
        file     = $File
        source   = $Source
    }) | Out-Null
}

# ---------------------------------------------------------------------------
# 1. Locate adb / fastboot
# ---------------------------------------------------------------------------
function Find-Tool {
    param([string]$Explicit, [string[]]$Names)
    if ($Explicit) {
        if (Test-Path $Explicit) { return $Explicit }
        Write-Log "Explicit tool path not found: $Explicit" 'WARN'
        return $null
    }
    foreach ($n in $Names) {
        $cmd = Get-Command $n -ErrorAction SilentlyContinue
        if ($cmd) { return $cmd.Source }
    }
    # Common platform-tools locations, including the user's likely layout.
    $candidates = @()
    foreach ($base in @($env:USERPROFILE, 'C:\tools', 'C:\platform-tools', 'C:\Android')) {
        if (-not $base) { continue }
        foreach ($n in $Names) {
            $candidates += (Join-Path $base "platform-tools\$n")
            $candidates += (Join-Path $base "platform-tools\$n.exe")
        }
    }
    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
    return $null
}

$adb = Find-Tool -Explicit $AdbPath -Names @('adb.exe', 'adb')
$fastboot = Find-Tool -Explicit $FastbootPath -Names @('fastboot.exe', 'fastboot')

if (-not $adb) {
    Write-Log "adb.exe NOT FOUND. Install Android platform-tools and pass -AdbPath." 'ERROR'
    Write-Log "Download: https://developer.android.com/studio/releases/platform-tools" 'ERROR'
    exit 2
}
Write-Log "adb: $adb"

# Helper: run an adb shell command with a timeout, return stdout as string.
function Invoke-AdbShell {
    param([string]$Command, [string]$Description, [string]$RelPath)
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $adb
    $psi.Arguments = "shell $Command"
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    try {
        $null = $p.Start()
        $out = $p.StandardOutput.ReadToEnd()
        $err = $p.StandardError.ReadToEnd()
        if (-not $p.WaitForExit($TimeoutSec * 1000)) {
            try { $p.Kill() } catch {}
            Write-Log "$Description : TIMEOUT after ${TimeoutSec}s" 'WARN'
            Record-Result $Description 'FAILED' "timeout after ${TimeoutSec}s" '' ''
            return $null
        }
        if ($p.ExitCode -ne 0 -or $out -match 'error:|denied|Permission denied') {
            $detail = "exit=$($p.ExitCode); $(($out + ' ' + $err).Trim())"
            Write-Log "$Description : FAIL $detail" 'WARN'
            Record-Result $Description 'FAILED' $detail '' ''
            return $null
        }
        $target = if ($RelPath) { Join-Path $OutDir $RelPath } else { $null }
        if ($target) {
            [System.IO.File]::WriteAllText($target, $out, [System.Text.Encoding]::UTF8)
        }
        Record-Result $Description 'OK' "bytes=$($out.Length)" $RelPath 'adb shell'
        return $out
    } catch {
        Write-Log "$Description : EXCEPTION $($_.Exception.Message)" 'WARN'
        Record-Result $Description 'FAILED' $_.Exception.Message '' ''
        return $null
    }
}

# Helper: adb pull a device path into a local relative file.
function Invoke-AdbPull {
    param([string]$DevicePath, [string]$Description, [string]$RelPath)
    $target = Join-Path $OutDir $RelPath
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $adb
    $psi.Arguments = "pull `"$DevicePath`" `"$target`""
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    try {
        $null = $p.Start()
        $out = $p.StandardOutput.ReadToEnd()
        $err = $p.StandardError.ReadToEnd()
        if (-not $p.WaitForExit(($TimeoutSec + 120) * 1000)) {
            try { $p.Kill() } catch {}
            Write-Log "$Description : TIMEOUT pulling $DevicePath" 'WARN'
            Record-Result $Description 'FAILED' "timeout pulling $DevicePath" '' ''
            return $false
        }
        if ($p.ExitCode -ne 0) {
            Write-Log "$Description : FAIL pull $DevicePath : $(($out + ' ' + $err).Trim())" 'WARN'
            Record-Result $Description 'FAILED' "$(($out + ' ' + $err).Trim())" '' ''
            return $false
        }
        Record-Result $Description 'OK' "pulled $DevicePath" $RelPath 'adb pull'
        return $true
    } catch {
        Write-Log "$Description : EXCEPTION $($_.Exception.Message)" 'WARN'
        Record-Result $Description 'FAILED' $_.Exception.Message '' ''
        return $false
    }
}

# ---------------------------------------------------------------------------
# 2. Device presence / state
# ---------------------------------------------------------------------------
Write-Log "=== Device state ==="
$devs = & $adb devices 2>&1 | Out-String
Add-Content -Path (Join-Path $OutDir 'logs\adb-devices.txt') -Value $devs -Encoding UTF8
$online = @($devs -split "`r?`n" | Where-Object { $_ -match '\tdevice$' })
$unauth = @($devs -split "`r?`n" | Where-Object { $_ -match '\tunauthorized$' })
if ($unauth.Count -gt 0) {
    Write-Log "Device is UNAUTHORIZED. Accept the USB debugging prompt on the tablet." 'ERROR'
    exit 3
}
if ($online.Count -eq 0) {
    Write-Log "No device in 'device' state. Check cable / USB debugging. Raw output saved." 'ERROR'
    exit 4
}
if ($online.Count -gt 1) {
    Write-Log "Multiple devices online ($($online.Count)). Set ANDROID_SERIAL or disconnect extras." 'WARN'
    $warnings.Add("Multiple devices online: $($online.Count)")
}
$serial = ($online[0] -split '\s+')[0]
Write-Log "Using device: $serial"
Record-Result 'device_serial' 'OK' $serial '' 'adb devices'

# Check root capability (best-effort; many locked-unlocked devices still lack adb root).
$rootOut = & $adb root 2>&1 | Out-String
$hasRoot = $rootOut -notmatch 'cannot run as root|permission denied|adbd cannot'
Add-Content -Path (Join-Path $OutDir 'logs\adb-root.txt') -Value $rootOut -Encoding UTF8
Write-Log "adb root: $(if ($hasRoot) { 'available' } else { 'NOT available - /proc and firmware reads may be limited' })"
Record-Result 'adb_root' $(if ($hasRoot) { 'OK' } else { 'EMPTY' }) $rootOut.Trim() '' 'adb root'

# ---------------------------------------------------------------------------
# 3. Property survey
# ---------------------------------------------------------------------------
if (-not $OnlyPartitions) {
    Write-Log "=== Properties ==="
    $props = @(
        'ro.board.platform', 'ro.soc.model', 'ro.soc.manufacturer', 'ro.chipname',
        'ro.build.display.id', 'ro.build.version.release', 'ro.build.version.sdk',
        'ro.build.version.incremental', 'ro.build.date', 'ro.product.model',
        'ro.product.device', 'ro.product.board', 'ro.product.manufacturer',
        'ro.boot.meminfo', 'ro.boot.hardware', 'ro.boot.bootloader',
        'ro.boot.serialno', 'ro.hardware', 'ro.hardware.chipname',
        'ro.zygote', 'ro.treble.enabled', 'ro.vendor.build.fingerprint'
    )
    $allProps = Invoke-AdbShell 'getprop' 'getprop-all' 'props\getprop-all.txt'
    $keyProps = @()
    foreach ($p in $props) {
        $v = & $adb shell "getprop $p" 2>$null | Out-String
        $v = $v.Trim()
        $keyProps += "$p=$v"
        if (-not $v) { $warnings.Add("Property $p is empty (device may not expose it)") }
    }
    [System.IO.File]::WriteAllLines((Join-Path $OutDir 'props\key-props.txt'), $keyProps, [System.Text.Encoding]::UTF8)
    Record-Result 'key-props' 'OK' "$($keyProps.Count) properties" 'props\key-props.txt' 'adb shell getprop'

    # -----------------------------------------------------------------------
    # 4. CPU
    # -----------------------------------------------------------------------
    Write-Log "=== CPU ==="
    $null = Invoke-AdbShell 'cat /proc/cpuinfo' 'cpuinfo' 'cpu\cpuinfo.txt'
    $null = Invoke-AdbShell 'ls -l /sys/devices/system/cpu' 'cpu-sysfs' 'cpu\sysfs-cpu.txt'
    $null = Invoke-AdbShell 'cat /sys/devices/system/cpu/possible' 'cpu-possible' 'cpu\possible.txt'
    $null = Invoke-AdbShell 'cat /sys/devices/system/cpu/present' 'cpu-present' 'cpu\present.txt'

    # -----------------------------------------------------------------------
    # 5. Memory
    # -----------------------------------------------------------------------
    Write-Log "=== Memory ==="
    $null = Invoke-AdbShell 'cat /proc/meminfo' 'meminfo' 'memory\meminfo.txt'
    $null = Invoke-AdbShell 'cat /proc/iomem' 'iomem' 'memory\iomem.txt'
    $null = Invoke-AdbShell 'cat /proc/zoneinfo' 'zoneinfo' 'memory\zoneinfo.txt'

    # -----------------------------------------------------------------------
    # 6. Storage
    # -----------------------------------------------------------------------
    Write-Log "=== Storage ==="
    $null = Invoke-AdbShell 'cat /proc/partitions' 'partitions' 'storage\partitions.txt'
    $null = Invoke-AdbShell 'cat /proc/mounts' 'mounts' 'storage\mounts.txt'
    $null = Invoke-AdbShell 'ls -l /dev/block/by-name' 'block-by-name' 'storage\block-by-name.txt'
    $null = Invoke-AdbShell 'cat /sys/class/block/mmcblk0/device/cid 2>/dev/null; echo ---; for u in /sys/class/scsi_device/*/device; do echo "== $u"; cat $u/model 2>/dev/null; cat $u/vendor 2>/dev/null; done' 'ufs-probe' 'storage\ufs-probe.txt'
    $null = Invoke-AdbShell 'ls /sys/class/ufs* 2>/dev/null; ls /sys/bus/platform/drivers/ufs* 2>/dev/null' 'ufs-nodes' 'storage\ufs-nodes.txt'

    # -----------------------------------------------------------------------
    # 7. Display
    # -----------------------------------------------------------------------
    Write-Log "=== Display ==="
    $null = Invoke-AdbShell 'cat /sys/class/drm/card0/*/modes 2>/dev/null; echo ===STATUS===; cat /sys/class/drm/card0/*/status 2>/dev/null' 'drm-modes' 'display\drm-modes.txt'
    $null = Invoke-AdbShell 'wm size; wm density' 'wm-size' 'display\wm-size.txt'
    $null = Invoke-AdbShell 'dumpsys display' 'dumpsys-display' 'display\dumpsys-display.txt'
    $null = Invoke-AdbShell 'ls -l /sys/class/backlight 2>/dev/null; echo ===; for b in /sys/class/backlight/*; do echo "== $b"; cat $b/max_brightness 2>/dev/null; done' 'backlight' 'display\backlight.txt'
    $null = Invoke-AdbShell 'ls -l /sys/class/drm 2>/dev/null' 'drm-list' 'display\drm-list.txt'

    # -----------------------------------------------------------------------
    # 8. Touch
    # -----------------------------------------------------------------------
    Write-Log "=== Touch ==="
    $null = Invoke-AdbShell 'getevent -il 2>/dev/null | head -200' 'getevent' 'touch\getevent.txt'
    $null = Invoke-AdbShell 'cat /proc/bus/input/devices 2>/dev/null' 'input-devices' 'touch\input-devices.txt'
    $null = Invoke-AdbShell 'ls -l /sys/bus/spi/devices 2>/dev/null; echo ===I2C===; ls -l /sys/bus/i2c/devices 2>/dev/null' 'touch-bus' 'touch\bus-devices.txt'

    # -----------------------------------------------------------------------
    # 9. Power / battery / charging
    # -----------------------------------------------------------------------
    Write-Log "=== Power ==="
    $null = Invoke-AdbShell 'ls -l /sys/class/power_supply 2>/dev/null; echo ===; for p in /sys/class/power_supply/*; do echo "== $p"; for f in type model_name manufacturer capacity; do echo -n "$f="; cat $p/$f 2>/dev/null; echo; done; done' 'power-supply' 'power\power-supply.txt'
    $null = Invoke-AdbShell 'dumpsys battery' 'dumpsys-battery' 'power\dumpsys-battery.txt'

    # -----------------------------------------------------------------------
    # 10. Audio
    # -----------------------------------------------------------------------
    Write-Log "=== Audio ==="
    $null = Invoke-AdbShell 'cat /proc/asound/cards 2>/dev/null' 'asound-cards' 'audio\asound-cards.txt'
    $null = Invoke-AdbShell 'ls -l /sys/bus/platform/drivers 2>/dev/null | grep -i -E "audio|aw88|adsp|mtk" ' 'audio-drivers' 'audio\drivers.txt'
    $null = Invoke-AdbShell 'dumpsys media.audio_flinger' 'audio-flinger' 'audio\audio-flinger.txt'

    # -----------------------------------------------------------------------
    # 11. Wireless
    # -----------------------------------------------------------------------
    Write-Log "=== Wireless ==="
    $null = Invoke-AdbShell 'cat /proc/net/wireless 2>/dev/null; echo ===; svc wifi status 2>/dev/null; echo ===BT===; settings get secure bluetooth_enabled 2>/dev/null' 'wireless-status' 'wireless\status.txt'
    $null = Invoke-AdbShell 'ls -l /sys/class/net 2>/dev/null' 'net-devices' 'wireless\net-devices.txt'

    # -----------------------------------------------------------------------
    # 12. Firmware inventory
    # -----------------------------------------------------------------------
    Write-Log "=== Firmware inventory ==="
    $null = Invoke-AdbShell 'find /vendor/firmware /system/vendor/firmware /odm/firmware -maxdepth 3 -type f 2>/dev/null | sort' 'firmware-list' 'firmware\firmware-list.txt'
    $null = Invoke-AdbShell 'find /vendor/firmware -iname "*mali*" -o -iname "*csffw*" -o -iname "*connsys*" -o -iname "*nt36532*" -o -iname "*novatek*" -o -iname "*focaltech*" 2>/dev/null | sort' 'firmware-key' 'firmware\firmware-key.txt'
}

# ---------------------------------------------------------------------------
# 13. DTBO / DTB (device tree)
# ---------------------------------------------------------------------------
if (-not $OnlyPartitions) {
    Write-Log "=== Device tree ==="
    $null = Invoke-AdbShell 'ls -l /dev/dtb /proc/device-tree 2>/dev/null; echo ===; ls /proc/device-tree 2>/dev/null | head -100' 'dtb-nodes' 'dtb\nodes.txt'
}

# ---------------------------------------------------------------------------
# 14. Partition images
# ---------------------------------------------------------------------------
if (-not $SkipPartitions) {
    Write-Log "=== Partitions (boot / vendor_boot / dtbo / lk) ==="
    $byName = Invoke-AdbShell 'ls -l /dev/block/by-name' 'partition-list' 'partitions\by-name.txt'
    # Try direct pull first; fall back to dd for each partition.
    # MTK A/B devices expose boot_a/vendor_boot_a/dtbo_a/lk_a; try both names.
    $parts = @('boot', 'vendor_boot', 'init_boot', 'dtbo', 'lk', 'logo', 'preloader', 'gpueb', 'connsys_wifi')
    foreach ($part in $parts) {
        $rel = "partitions\$part.img"
        $ok = $false
        # Resolve the actual by-name node (prefer _a slot, fall back to bare name).
        $node = "$part"
        $probe = & $adb shell "ls /dev/block/by-name/${part}_a 2>/dev/null" 2>$null | Out-String
        if ($probe -match "${part}_a") { $node = "${part}_a" }
        if (-not $DumpViaDd) {
            $ok = Invoke-AdbPull "/dev/block/by-name/$node" "pull-$part" $rel
        }
        if (-not $ok) {
            Write-Log "Falling back to dd for $node" 'WARN'
            $cmd = "dd if=/dev/block/by-name/$node 2>/dev/null"
            $psi = New-Object System.Diagnostics.ProcessStartInfo
            $psi.FileName = $adb
            $psi.Arguments = "shell `"$cmd`""
            $psi.RedirectStandardOutput = $true
            $psi.UseShellExecute = $false
            $psi.CreateNoWindow = $true
            try {
                $p = New-Object System.Diagnostics.Process
                $p.StartInfo = $psi
                $null = $p.Start()
                # Stream binary stdout to file with a timeout guard.
                $ms = New-Object System.IO.MemoryStream
                $buf = New-Object byte[] 65536
                $deadline = (Get-Date).AddSeconds($TimeoutSec + 180)
                while (-not $p.StandardOutput.EndOfStream -and (Get-Date) -lt $deadline) {
                    $n = $p.StandardOutput.Read($buf, 0, $buf.Length)
                    if ($n -gt 0) { $ms.Write($buf, 0, $n) }
                }
                if (-not $p.WaitForExit(10000)) { try { $p.Kill() } catch {} }
                $bytes = $ms.ToArray()
                if ($bytes.Length -gt 1024) {
                    [System.IO.File]::WriteAllBytes((Join-Path $OutDir $rel), $bytes)
                    Record-Result "dd-$part" 'OK' "bytes=$($bytes.Length)" $rel 'adb shell dd'
                    $ok = $true
                } else {
                    Record-Result "dd-$part" 'FAILED' "only $($bytes.Length) bytes (no root?)" '' ''
                }
                $ms.Dispose()
            } catch {
                Record-Result "dd-$part" 'FAILED' $_.Exception.Message '' ''
            }
        }
        if (-not $ok) { $warnings.Add("Partition $part could not be dumped (likely needs root / by-name unavailable)") }
    }
}

# ---------------------------------------------------------------------------
# 15. Fastboot state (informational only)
# ---------------------------------------------------------------------------
function Invoke-FastbootCapture {
    # fastboot getvar BLOCKS when no device is in fastboot mode. Always use a timeout.
    param([string]$Args, [int]$Sec = 8)
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $fastboot
    $psi.Arguments = $Args
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    try {
        $null = $p.Start()
        $out = $p.StandardOutput.ReadToEnd()
        $err = $p.StandardError.ReadToEnd()
        if (-not $p.WaitForExit($Sec * 1000)) { try { $p.Kill() } catch {}; return "TIMEOUT (no device in fastboot mode)" }
        return ($out + $err).Trim()
    } catch { return "ERROR: $($_.Exception.Message)" }
}

if ($fastboot) {
    Write-Log "=== Fastboot state (incl. unlock gate - P0 blocker) ==="
    $fbAll = Invoke-FastbootCapture -Args 'getvar all'
    Add-Content -Path (Join-Path $OutDir 'logs\fastboot-getvar-all.txt') -Value $fbAll -Encoding UTF8
    $fbState = if ($fbAll -match 'TIMEOUT') { 'SKIPPED' } else { 'OK' }
    Record-Result 'fastboot-getvar' $fbState $fbAll.Substring(0, [Math]::Min(200, $fbAll.Length)) 'logs\fastboot-getvar-all.txt' 'fastboot getvar all'
    # unlock_ability is the single most important value for OPD2405 feasibility.
    $unlock = Invoke-FastbootCapture -Args 'getvar unlock_ability'
    Add-Content -Path (Join-Path $OutDir 'logs\fastboot-getvar-all.txt') -Value "`n--- unlock_ability ---`n$unlock" -Encoding UTF8
    Write-Log "unlock_ability: $($unlock.Substring(0, [Math]::Min(200, $unlock.Length)))"
    $unlockState = if ($unlock -match 'TIMEOUT') { 'SKIPPED' } else { 'OK' }
    Record-Result 'fastboot-unlock-ability' $unlockState $unlock.Substring(0, [Math]::Min(200, $unlock.Length)) 'logs\fastboot-getvar-all.txt' 'fastboot getvar unlock_ability'
} else {
    Write-Log "fastboot.exe not found - skipping getvar (needed later for unlock/boot test)" 'WARN'
    $warnings.Add('fastboot.exe not found')
}

# ---------------------------------------------------------------------------
# 16. Manifest + summary
# ---------------------------------------------------------------------------
$elapsed = [math]::Round(((Get-Date) - $startTime).TotalSeconds, 1)
$manifest | Export-Csv -Path (Join-Path $OutDir 'manifest.csv') -NoTypeInformation -Encoding UTF8
$summary = [ordered]@{
    device        = $serial
    adb           = $adb
    fastboot      = $fastboot
    adb_root      = $hasRoot
    started       = $startTime.ToString('o')
    elapsed_sec   = $elapsed
    total_items   = $manifest.Count
    ok            = @($manifest | Where-Object status -eq 'OK').Count
    empty         = @($manifest | Where-Object status -eq 'EMPTY').Count
    failed        = @($manifest | Where-Object status -eq 'FAILED').Count
    warnings      = $warnings.ToArray()
    out_dir       = $OutDir
}
$summary | ConvertTo-Json -Depth 4 | Out-File -FilePath (Join-Path $OutDir 'summary.json') -Encoding UTF8

Write-Log "=== Done in ${elapsed}s ==="
Write-Host ""
Write-Host "Collection kit : $OutDir"
Write-Host "Manifest       : $(Join-Path $OutDir 'manifest.csv')"
Write-Host "Summary        : $(Join-Path $OutDir 'summary.json')"
Write-Host "OK=$($summary.ok) EMPTY=$($summary.empty) FAILED=$($summary.failed) WARN=$($warnings.Count)"
if ($warnings.Count -gt 0) {
    Write-Host "Warnings:"
    $warnings | ForEach-Object { Write-Host "  - $_" }
}
Write-Host ""
Write-Host "NEXT: run check-collected.sh (or check-collected.ps1) against this kit before editing any TOML/DTS."
exit 0

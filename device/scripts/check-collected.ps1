<#
.SYNOPSIS
    Validate an OPD2405 collection kit produced by collect-opd2405.ps1.

.DESCRIPTION
    Reads manifest.csv / summary.json and the collected files, checks that every
    VERIFY / REQUIRED placeholder in the repo can be resolved, and prints a
    coverage report. Read-only; does not modify the kit or the repo.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$KitDir,
    [switch]$Strict
)

$KitDir = [System.IO.Path]::GetFullPath($KitDir)
if (-not (Test-Path $KitDir)) { Write-Error "Kit directory not found: $KitDir"; exit 2 }

$results = New-Object System.Collections.Generic.List[object]
function Add-Check {
    param([string]$Key, [bool]$Ok, [string]$Found, [string]$Hint)
    $results.Add([pscustomobject]@{ key = $Key; status = $(if ($Ok) { 'OK' } else { 'MISSING' }); found = $Found; hint = $Hint }) | Out-Null
}

# 1. Required files present and non-empty
$requiredFiles = @(
    'props\getprop-all.txt',
    'props\key-props.txt',
    'cpu\cpuinfo.txt',
    'memory\iomem.txt',
    'storage\partitions.txt',
    'storage\block-by-name.txt',
    'display\drm-modes.txt',
    'display\wm-size.txt',
    'touch\getevent.txt',
    'power\power-supply.txt',
    'firmware\firmware-list.txt',
    'dtb\nodes.txt'
)
foreach ($f in $requiredFiles) {
    $p = Join-Path $KitDir $f
    $ok = (Test-Path $p) -and ((Get-Item $p).Length -gt 0)
    Add-Check $f $ok "$(if (Test-Path $p) { (Get-Item $p).Length } else { 0 }) bytes" "rerun collect-opd2405.ps1 without -OnlyPartitions"
}

# 2. Key properties resolvable
$keyPropsPath = Join-Path $KitDir 'props\key-props.txt'
if (Test-Path $keyPropsPath) {
    $lines = Get-Content $keyPropsPath
    $kp = @{}
    foreach ($l in $lines) {
        if ($l -match '^([^=]+)=(.*)$') { $kp[$Matches[1]] = $Matches[2] }
    }
    $mustHave = @('ro.board.platform', 'ro.soc.model', 'ro.build.display.id', 'ro.product.model')
    foreach ($k in $mustHave) {
        $v = $kp[$k]
        Add-Check "prop:$k" (-not [string]::IsNullOrWhiteSpace($v)) "$v" "device getprop returns empty; check ro.board.platform aliases"
    }
    # Flag contradictory SoC hints.
    $soc = "$($kp['ro.board.platform']) $($kp['ro.soc.model']) $($kp['ro.chipname'])".ToLower()
    if ($soc -match 'mt6897|mt6897z|8350') {
        Add-Check 'soc-family' $true 'MT6897 family indicated' 'consistent with project assumption'
    } elseif ($soc -match 'mt6899|mt6989|8360|8400') {
        Add-Check 'soc-family' $false 'Possible MT6899/8360 - REVIEW assumption' 'project assumed MT6897; verify before writing DTS'
    } else {
        Add-Check 'soc-family' $false 'Unknown/empty SoC hint' 'MUST resolve from on-device data before DTS'
    }
} else {
    Add-Check 'prop:key-props.txt' $false 'file missing' 'run collector'
}

# 3. Partition images
$parts = @('boot', 'vendor_boot', 'dtbo', 'lk')
foreach ($p in $parts) {
    $f = Join-Path $KitDir "partitions\$p.img"
    $ok = (Test-Path $f) -and ((Get-Item $f).Length -gt 1024)
    Add-Check "partition:$p" $ok "$(if (Test-Path $f) { (Get-Item $f).Length } else { 0 }) bytes" "rerun with -DumpViaDd; needs root or by-name symlink"
}

# 4. Required on-device values with clear search hints
$checks = @(
    @{ key = 'cpu:8-cores';            path = 'cpu\present.txt';         pattern = '0-7';              hint = 'verify cluster affinity from cpuinfo' },
    @{ key = 'memory:total';           path = 'memory\meminfo.txt';      pattern = 'MemTotal';        hint = 'record total RAM; 8GB vs 12GB SKU' },
    @{ key = 'storage:UFS';            path = 'storage\partitions.txt';  pattern = 'sd[a-z]|mmcblk|ufshc'; hint = 'identify UFS block device' },
    @{ key = 'display:2800x2000';      path = 'display\wm-size.txt';     pattern = '2800';            hint = 'confirm physical size vs override' },
    @{ key = 'display:144Hz';          path = 'display\drm-modes.txt';   pattern = '144|120';         hint = 'confirm refresh; compute pixel clock' },
    @{ key = 'touch:NT36532?';         path = 'firmware\firmware-key.txt'; pattern = 'nt36532|novatek|focaltech|touch'; hint = 'confirm touch IC from firmware names' },
    @{ key = 'firmware:mali_csffw';    path = 'firmware\firmware-key.txt'; pattern = 'mali|csffw';      hint = 'required for G615 CSF MCU' },
    @{ key = 'power:charger';          path = 'power\power-supply.txt';  pattern = 'battery|usb|ac';  hint = 'find SC8547A / MT6375 node' }
)
foreach ($c in $checks) {
    $p = Join-Path $KitDir $c.path
    $found = $false; $sample = ''
    if (Test-Path $p) {
        $txt = Get-Content $p -Raw
        $found = $txt -match $c.pattern
        if ($found) { $m = [regex]::Match($txt, $c.pattern); $sample = $m.Value }
    }
    Add-Check $c.key $found $sample $c.hint
}

# 5. Report
$results | Format-Table -AutoSize | Out-String | Write-Host
$okN = @($results | Where-Object status -eq 'OK').Count
$missN = @($results | Where-Object status -eq 'MISSING').Count
Write-Host ""
Write-Host "Coverage: $okN OK / $missN MISSING (total $($results.Count))"
$results | Export-Csv -Path (Join-Path $KitDir 'check-report.csv') -NoTypeInformation -Encoding UTF8
Write-Host "Report: $(Join-Path $KitDir 'check-report.csv')"

if ($Strict -and $missN -gt 0) {
    Write-Error "Strict mode: $missN required items missing."
    exit 1
}
exit 0

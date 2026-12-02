# Cleanly uninstalls V100BridgeRequirements Extension INF and removes filter bindings BEFORE deleting service.
[CmdletBinding()]
param(
    [switch]$ConfirmRollback
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_v100_common.ps1")

if (-not $ConfirmRollback) {
    throw "Pass -ConfirmRollback to execute uninstall."
}

$backupDir = "C:\V100Tests\driver-backups"
New-Item -ItemType Directory -Path $backupDir -Force | Out-Null
$ts = (Get-Date).ToUniversalTime().ToString("yyyyMMddTHHmmssZ")

Write-Host "[1/4] Enumerating Extension INF in Driver Store..."
$enumOut = & pnputil.exe /enum-drivers 2>&1
$oemInfs = @()
$curOem = $null
foreach ($line in $enumOut) {
    if ($line -match "Published Name:\s*(oem\d+\.inf)") {
        $curOem = $matches[1]
    } elseif ($curOem -and ($line -match "Original Name:\s*v100bridgerequirements\.inf")) {
        $oemInfs += $curOem
        $curOem = $null
    }
}

Write-Host "[2/4] Deleting Extension INF package(s) BEFORE removing service..."
foreach ($oem in $oemInfs) {
    Write-Host "  pnputil /delete-driver $oem /uninstall /force"
    & pnputil.exe /delete-driver $oem /uninstall /force
}

Write-Host "[3/4] Scrubbing any residual V100BridgeRequirements token from PCI UpperFilters (preserving siblings)..."
$pciBase = "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI"
foreach ($hk in (Get-ChildItem -Path $pciBase -ErrorAction SilentlyContinue)) {
    foreach ($inst in (Get-ChildItem -Path $hk.PSPath -ErrorAction SilentlyContinue)) {
        $p = Get-ItemProperty -Path $inst.PSPath -Name "UpperFilters" -ErrorAction SilentlyContinue
        if ($p -and $p.UpperFilters -and ($p.UpperFilters -contains "V100BridgeRequirements")) {
            $remaining = @($p.UpperFilters | Where-Object { $_ -ne "V100BridgeRequirements" })
            if ($remaining.Count -eq 0) {
                Remove-ItemProperty -Path $inst.PSPath -Name "UpperFilters" -Force
            } else {
                Set-ItemProperty -Path $inst.PSPath -Name "UpperFilters" -Value $remaining -Type MultiString
            }
            Write-Host "  Cleaned filter token from $($hk.PSChildName)\$($inst.PSChildName)"
        }
    }
}

Write-Host "[4/4] Verifying zero remaining filter references before deleting service..."
$stillReferenced = @(Get-V100SwitchRegInstances | Where-Object { $_.upper_filters -contains "V100BridgeRequirements" })
if ($stillReferenced.Count -gt 0) {
    throw "Filter references still remain; refusing to delete service until cleared!"
}

$svcKey = "HKLM:\SYSTEM\CurrentControlSet\Services\V100BridgeRequirements"
if (Test-Path $svcKey) {
    & sc.exe delete V100BridgeRequirements 2>&1 | Out-Null
    if (Test-Path $svcKey) {
        Remove-Item -Path $svcKey -Recurse -Force -ErrorAction SilentlyContinue
    }
}

Write-V100JsonReport -Object ([ordered]@{
    timestamp_utc = $ts
    removed_oems  = $oemInfs
    post_pci      = @(Get-V100SwitchRegInstances)
    service_gone  = (-not (Test-Path $svcKey))
}) -LocalPath "C:\V100Tests\trackD_rollback_report.json" -SharedMirrorPath "D:\v100-logs\windows\trackD_rollback_report.json"

Write-Host "Rollback complete. Reboot recommended if device stack was active."

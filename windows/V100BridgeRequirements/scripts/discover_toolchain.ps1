# Read-only Windows WDK/VS toolchain, security posture, and PCI filter state discovery.
[CmdletBinding()]
param(
    [string]$LocalOut = "C:\V100Tests\trackD_toolchain_discovery.json",
    [string]$SharedMirror = "D:\v100-logs\windows\trackD_toolchain_discovery.json"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_v100_common.ps1")

$tc = Find-V100Toolchain
$sec = Get-V100SecurityAndBootState
$pci = @(Get-V100SwitchRegInstances)

$svcStates = @{}
foreach ($svc in @("V100BridgeRequirements", "nvlddmkm", "PlxSvc", "Plx8000_DMA", "amdkmpfd")) {
    $regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\$svc"
    if (Test-Path $regPath) {
        $p = Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue
        $scState = (& sc.exe query $svc 2>$null | Select-String "STATE" | ForEach-Object { $_.ToString().Trim() })
        $svcStates[$svc] = [ordered]@{
            exists     = $true
            start      = $p.Start
            image_path = $p.ImagePath
            sc_state   = ($scState -join "; ")
        }
    } else {
        $svcStates[$svc] = [ordered]@{ exists = $false }
    }
}

$osInfo = Get-CimInstance Win32_OperatingSystem | Select-Object Caption, Version, BuildNumber, OSArchitecture
$report = [ordered]@{
    timestamp_utc = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    os            = $osInfo
    toolchain     = $tc
    boot_security = $sec
    services      = $svcStates
    pci_instances = $pci
}

Write-V100JsonReport -Object $report -LocalPath $LocalOut -SharedMirrorPath $SharedMirror

Write-Host "=== V100BridgeRequirements Toolchain & System Discovery ==="
Write-Host ("OS            : {0} (Build {1})" -f $osInfo.Caption, $osInfo.BuildNumber)
Write-Host ("MSBuild       : {0}" -f ($(if ($tc.msbuild) { $tc.msbuild } else { "<MISSING>" })))
Write-Host ("cl.exe (x64)  : {0}" -f ($(if ($tc.cl_exe) { $tc.cl_exe } else { "<MISSING>" })))
Write-Host ("WDK Headers   : {0} (Latest={1})" -f $tc.has_wdk_km_headers, ($(if ($tc.latest_wdk_ver) { $tc.latest_wdk_ver } else { "<NONE>" })))
Write-Host ("Inf2Cat       : {0}" -f ($(if ($tc.inf2cat) { $tc.inf2cat } else { "<MISSING>" })))
Write-Host ("SignTool      : {0}" -f ($(if ($tc.signtool) { $tc.signtool } else { "<MISSING>" })))
Write-Host ("InfVerif      : {0}" -f ($(if ($tc.infverif) { $tc.infverif } else { "<OPTIONAL_MISSING>" })))
Write-Host ("EWDK Drives   : {0}" -f ($(if ($tc.ewdk_drives.Count -gt 0) { $tc.ewdk_drives -join ", " } else { "<NONE>" })))
Write-Host ("ReadyToBuild  : {0}" -f $tc.ready_to_build)
Write-Host ("SecureBoot    : {0} | TestSigning={1}" -f $sec.secure_boot_enabled, $sec.testsigning_on)
Write-Host ("Report Saved  : {0} (mirrored to {1})" -f $LocalOut, $SharedMirror)

if (-not $tc.ready_to_build) {
    Write-Warning "Toolchain incomplete. Do NOT auto-install WDK/VS without explicit user approval; prepare exact install proposal from above gaps."
    exit 10
}
exit 0

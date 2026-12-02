# Post-boot D1 Observe capture script: ETW/ring telemetry + Event Log + PCI resource collector.
[CmdletBinding()]
param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [string]$RunLabel = "trackD-D1-observe-isolated",
    [switch]$SkipPciCollector
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Continue"
. (Join-Path $PSScriptRoot "_v100_common.ps1")

$driverRoot = Get-V100DriverRoot
$pkgDir = Join-Path $driverRoot "build\package\x64\$Configuration"
$diagExe = Join-Path $pkgDir "v100_diag_read.exe"

$localOutDir = "C:\V100Tests\$RunLabel"
$sharedOutDir = "D:\v100-logs\windows\$RunLabel"
New-Item -ItemType Directory -Path $localOutDir -Force | Out-Null
New-Item -ItemType Directory -Path $sharedOutDir -Force | Out-Null

Write-Host "[1/4] Reading kernel ring buffer & snapshot via v100_diag_read.exe..."
$diagJsonPath = Join-Path $localOutDir "v100_diag_telemetry.json"
$diagTxtPath  = Join-Path $localOutDir "v100_diag_summary.txt"
if (Test-Path $diagExe) {
    $j = & $diagExe --json 2>&1
    Set-Content -Path $diagJsonPath -Value ($j -join "`n") -Encoding UTF8
    $t = & $diagExe 2>&1
    Set-Content -Path $diagTxtPath -Value ($t -join "`n") -Encoding UTF8
    $t | ForEach-Object { Write-Host $_ }
} else {
    Write-Warning "v100_diag_read.exe missing at $diagExe"
}

Write-Host "[2/4] Capturing CodeIntegrity & Kernel-PnP recent events..."
$eventsReport = [ordered]@{
    code_integrity = @(Get-WinEvent -LogName "Microsoft-Windows-CodeIntegrity/Operational" -MaxEvents 40 -ErrorAction SilentlyContinue |
        Where-Object { $_.Message -match "V100|BridgeRequirements|testsigning" } |
        Select-Object TimeCreated, Id, LevelDisplayName, Message)
    kernel_pnp     = @(Get-WinEvent -LogName "Microsoft-Windows-Kernel-PnP/Configuration" -MaxEvents 60 -ErrorAction SilentlyContinue |
        Where-Object { $_.Message -match "V100|8086|15D3|1B21|2461|10B5|8749|10DE|1DF2" } |
        Select-Object TimeCreated, Id, LevelDisplayName, Message)
    pci_instances  = @(Get-V100SwitchRegInstances)
}
Write-V100JsonReport -Object $eventsReport -LocalPath (Join-Path $localOutDir "driver_event_audit.json")

Write-Host "[3/4] Mirroring diagnostic artifacts to Shared ($sharedOutDir)..."
Copy-Item "$localOutDir\*" $sharedOutDir -Force -ErrorAction SilentlyContinue

if (-not $SkipPciCollector) {
    $pciCollector = "D:\v100-logs\scripts\collect_win_pci_state.ps1"
    if (Test-Path $pciCollector) {
        Write-Host "[4/4] Invoking $pciCollector -RunLabel $RunLabel..."
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $pciCollector -RunLabel $RunLabel
    } else {
        Write-Warning "Collector missing at $pciCollector"
    }
}

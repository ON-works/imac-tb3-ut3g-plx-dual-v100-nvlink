# Controlled D1-Observe installation script for V100BridgeRequirements.
# Requires explicit -ConfirmD1Install switch and verified test-signing readiness.
[CmdletBinding()]
param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [switch]$ConfirmD1Install
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_v100_common.ps1")

if (-not $ConfirmD1Install) {
    throw "Installation is gated on explicit approval. Pass -ConfirmD1Install ONLY after build review approves D1."
}

$driverRoot = Get-V100DriverRoot
$pkgDir = Join-Path $driverRoot "build\package\x64\$Configuration"
$infPath = Join-Path $pkgDir "V100BridgeRequirements.inf"
$sysPath = Join-Path $pkgDir "V100BridgeRequirements.sys"
$catPath = Join-Path $pkgDir "V100BridgeRequirements.cat"

foreach ($req in @($infPath, $sysPath, $catPath)) {
    if (-not (Test-Path $req)) { throw "Build artifact missing: $req" }
}

$sec = Get-V100SecurityAndBootState
if (-not $sec.testsigning_on) {
    throw "testsigning is OFF. Run trust_and_testsign.ps1 -Action enable -ConfirmAction and reboot first."
}
$sysSig = Get-AuthenticodeSignature -FilePath $sysPath
if ($sysSig.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
    throw "Driver signature status is '$($sysSig.Status)', not Valid. Run trust_and_testsign.ps1 -Action enable -ConfirmAction first."
}

$backupDir = "C:\V100Tests\driver-backups"
New-Item -ItemType Directory -Path $backupDir -Force | Out-Null
$ts = (Get-Date).ToUniversalTime().ToString("yyyyMMddTHHmmssZ")

Write-Host "[1/4] Backing up pre-install PCI filter state & BCD..."
$beforePci = @(Get-V100SwitchRegInstances)
Write-V100JsonReport -Object ([ordered]@{ timestamp_utc = $ts; bcd = $sec.bcdedit_current; pci = $beforePci }) `
    -LocalPath (Join-Path $backupDir "${ts}_pre_install_state.json")
Set-Content -Path (Join-Path $backupDir "${ts}_bcdedit_pre_install.txt") -Value $sec.bcdedit_current -Encoding UTF8

Get-ChildItem "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI" -ErrorAction SilentlyContinue |
    Where-Object { $_.PSChildName -like "VEN_8086&DEV_15D3*" } |
    ForEach-Object -Begin { $n = 0 } -Process {
        $n++
        & reg.exe export "HKLM\SYSTEM\CurrentControlSet\Enum\PCI\$($_.PSChildName)" (Join-Path $backupDir "${ts}_8086_15d3_${n}.reg") /y | Out-Null
    }

Write-Host "[2/4] Installing Extension INF package via pnputil..."
$pnpOut = & pnputil.exe /add-driver $infPath /install 2>&1
$pnpExit = $LASTEXITCODE
Set-Content -Path (Join-Path $backupDir "${ts}_pnputil_install.log") -Value ($pnpOut -join "`n") -Encoding UTF8
if ($pnpExit -ne 0 -and $pnpExit -ne 3010) {
    throw "pnputil /add-driver failed (exit=$pnpExit). See ${ts}_pnputil_install.log"
}

Write-Host "[3/4] Enforcing fail-closed D1 Observe service parameters..."
$svcReg = "HKLM:\SYSTEM\CurrentControlSet\Services\V100BridgeRequirements"
$paramReg = "$svcReg\Parameters"
if (-not (Test-Path $paramReg)) { New-Item -Path $paramReg -Force | Out-Null }
Set-ItemProperty -Path $svcReg -Name "Start" -Value 3 -Type DWord
Set-ItemProperty -Path $svcReg -Name "ErrorControl" -Value 0 -Type DWord
Set-ItemProperty -Path $paramReg -Name "Mode" -Value 0 -Type DWord
Set-ItemProperty -Path $paramReg -Name "TargetRoleMask" -Value 0x10 -Type DWord
Set-ItemProperty -Path $paramReg -Name "AllowIrpPathMask" -Value 0x1 -Type DWord
Set-ItemProperty -Path $paramReg -Name "ExpectedOrigLength" -Value ([Int64]0) -Type QWord
Set-ItemProperty -Path $paramReg -Name "ExperimentId" -Value "trackD-D1-observe-isolated" -Type String

Write-Host "[4/4] Auditing post-install PCI UpperFilters diff..."
$afterPci = @(Get-V100SwitchRegInstances)
Write-V100JsonReport -Object ([ordered]@{
    timestamp_utc = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    pnputil_exit  = $pnpExit
    before_pci    = $beforePci
    after_pci     = $afterPci
}) -LocalPath "C:\V100Tests\trackD_install_diff.json" -SharedMirrorPath "D:\v100-logs\windows\trackD_install_diff.json"

Write-Host "Extension INF installed cleanly in D1 Observe mode (pnputil exit=$pnpExit). Reboot Windows cleanly to capture boot-time PnP telemetry."

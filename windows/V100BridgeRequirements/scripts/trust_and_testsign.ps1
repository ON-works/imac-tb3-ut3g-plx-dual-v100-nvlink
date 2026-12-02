# Separate explicit test-signing & local certificate trust manager.
# Never modifies BootOrder or touches macOS/OpenCore EFI boot entries.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet("status", "enable", "disable")]
    [string]$Action,

    [switch]$ConfirmAction,
    [string]$CerPath = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_v100_common.ps1")

$driverRoot = Get-V100DriverRoot
if (-not $CerPath) {
    $CerPath = Join-Path $driverRoot "build\cert\V100BridgeRequirements-Test.cer"
}

$backupDir = "C:\V100Tests\driver-backups"
New-Item -ItemType Directory -Path $backupDir -Force | Out-Null

$sec = Get-V100SecurityAndBootState
$rootCerts = @(Get-ChildItem "Cert:\LocalMachine\Root" | Where-Object { $_.Subject -like "*V100BridgeRequirements*" })
$pubCerts  = @(Get-ChildItem "Cert:\LocalMachine\TrustedPublisher" | Where-Object { $_.Subject -like "*V100BridgeRequirements*" })

if ($Action -eq "status") {
    [pscustomobject][ordered]@{
        secure_boot_enabled = $sec.secure_boot_enabled
        testsigning_on      = $sec.testsigning_on
        root_certs          = @($rootCerts | ForEach-Object { $_.Thumbprint })
        trusted_publishers  = @($pubCerts | ForEach-Object { $_.Thumbprint })
    } | ConvertTo-Json -Depth 4
    exit 0
}

if (-not $ConfirmAction) {
    throw "Refusing '$Action' without explicit -ConfirmAction switch."
}

$ts = (Get-Date).ToUniversalTime().ToString("yyyyMMddTHHmmssZ")
Set-Content -Path (Join-Path $backupDir "${ts}_bcdedit_before_trust.txt") -Value $sec.bcdedit_current -Encoding UTF8

if ($Action -eq "enable") {
    if ($sec.secure_boot_enabled -eq $true) {
        throw "Secure Boot is ENABLED; test-signed drivers cannot load cleanly with Secure Boot on."
    }
    if (-not (Test-Path $CerPath)) {
        throw "Local certificate not found: $CerPath. Run build_and_sign.ps1 first."
    }

    Write-Host "Importing test cert into LocalMachine\Root and LocalMachine\TrustedPublisher..."
    Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null

    if (-not $sec.testsigning_on) {
        Write-Host "Enabling bcdedit /set {current} testsigning on..."
        & bcdedit /set "{current}" testsigning on
        if ($LASTEXITCODE -ne 0) { throw "bcdedit testsigning on failed ($LASTEXITCODE)" }
        Write-Host "REBOOT REQUIRED for testsigning=on to take effect."
    } else {
        Write-Host "testsigning is already ON for {current}."
    }
} elseif ($Action -eq "disable") {
    foreach ($c in ($rootCerts + $pubCerts)) {
        Remove-Item -Path $c.PSPath -Force
    }
    & bcdedit /set "{current}" testsigning off
    if ($LASTEXITCODE -ne 0) { throw "bcdedit testsigning off failed ($LASTEXITCODE)" }
    Write-Host "Test certificates removed and testsigning set OFF for {current}."
}

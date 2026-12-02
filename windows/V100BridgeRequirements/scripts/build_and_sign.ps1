# Compiles V100BridgeRequirements.sys + v100_diag_read.exe and creates a locally signed driver package.
# SAFETY: Does NOT trust the cert into LocalMachine stores and does NOT touch bcdedit or PnP device installation.
[CmdletBinding()]
param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [string]$LocalBuildReport = "C:\V100Tests\trackD_build_report.json",
    [string]$SharedMirrorReport = "D:\v100-logs\windows\trackD_build_report.json"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_v100_common.ps1")

$driverRoot = Get-V100DriverRoot
$tc = Find-V100Toolchain
if (-not $tc.ready_to_build) {
    throw "Required WDK/VS toolchain components missing. Run discover_toolchain.ps1 first and propose installation."
}

$vcxproj = Join-Path $driverRoot "V100BridgeRequirements.vcxproj"
$infSrc  = Join-Path $driverRoot "V100BridgeRequirements.inf"
$pkgDir  = Join-Path $driverRoot "build\package\x64\$Configuration"
$certDir = Join-Path $driverRoot "build\cert"
New-Item -ItemType Directory -Path $pkgDir -Force | Out-Null
New-Item -ItemType Directory -Path $certDir -Force | Out-Null

Write-Host "[1/6] Building V100BridgeRequirements.sys (x64|$Configuration) via MSBuild..."
& $tc.msbuild $vcxproj "/p:Configuration=$Configuration" "/p:Platform=x64" "/m" "/v:minimal"
if ($LASTEXITCODE -ne 0) { throw "MSBuild failed with exit code $LASTEXITCODE" }

$sysOut = Join-Path $driverRoot "build\x64\$Configuration\V100BridgeRequirements.sys"
$pdbOut = Join-Path $driverRoot "build\x64\$Configuration\V100BridgeRequirements.pdb"
if (-not (Test-Path $sysOut)) { throw "Expected driver binary missing: $sysOut" }

Copy-Item $sysOut $pkgDir -Force
if (Test-Path $pdbOut) { Copy-Item $pdbOut $pkgDir -Force }
Copy-Item $infSrc $pkgDir -Force

Write-Host "[2/6] Building user-mode diagnostics CLI v100_diag_read.exe..."
if (-not $tc.cl_exe) { throw "x64 cl.exe not found; cannot compile v100_diag_read.exe" }

if ($env:WDKContentRoot -and $env:INCLUDE -and $env:LIB) {
    $v = $tc.latest_wdk_ver
    $env:INCLUDE = @(
        $env:INCLUDE,
        (Join-Path $env:WDKContentRoot "Include\$v\ucrt"),
        (Join-Path $env:WDKContentRoot "Include\$v\um"),
        (Join-Path $env:WDKContentRoot "Include\$v\shared")
    ) -join ";"
    $env:LIB = @(
        $env:LIB,
        (Join-Path $env:WDKContentRoot "Lib\$v\ucrt\x64"),
        (Join-Path $env:WDKContentRoot "Lib\$v\um\x64")
    ) -join ";"
    Write-Host "  Using active EWDK INCLUDE/LIB environment + WDK $v UCRT/UM."
} elseif ($tc.vs_install_path) {
    $kitsRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
    $sdkUmVer = Get-ChildItem (Join-Path $kitsRoot "Include") -Directory |
        Where-Object { Test-Path (Join-Path $_.FullName "um\windows.h") } |
        Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
    $vcToolsRoot = Join-Path $tc.vs_install_path "VC\Tools\MSVC"
    $vcVerDir = Get-ChildItem $vcToolsRoot -Directory | Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty FullName

    $env:INCLUDE = @(
        (Join-Path $vcVerDir "include"),
        (Join-Path $kitsRoot "Include\$sdkUmVer\ucrt"),
        (Join-Path $kitsRoot "Include\$sdkUmVer\um"),
        (Join-Path $kitsRoot "Include\$sdkUmVer\shared")
    ) -join ";"
    $env:LIB = @(
        (Join-Path $vcVerDir "lib\x64"),
        (Join-Path $kitsRoot "Lib\$sdkUmVer\ucrt\x64"),
        (Join-Path $kitsRoot "Lib\$sdkUmVer\um\x64")
    ) -join ";"
} elseif (-not $env:INCLUDE -or -not $env:LIB) {
    throw "Neither Visual Studio install path nor active EWDK INCLUDE/LIB environment detected for cl.exe."
}

$diagExe = Join-Path $pkgDir "v100_diag_read.exe"
$toolObjDir = Join-Path $driverRoot "build\obj\tools\"
New-Item -ItemType Directory -Path $toolObjDir -Force | Out-Null
$toolSrc = Join-Path $driverRoot "tools\v100_diag_read.c"
$polSrc  = Join-Path $driverRoot "v100_req_policy.c"
& $tc.cl_exe /nologo /W4 /WX /O2 "/Fe:$diagExe" "/Fo:$toolObjDir" $toolSrc $polSrc
if ($LASTEXITCODE -ne 0) { throw "cl.exe failed compiling v100_diag_read.exe (exit=$LASTEXITCODE)" }

Write-Host "[3/6] Generating catalog via Inf2Cat..."
& $tc.inf2cat "/driver:$pkgDir" "/os:10_X64"
if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed with exit code $LASTEXITCODE" }
$catOut = Join-Path $pkgDir "V100BridgeRequirements.cat"
if (-not (Test-Path $catOut)) { throw "Expected catalog file missing: $catOut" }

if ($tc.infverif) {
    Write-Host "[4/6] Running InfVerif check..."
    & $tc.infverif /v /w (Join-Path $pkgDir "V100BridgeRequirements.inf")
    if ($LASTEXITCODE -ne 0) { throw "InfVerif reported failure (exit=$LASTEXITCODE)" }
} else {
    Write-Host "[4/6] InfVerif.exe not installed; skipping standalone InfVerif check."
}

Write-Host "[5/6] Preparing local test signing PFX (without modifying LocalMachine trust stores)..."
$pfxPath = Join-Path $certDir "V100BridgeRequirements-Test.pfx"
$cerPath = Join-Path $certDir "V100BridgeRequirements-Test.cer"
$pfxPass = if ($env:V100_PFX_PASSWORD) { $env:V100_PFX_PASSWORD } else { [Guid]::NewGuid().ToString("N") }
$secPass = ConvertTo-SecureString -String $pfxPass -Force -AsPlainText

if (-not (Test-Path $pfxPath)) {
    # Create temporary self-signed cert in CurrentUser\My, export to local PFX+CER, then remove from CurrentUser\My
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject "CN=V100BridgeRequirements-LocalTest" `
        -KeyAlgorithm RSA `
        -KeyLength 2048 `
        -HashAlgorithm SHA256 `
        -CertStoreLocation "Cert:\CurrentUser\My" `
        -KeyExportPolicy Exportable `
        -NotAfter (Get-Date).AddYears(2)
    Export-PfxCertificate -Cert $cert -FilePath $pfxPath -Password $secPass | Out-Null
    Export-Certificate -Cert $cert -FilePath $cerPath | Out-Null
    Remove-Item -Path $cert.PSPath -Force
}

Write-Host "[6/6] Signing .sys and .cat with local test certificate..."
& $tc.signtool sign /fd SHA256 /f $pfxPath /p $pfxPass /v (Join-Path $pkgDir "V100BridgeRequirements.sys")
if ($LASTEXITCODE -ne 0) { throw "SignTool failed on .sys" }
& $tc.signtool sign /fd SHA256 /f $pfxPath /p $pfxPass /v $catOut
if ($LASTEXITCODE -ne 0) { throw "SignTool failed on .cat" }

# Local chain verify (without trusting Root yet: use /kp or inspect Authenticode signature fields)
$sigSys = Get-AuthenticodeSignature -FilePath (Join-Path $pkgDir "V100BridgeRequirements.sys")
$sigCat = Get-AuthenticodeSignature -FilePath $catOut
$hashes = @{}
foreach ($f in @("V100BridgeRequirements.sys", "V100BridgeRequirements.inf", "V100BridgeRequirements.cat", "v100_diag_read.exe")) {
    $fp = Join-Path $pkgDir $f
    $hashes[$f] = (Get-FileHash -Path $fp -Algorithm SHA256).Hash
}

$buildReport = [ordered]@{
    timestamp_utc     = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    configuration     = $Configuration
    package_dir       = $pkgDir
    local_cer_path    = $cerPath
    sha256            = $hashes
    sys_signature     = [ordered]@{
        status         = $sigSys.Status.ToString()
        subject        = $sigSys.SignerCertificate.Subject
        thumbprint     = $sigSys.SignerCertificate.Thumbprint
        digest_alg     = $sigSys.SignerCertificate.SignatureAlgorithm.FriendlyName
    }
    cat_signature     = [ordered]@{
        status         = $sigCat.Status.ToString()
        thumbprint     = $sigCat.SignerCertificate.Thumbprint
    }
    note              = "Untrusted root status is EXPECTED until trust_and_testsign.ps1 -Action enable is explicitly approved."
}

Write-V100JsonReport -Object $buildReport -LocalPath $LocalBuildReport -SharedMirrorPath $SharedMirrorReport
Write-Host "Build & local signing succeeded -> $pkgDir"
Write-Host ("  .sys Signer Thumbprint : {0} (Status={1})" -f $sigSys.SignerCertificate.Thumbprint, $sigSys.Status)
Write-Host ("  .sys SHA256            : {0}" -f $hashes["V100BridgeRequirements.sys"])

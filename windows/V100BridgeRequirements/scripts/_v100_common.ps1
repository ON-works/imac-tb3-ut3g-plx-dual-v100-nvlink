# Shared helpers for V100BridgeRequirements build, discovery, and lifecycle scripts.
Set-StrictMode -Version Latest

function Get-V100DriverRoot {
    return (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
}

function Find-V100Toolchain {
    $result = [ordered]@{
        vswhere            = $null
        vs_install_path    = $null
        msbuild            = $null
        cl_exe             = $null
        cl_amd64_dir       = $null
        wdk_versions       = @()
        latest_wdk_ver     = $null
        inf2cat            = $null
        signtool           = $null
        infverif           = $null
        ewdk_drives        = @()
        has_wdk_km_headers = $false
        ready_to_build     = $false
    }

    # If running inside an active EWDK shell (SetupBuildEnv.cmd), prefer the active EWDK tools on PATH.
    if ($env:WDKContentRoot) {
        $cmdMsb = Get-Command MSBuild.exe -ErrorAction SilentlyContinue
        if ($cmdMsb) { $result.msbuild = $cmdMsb.Source }
        $cmdCl = Get-Command cl.exe -ErrorAction SilentlyContinue
        if ($cmdCl) { $result.cl_exe = $cmdCl.Source; $result.cl_amd64_dir = Split-Path $cmdCl.Source -Parent }
        foreach ($toolProp in @(
            @{ prop = "signtool"; cmd = "signtool.exe" },
            @{ prop = "inf2cat";  cmd = "inf2cat.exe" },
            @{ prop = "infverif"; cmd = "InfVerif.exe" }
        )) {
            $foundCmd = Get-Command $toolProp.cmd -ErrorAction SilentlyContinue
            if ($foundCmd) { $result[$toolProp.prop] = $foundCmd.Source }
        }
        $ewdkInc = Join-Path $env:WDKContentRoot "Include"
        if (Test-Path $ewdkInc) {
            $kmVers = Get-ChildItem -Path $ewdkInc -Directory -ErrorAction SilentlyContinue |
                Where-Object { Test-Path (Join-Path $_.FullName "km\ntddk.h") } |
                Sort-Object Name -Descending
            if ($kmVers) {
                $result.wdk_versions = @($kmVers | ForEach-Object { $_.Name })
                $result.latest_wdk_ver = $result.wdk_versions[0]
                $result.has_wdk_km_headers = $true

                $v = $result.latest_wdk_ver
                $st = Join-Path $env:WDKContentRoot "bin\$v\x64\signtool.exe"
                if (Test-Path $st) { $result.signtool = $st }
                foreach ($i2cArch in @("x64", "x86")) {
                    $i2c = Join-Path $env:WDKContentRoot "bin\$v\$i2cArch\inf2cat.exe"
                    if (Test-Path $i2c) { $result.inf2cat = $i2c; break }
                }
                $iv = Join-Path $env:WDKContentRoot "Tools\$v\x64\infverif.exe"
                if (Test-Path $iv) { $result.infverif = $iv }
            }
        }
    }

    $vswhereCandidates = @(
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe",
        "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
    )
    foreach ($c in $vswhereCandidates) {
        if (Test-Path $c) { $result.vswhere = $c; break }
    }

    if (-not $env:WDKContentRoot -and $result.vswhere) {
        $vsPath = (& $result.vswhere -latest -products * -property installationPath 2>$null | Select-Object -First 1)
        if ($vsPath -and (Test-Path $vsPath)) {
            $result.vs_install_path = $vsPath.Trim()
            $msb = & $result.vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\amd64\MSBuild.exe" 2>$null | Select-Object -First 1
            if (-not $msb) {
                $msb = & $result.vswhere -latest -products * -find "MSBuild\**\Bin\MSBuild.exe" 2>$null | Select-Object -First 1
            }
            if ($msb -and (Test-Path $msb)) { $result.msbuild = $msb.Trim() }

            $vcToolsRoot = Join-Path $result.vs_install_path "VC\Tools\MSVC"
            if (Test-Path $vcToolsRoot) {
                $cl = Get-ChildItem -Path $vcToolsRoot -Filter "cl.exe" -Recurse -ErrorAction SilentlyContinue |
                    Where-Object { $_.FullName -match "\\Hostx64\\x64\\cl\.exe$" } |
                    Sort-Object FullName -Descending | Select-Object -First 1
                if ($cl) {
                    $result.cl_exe = $cl.FullName
                    $result.cl_amd64_dir = $cl.DirectoryName
                }
            }
        }
    }

    if (-not $result.msbuild) {
        $cmdMsb = Get-Command MSBuild.exe -ErrorAction SilentlyContinue
        if ($cmdMsb) { $result.msbuild = $cmdMsb.Source }
    }
    if (-not $result.cl_exe) {
        $cmdCl = Get-Command cl.exe -ErrorAction SilentlyContinue
        if ($cmdCl) { $result.cl_exe = $cmdCl.Source; $result.cl_amd64_dir = Split-Path $cmdCl.Source -Parent }
    }

    $kitsRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
    if (-not $env:WDKContentRoot -and (Test-Path (Join-Path $kitsRoot "Include"))) {
        $kmVers = Get-ChildItem -Path (Join-Path $kitsRoot "Include") -Directory -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName "km\ntddk.h") } |
            Sort-Object Name -Descending
        if ($kmVers) {
            $result.wdk_versions = @($kmVers | ForEach-Object { $_.Name })
            $result.latest_wdk_ver = $result.wdk_versions[0]
            $result.has_wdk_km_headers = $true
        }
    }

    $binBase = Join-Path $kitsRoot "bin"
    if (-not $env:WDKContentRoot -and (Test-Path $binBase)) {
        $st = Get-ChildItem -Path $binBase -Filter "signtool.exe" -Recurse -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\x64\\signtool\.exe$" } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($st) { $result.signtool = $st.FullName }

        $i2c = Get-ChildItem -Path $binBase -Filter "inf2cat.exe" -Recurse -ErrorAction SilentlyContinue |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($i2c) { $result.inf2cat = $i2c.FullName }

        $iv = Get-ChildItem -Path $kitsRoot -Filter "InfVerif.exe" -Recurse -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\x64\\InfVerif\.exe$" } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($iv) { $result.infverif = $iv.FullName }
    }

    if (-not $result.has_wdk_km_headers -and $env:WDKContentRoot) {
        $ewdkInc = Join-Path $env:WDKContentRoot "Include"
        if (Test-Path $ewdkInc) {
            $kmVers = Get-ChildItem -Path $ewdkInc -Directory -ErrorAction SilentlyContinue |
                Where-Object { Test-Path (Join-Path $_.FullName "km\ntddk.h") } |
                Sort-Object Name -Descending
            if ($kmVers) {
                $result.wdk_versions = @($kmVers | ForEach-Object { $_.Name })
                $result.latest_wdk_ver = $result.wdk_versions[0]
                $result.has_wdk_km_headers = $true

                $v = $result.latest_wdk_ver
                $st = Join-Path $env:WDKContentRoot "bin\$v\x64\signtool.exe"
                if (Test-Path $st) { $result.signtool = $st }
                foreach ($i2cArch in @("x64", "x86")) {
                    $i2c = Join-Path $env:WDKContentRoot "bin\$v\$i2cArch\inf2cat.exe"
                    if (Test-Path $i2c) { $result.inf2cat = $i2c; break }
                }
                $iv = Join-Path $env:WDKContentRoot "Tools\$v\x64\infverif.exe"
                if (Test-Path $iv) { $result.infverif = $iv }
            }
        }
    }

    foreach ($toolProp in @(
        @{ prop = "signtool"; cmd = "signtool.exe" },
        @{ prop = "inf2cat";  cmd = "inf2cat.exe" },
        @{ prop = "infverif"; cmd = "InfVerif.exe" }
    )) {
        if (-not $result[$toolProp.prop]) {
            $foundCmd = Get-Command $toolProp.cmd -ErrorAction SilentlyContinue
            if ($foundCmd) { $result[$toolProp.prop] = $foundCmd.Source }
        }
    }

    foreach ($drv in [System.IO.DriveInfo]::GetDrives()) {
        try {
            $ePath = Join-Path $drv.RootDirectory.FullName "BuildEnv\SetupBuildEnv.cmd"
            if (Test-Path $ePath) { $result.ewdk_drives += $drv.RootDirectory.FullName }
        } catch {}
    }

    $result.ready_to_build = [bool]($result.msbuild -and $result.has_wdk_km_headers -and $result.signtool -and $result.inf2cat)
    return [pscustomobject]$result
}

function Get-V100SecurityAndBootState {
    $secBoot = $null
    try { $secBoot = Confirm-SecureBootUEFI } catch { $secBoot = "Unavailable ($($_.Exception.Message))" }

    $testSignOn = $false
    $bcdOut = @()
    try {
        $bcdOut = & bcdedit /enum "{current}" 2>&1
        foreach ($line in $bcdOut) {
            if ($line -match "^\s*testsigning\s+Yes\s*$") { $testSignOn = $true }
        }
    } catch {}

    $dg = $null
    try {
        $dg = Get-CimInstance -Namespace "root\Microsoft\Windows\DeviceGuard" -ClassName "Win32_DeviceGuard" -ErrorAction Stop |
            Select-Object SecurityServicesRunning, SecurityServicesConfigured, VirtualizationBasedSecurityStatus
    } catch {}

    return [pscustomobject][ordered]@{
        secure_boot_enabled = $secBoot
        testsigning_on      = $testSignOn
        device_guard        = $dg
        bcdedit_current     = ($bcdOut -join "`n")
    }
}

function Get-V100SwitchRegInstances {
    $targets = @(
        @{ label = "8086:15D3 (Alpine Ridge Root Ports)"; pattern = "PCI\VEN_8086&DEV_15D3*" },
        @{ label = "1B21:2461 (ASMedia ASM2464/2461 Switch)"; pattern = "PCI\VEN_1B21&DEV_2461*" },
        @{ label = "10B5:8749 (PLX PEX8749 Switch)"; pattern = "PCI\VEN_10B5&DEV_8749*" },
        @{ label = "10DE:1DF2 (Tesla V100-SXM2-32GB)"; pattern = "PCI\VEN_10DE&DEV_1DF2*" }
    )
    $rows = @()
    $pciBase = "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI"
    foreach ($t in $targets) {
        $hwKeys = Get-ChildItem -Path $pciBase -ErrorAction SilentlyContinue |
            Where-Object { ("PCI\" + $_.PSChildName) -like $t.pattern }
        foreach ($hk in $hwKeys) {
            foreach ($inst in (Get-ChildItem -Path $hk.PSPath -ErrorAction SilentlyContinue)) {
                $props = Get-ItemProperty -Path $inst.PSPath -ErrorAction SilentlyContinue
                $getProp = { param($obj, $name) if ($obj -and $obj.PSObject.Properties[$name]) { $obj.$name } else { $null } }
                $rows += [pscustomobject][ordered]@{
                    group         = $t.label
                    instance_path = "PCI\$($hk.PSChildName)\$($inst.PSChildName)"
                    service       = (& $getProp $props "Service")
                    upper_filters = (& $getProp $props "UpperFilters")
                    lower_filters = (& $getProp $props "LowerFilters")
                    location_info = (& $getProp $props "LocationInformation")
                }
            }
        }
    }
    return $rows
}

function Write-V100JsonReport {
    param(
        [Parameter(Mandatory = $true)] $Object,
        [Parameter(Mandatory = $true)] [string]$LocalPath,
        [string]$SharedMirrorPath = ""
    )
    $dir = Split-Path $LocalPath -Parent
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
    $json = $Object | ConvertTo-Json -Depth 6
    Set-Content -Path $LocalPath -Value $json -Encoding UTF8
    if ($SharedMirrorPath) {
        $sdir = Split-Path $SharedMirrorPath -Parent
        if (-not (Test-Path $sdir)) { New-Item -ItemType Directory -Path $sdir -Force | Out-Null }
        Set-Content -Path $SharedMirrorPath -Value $json -Encoding UTF8
    }
}

<#
.SYNOPSIS
    Toggle NVIDIA Tesla PG503-216 (V100-SXM2-32GB) GPUs between WDDM (Gaming/DirectX/Vulkan)
    and TCC (290 GB/s NVLink CUDA Compute) on stock WHQL NVIDIA 539.41.

    Note: Because the PLX PEX8749 can enumerate the two V100s on different downstream
    slot/bus paths across cold boots, WDDM and TCC modes update ALL 10DE:1DF2 class
    subkeys so the chosen mode persists reliably across every reboot.

.PARAMETER Mode
    WDDM   - Set ALL 10DE:1DF2 V100 class keys to WDDM + Windows Hybrid Render Offload.
    TCC    - Restore ALL 10DE:1DF2 V100 class keys to stock WHQL 539.41 TCC mode (290 GB/s NVLink P2P).
    Hybrid - Set first active V100 GPU to WDDM and remaining active V100 GPU(s) to TCC.
    Status - Show current active registry & nvidia-smi driver model without making changes.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('WDDM', 'TCC', 'Hybrid', 'Status')]
    [string]$Mode,

    [switch]$ApplyNow,
    [switch]$ForceLiveSwitch
)

$ErrorActionPreference = 'Stop'
$classRoot = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'
$interlockLog = 'D:\v100-logs\windows\v100_mode_interlock.log'
$lockFile     = 'D:\v100-logs\scripts\v100_workload.lock'

function Test-V100WorkloadLock {
    $held = $false
    $detail = ''
    try {
        $m = [System.Threading.Mutex]::OpenExisting('Global\V100WorkloadActive')
        try {
            $got = $m.WaitOne(0)
            if ($got) { $m.ReleaseMutex() } else { $held = $true }
        } catch [System.Threading.AbandonedMutexException] {
            $m.ReleaseMutex()
        } finally {
            $m.Dispose()
        }
    } catch {}
    if (Test-Path $lockFile) {
        try {
            $info = Get-Content $lockFile -Raw | ConvertFrom-Json
            $alive = @($info.LauncherPid, $info.ChildPid) | Where-Object { $_ -and (Get-Process -Id $_ -ErrorAction SilentlyContinue) }
            if ($alive.Count -gt 0) {
                $held = $true
                $detail = "LauncherPid=$($info.LauncherPid) ChildPid=$($info.ChildPid) Command=$($info.Command)"
            }
        } catch {}
    }
    return [pscustomobject]@{ Held = $held; Detail = $detail }
}

# Active (Status = OK) 10DE:1DF2 keys on this boot
$activeKeys = @(Get-PnpDevice -Class Display -Status OK | Where-Object {
    $_.InstanceId -match 'VEN_10DE&DEV_1DF2'
} | ForEach-Object {
    $drvKey = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_Driver' -ErrorAction SilentlyContinue).Data
    ($drvKey -split '\\')[-1]
} | Sort-Object -Unique)

# All 10DE:1DF2 class subkeys (covers every PLX slot enumeration across reboots)
$allV100Keys = @(Get-ChildItem $classRoot -ErrorAction SilentlyContinue | Where-Object {
    $_.PSChildName -match '^\d{4}$'
} | ForEach-Object {
    $p = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
    if ($p.MatchingDeviceId -match '1df2') {
        [PSCustomObject]@{
            SubKey  = $_.PSChildName
            RegPath = $_.PSPath
            Active  = ($activeKeys -contains $_.PSChildName)
        }
    }
} | Sort-Object SubKey)

if ($allV100Keys.Count -eq 0) {
    throw "No NVIDIA Tesla V100 (10DE:1DF2) display class keys found!"
}

function Show-V100RegistryState {
    param($Keys)
    $Keys | ForEach-Object {
        $p = Get-ItemProperty -Path $_.RegPath -ErrorAction SilentlyContinue
        [PSCustomObject]@{
            SubKey               = $_.SubKey
            Active               = $_.Active
            DriverVersion        = $p.DriverVersion
            AdapterType          = $p.AdapterType
            EnableMsHybrid       = $p.EnableMsHybrid
            GridLicensedFeatures = $p.GridLicensedFeatures
            FeatureScore         = $p.FeatureScore
            TargetMode           = if ($p.AdapterType -eq 1) { 'WDDM' } else { 'TCC' }
        }
    } | Format-Table -AutoSize
}

if ($Mode -eq 'Status') {
    Write-Output "=== V100 Display Class Registry Configuration (Active on this boot: $($activeKeys -join ', ')) ==="
    Show-V100RegistryState -Keys ($allV100Keys | Where-Object { $_.Active })
    Write-Output "=== Live nvidia-smi Driver Model ==="
    nvidia-smi --query-gpu=index,pci.bus_id,name,driver_model.current,driver_model.pending --format=csv
    exit 0
}

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    throw "Please run this script in an elevated (Administrator) PowerShell terminal."
}

# Workload Interlock Guard: refuse any mode change or GPU restart while a locked workload is active
$wl = Test-V100WorkloadLock
if ($wl.Held) {
    $msg = "DEFERRED_WORKLOAD_ACTIVE | RequestedMode=$Mode | ApplyNow=$ApplyNow | ActiveWorkload=$($wl.Detail)"
    Add-Content -Path $interlockLog -Value ("{0} | {1}" -f (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ"), $msg) -Encoding UTF8 -ErrorAction SilentlyContinue
    Write-Error "Refusing V100 mode switch ($Mode) because a locked GPU workload is active: $($wl.Detail)"
    exit 3
}

if ($ApplyNow -and -not $ForceLiveSwitch) {
    Write-Warning "Reboot-based mode switching is recommended (live -ApplyNow coincided with a 0x50 crash on 539.72). Staging registry for next reboot; pass -ApplyNow -ForceLiveSwitch only if you explicitly want a live restart."
    $ApplyNow = $false
}

$targets = if ($Mode -eq 'Hybrid') { @($allV100Keys | Where-Object { $_.Active }) } else { $allV100Keys }

for ($i = 0; $i -lt $targets.Count; $i++) {
    $k = $targets[$i]
    $wantWddm = ($Mode -eq 'WDDM') -or ($Mode -eq 'Hybrid' -and $i -eq 0)

    if ($wantWddm) {
        Set-ItemProperty -Path $k.RegPath -Name 'AdapterType'          -Type DWord -Value 1
        Set-ItemProperty -Path $k.RegPath -Name 'EnableMsHybrid'       -Type DWord -Value 1
        Set-ItemProperty -Path $k.RegPath -Name 'GridLicensedFeatures' -Type DWord -Value 7
        Set-ItemProperty -Path $k.RegPath -Name 'FeatureScore'         -Type DWord -Value 209
    } else {
        Set-ItemProperty -Path $k.RegPath -Name 'AdapterType'          -Type DWord -Value 2
        Set-ItemProperty -Path $k.RegPath -Name 'FeatureScore'         -Type DWord -Value 207
        Remove-ItemProperty -Path $k.RegPath -Name 'EnableMsHybrid'       -ErrorAction SilentlyContinue
        Remove-ItemProperty -Path $k.RegPath -Name 'GridLicensedFeatures' -ErrorAction SilentlyContinue
    }
}

Write-Output "Updated $($targets.Count) V100 class key(s) -> Mode: $Mode"
Write-Output "`n=== Active V100 Keys After Update ==="
Show-V100RegistryState -Keys ($allV100Keys | Where-Object { $_.Active })

try { Write-VolumeCache -DriveLetter C -ErrorAction SilentlyContinue } catch {}
try { Write-VolumeCache -DriveLetter D -ErrorAction SilentlyContinue } catch {}

if ($ApplyNow) {
    if ($Mode -eq 'WDDM' -or $Mode -eq 'Hybrid') {
        # Prevent NVDisplay.ContainerLocalSystem from polling PCIe 0xF00 during WDDM 3D load (prevents 0x101 BSOD)
        Stop-Service 'NVDisplay.ContainerLocalSystem' -Force -ErrorAction SilentlyContinue
        Write-Output "Stopped NVDisplay.ContainerLocalSystem for stable WDDM rendering."
    }
    Write-Output "`nApplying $Mode live (restarting one V100 at a time so nvlddmkm never unloads)..."
    $liveDevs = @(Get-PnpDevice -Class Display -Status OK | Where-Object { $_.InstanceId -match 'VEN_10DE&DEV_1DF2' })
    foreach ($dev in $liveDevs) {
        Write-Output "  Restarting $($dev.InstanceId)..."
        Disable-PnpDevice -InstanceId $dev.InstanceId -Confirm:$false
        Start-Sleep -Seconds 2
        Enable-PnpDevice -InstanceId $dev.InstanceId -Confirm:$false
        Start-Sleep -Seconds 3
    }
    if ($Mode -eq 'WDDM' -or $Mode -eq 'Hybrid') {
        Stop-Service 'NVDisplay.ContainerLocalSystem' -Force -ErrorAction SilentlyContinue
    }
    Write-Output "`n=== Live nvidia-smi After ApplyNow ==="
    nvidia-smi --query-gpu=index,pci.bus_id,name,driver_model.current,driver_model.pending --format=csv
} else {
    Write-Output "Done! Reboot Windows 11 (or re-run with -ApplyNow) for the new mode ($Mode) to take effect."
}

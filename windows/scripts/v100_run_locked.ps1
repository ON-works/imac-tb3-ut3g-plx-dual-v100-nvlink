<#
.SYNOPSIS
    Pre-launch readiness gate and OS-backed workload interlock for Dual Tesla V100 workloads.
    - Read-only readiness checks:
      1. Both V100 adapters (PCI\VEN_10DE&DEV_1DF2) are present, OK (Code 0), on expected driver (539.41)
         and expected mode (TCC/WDDM/Hybrid).
      2. No active driver install (drvinst.exe) and no unclosed SetupAPI install section for VEN_10DE&DEV_1DF2.
      3. No recent Kernel-PnP ID 430 (DEV_1DF2), UserPnp ID 20003 (nvlddmkm), or System Event 1020
         (ACPI\PNP0A08\0 or DEV_1DF2/nvlddmkm resource rebalance) within QuietWindowSec (default 30s).
    - Optional -WaitReadySec (e.g. 180) polls every 5s until post-boot device activity settles
      (a fixed 60s delay is too short when dual-V100 installs run ~109s post-boot).
    - Never auto-repairs, rescans, or restarts devices on failure: logs and withholds work.
    - Holds named OS mutex Global\V100WorkloadActive + lock metadata file for the lifetime
      of the launched workload.
#>
[CmdletBinding()]
param(
    [ValidateSet('TCC', 'WDDM', 'Hybrid')]
    [string]$ExpectedMode = 'TCC',

    [string]$ExpectedDriver = '539.41',

    [int]$QuietWindowSec = 30,

    [int]$WaitReadySec = 0,

    [switch]$CheckOnly,

    [string]$Command = '',

    [string[]]$Arguments = @()
)

$ErrorActionPreference = 'Stop'
$logFile  = 'D:\v100-logs\windows\v100_mode_interlock.log'
$lockFile = 'D:\v100-logs\scripts\v100_workload.lock'

function Write-InterlockLog([string]$Msg) {
    $line = ("{0} | {1}" -f (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ"), $Msg)
    Add-Content -Path $logFile -Value $line -Encoding UTF8 -ErrorAction SilentlyContinue
}

function Test-V100Readiness {
    $failures = New-Object System.Collections.Generic.List[string]
    $gpuRows  = @()

    $v100Devs = @(Get-PnpDevice -PresentOnly -Class Display -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -match 'VEN_10DE&DEV_1DF2'
    })
    $okDevs = @($v100Devs | Where-Object { $_.Status -eq 'OK' })
    if ($okDevs.Count -ne 2) {
        $failures.Add("Expected 2 present OK V100 adapters, found $($okDevs.Count) (total present: $($v100Devs.Count))")
    }

    # Check active driver install process
    $drvInst = @(Get-Process -Name 'drvinst' -ErrorAction SilentlyContinue)
    if ($drvInst.Count -gt 0) {
        $failures.Add("drvinst.exe is currently running (PIDs: $(($drvInst.Id) -join ','))")
    }

    # Check SetupAPI tail for an unclosed V100 Device Install section
    $saPath = 'C:\Windows\INF\setupapi.dev.log'
    if (Test-Path $saPath) {
        $tail = Get-Content -Path $saPath -Tail 250 -ErrorAction SilentlyContinue
        $openV100 = $false
        foreach ($l in $tail) {
            if ($l -match '^>>>\s+\[Device Install.*VEN_10DE&DEV_1DF2') { $openV100 = $true }
            elseif ($openV100 -and $l -match '^<<<\s+Section end') { $openV100 = $false }
        }
        if ($openV100) {
            $failures.Add("setupapi.dev.log shows an unclosed VEN_10DE&DEV_1DF2 Device Install section")
        }
    }

    # Check for recent late NVIDIA install or GPU-associated root rebalance within QuietWindowSec
    $recentSince = (Get-Date).AddSeconds(-$QuietWindowSec)
    $recent430 = @(Get-WinEvent -FilterHashtable @{ LogName = 'Microsoft-Windows-Kernel-PnP/Configuration'; Id = 430; StartTime = $recentSince } -ErrorAction SilentlyContinue | Where-Object { $_.Message -match 'DEV_1DF2' })
    if ($recent430.Count -gt 0) {
        $failures.Add("Recent Kernel-PnP ID 430 (requires further installation) for DEV_1DF2 within last ${QuietWindowSec}s")
    }
    $recent20003 = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 20003; StartTime = $recentSince } -ErrorAction SilentlyContinue | Where-Object { $_.Message -match 'nvlddmkm|DEV_1DF2' })
    if ($recent20003.Count -gt 0) {
        $failures.Add("Recent UserPnp ID 20003 (nvlddmkm service install) within last ${QuietWindowSec}s")
    }
    $recent1020 = @(Get-WinEvent -FilterHashtable @{ LogName = 'Microsoft-Windows-Kernel-PnP/Device Management'; Id = 1020; StartTime = $recentSince } -ErrorAction SilentlyContinue | Where-Object { $_.Message -match 'ACPI\\PNP0A08\\0|DEV_1DF2|nvlddmkm' })
    if ($recent1020.Count -gt 0) {
        $failures.Add("Recent Kernel-PnP/DM Event 1020 (GPU/root resource rebalance) within last ${QuietWindowSec}s")
    }

    # Check live nvidia-smi driver version & mode
    if (Get-Command nvidia-smi -ErrorAction SilentlyContinue) {
        $rawSmi = & nvidia-smi --query-gpu=index,pci.bus_id,driver_version,driver_model.current --format=csv,noheader,nounits 2>&1
        if ($LASTEXITCODE -ne 0) {
            $failures.Add("nvidia-smi failed (exit $LASTEXITCODE)")
        } else {
            foreach ($r in $rawSmi) {
                $parts = ($r -split ',') | ForEach-Object { $_.Trim() }
                if ($parts.Count -ge 4) {
                    $gpuRows += [pscustomobject]@{ Index=$parts[0]; BusId=$parts[1]; Driver=$parts[2]; Mode=$parts[3] }
                }
            }
            if ($gpuRows.Count -ne 2) {
                $failures.Add("nvidia-smi reported $($gpuRows.Count) GPUs (expected 2)")
            } else {
                foreach ($g in $gpuRows) {
                    if ($g.Driver -ne $ExpectedDriver) {
                        $failures.Add("GPU $($g.Index) ($($g.BusId)) driver=$($g.Driver) != expected $ExpectedDriver")
                    }
                }
                $modes = @($gpuRows | Select-Object -ExpandProperty Mode)
                if ($ExpectedMode -eq 'TCC' -and (($modes | Where-Object { $_ -eq 'TCC' }).Count -ne 2)) {
                    $failures.Add("Expected Dual-TCC, got modes: $($modes -join ', ')")
                } elseif ($ExpectedMode -eq 'WDDM' -and (($modes | Where-Object { $_ -eq 'WDDM' }).Count -ne 2)) {
                    $failures.Add("Expected Dual-WDDM, got modes: $($modes -join ', ')")
                } elseif ($ExpectedMode -eq 'Hybrid' -and -not (($modes -contains 'WDDM') -and ($modes -contains 'TCC'))) {
                    $failures.Add("Expected Hybrid (1 WDDM + 1 TCC), got modes: $($modes -join ', ')")
                }
            }
        }
    } else {
        $failures.Add("nvidia-smi not found on PATH")
    }

    return [pscustomobject]@{
        Passed   = ($failures.Count -eq 0)
        Failures = $failures
        GpuRows  = $gpuRows
    }
}

# --- 1. Readiness Gate (observational only; optional wait for post-boot settle) ---
$deadline = (Get-Date).AddSeconds([Math]::Max(0, $WaitReadySec))
$res = Test-V100Readiness
while (-not $res.Passed -and (Get-Date) -lt $deadline) {
    Write-Host ("[V100-Readiness] Waiting for settle ({0})..." -f ($res.Failures -join '; '))
    Start-Sleep -Seconds 5
    $res = Test-V100Readiness
}

if (-not $res.Passed) {
    $reason = $res.Failures -join '; '
    Write-InterlockLog "READINESS_FAIL | ExpectedMode=$ExpectedMode | ExpectedDriver=$ExpectedDriver | Command=$Command | Reasons=$reason"
    Write-Error "V100 readiness gate FAILED (withholding workload; no auto-repair performed): $reason"
    exit 2
}

$gpuSummary = ($res.GpuRows | ForEach-Object { "$($_.BusId)=$($_.Mode)/$($_.Driver)" }) -join ', '
Write-Host "[V100-Readiness] PASS ($gpuSummary; QuietWindow=${QuietWindowSec}s)"

if ($CheckOnly) {
    Write-InterlockLog "READINESS_PASS_CHECKONLY | ExpectedMode=$ExpectedMode | GPUs=$gpuSummary"
    exit 0
}

if (-not $Command) {
    Write-Error "Specify -Command <exe/script> or -CheckOnly."
    exit 1
}

# --- 2. Acquire OS-Backed Workload Interlock ---
$createdNew = $false
$mutex = New-Object System.Threading.Mutex($false, 'Global\V100WorkloadActive', [ref]$createdNew)
$acquired = $false
try {
    $acquired = $mutex.WaitOne(0)
} catch [System.Threading.AbandonedMutexException] {
    $acquired = $true
}

if (-not $acquired) {
    Write-InterlockLog "LOCK_BUSY | Command=$Command | ExistingLock=$(if (Test-Path $lockFile) { (Get-Content $lockFile -Raw) -replace '\r?\n',' ' } else { 'unknown' })"
    Write-Error "Another V100 workload already holds Global\V100WorkloadActive."
    $mutex.Dispose()
    exit 3
}

$childPid = $null
try {
    $proc = Start-Process -FilePath $Command -ArgumentList $Arguments -PassThru -NoNewWindow
    $childPid = $proc.Id
    $lockInfo = [ordered]@{
        LauncherPid  = $PID
        ChildPid     = $childPid
        Command      = $Command
        ExpectedMode = $ExpectedMode
        GPUs         = $gpuSummary
        StartedUtc   = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    }
    $lockInfo | ConvertTo-Json | Set-Content -Path $lockFile -Encoding UTF8
    Write-InterlockLog "LOCK_ACQUIRED | LauncherPid=$PID | ChildPid=$childPid | ExpectedMode=$ExpectedMode | Command=$Command | GPUs=$gpuSummary"

    $proc.WaitForExit()
    $rc = $proc.ExitCode
    Write-InterlockLog "LOCK_RELEASED | LauncherPid=$PID | ChildPid=$childPid | ExitCode=$rc | Command=$Command"
    exit $rc
} finally {
    Remove-Item -Path $lockFile -Force -ErrorAction SilentlyContinue
    if ($acquired) { try { $mutex.ReleaseMutex() } catch {} }
    $mutex.Dispose()
}

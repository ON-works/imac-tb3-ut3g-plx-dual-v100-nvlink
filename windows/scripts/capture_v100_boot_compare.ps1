<#
.SYNOPSIS
    Read-only boot comparison snapshot for Dual Tesla V100 physical UUID -> Windows Instance ID ->
    PCI address -> immediate PLX parent tracking across Cold Boot vs Warm Restart.
    - -Phase Early: fast (<3s) capture right after login to see initial enumeration before/during
      SetupAPI installs (records GPU UUID if nvidia-smi is up, full InstanceId, PCI BDF, immediate
      PLX parent, ProblemCode, ConfigFlags).
    - -Phase PreShutdown / Settled: full capture + since-boot SetupAPI install reasons + Kernel-PnP/DM
      Event 1020 records + ID 1011 surprise removals + pasteable reviewer summary table.
    - Strictly read-only: modifies no devices, drivers, services, or registry values.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('PreShutdown', 'Early', 'Settled', 'PostBoot')]
    [string]$Phase,

    [ValidateSet('Cold', 'Warm', 'Unknown')]
    [string]$BootType = 'Unknown',

    [string]$Tag = 'boot-compare'
)

$ErrorActionPreference = 'Stop'
$outDir = 'D:\v100-logs\windows\boot-compare'
New-Item -ItemType Directory -Path $outDir -Force | Out-Null

$utcNow   = (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ')
$outFile  = Join-Path $outDir "${utcNow}_${BootType}_${Phase}_${Tag}.txt"
$bootTime = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
$sb       = [System.Text.StringBuilder]::new()

function Add-Line([string]$s = '') { [void]$sb.AppendLine($s) }

# Query nvidia-smi first to build Bus(int) -> UUID/BDF/Mode map
$smiByBus = @{}
$smiRaw   = @()
if (Get-Command nvidia-smi -ErrorAction SilentlyContinue) {
    $smiRaw = @(& nvidia-smi --query-gpu=index,uuid,pci.bus_id,driver_version,driver_model.current,pcie.link.gen.current,pcie.link.width.current --format=csv,noheader,nounits 2>&1)
    if ($LASTEXITCODE -eq 0) {
        foreach ($r in $smiRaw) {
            $p = ($r -split ',') | ForEach-Object { $_.Trim() }
            if ($p.Count -ge 7 -and $p[2] -match '([0-9A-Fa-f]{2}):([0-9A-Fa-f]{2})\.(\d)$') {
                $busDec = [Convert]::ToInt32($Matches[1], 16)
                $smiByBus[$busDec] = [pscustomobject]@{
                    Index  = $p[0]
                    Uuid   = $p[1]
                    BusId  = $p[2]
                    Driver = $p[3]
                    Mode   = $p[4]
                    Link   = "Gen$($p[5]) x$($p[6])"
                }
            }
        }
    }
}

$v100s = @(Get-PnpDevice -PresentOnly -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VEN_10DE&DEV_1DF2' } | Sort-Object InstanceId)
$rows  = New-Object System.Collections.Generic.List[string]

Add-Line "=== V100 BOOT COMPARISON SNAPSHOT ==="
Add-Line ("BootType       : {0}" -f $BootType)
Add-Line ("Phase          : {0}" -f $Phase)
Add-Line ("Tag            : {0}" -f $Tag)
Add-Line ("Captured (UTC) : {0}" -f $utcNow)
Add-Line ("Captured (Loc) : {0}" -f (Get-Date).ToString('yyyy-MM-dd HH:mm:ss.fff zzz'))
Add-Line ("LastBootUpTime : {0}" -f $bootTime.ToString('yyyy-MM-dd HH:mm:ss.fff'))
Add-Line ("Uptime (sec)   : {0:N1}" -f ((Get-Date) - $bootTime).TotalSeconds)

Add-Line "`n=== 1. PASTEABLE REVIEWER TABLE (boot_type | phase | GPU_UUID | full_instance_id | PCI_addr | immediate_PLX_parent | problem_code) ==="
foreach ($dev in $v100s) {
    $id     = $dev.InstanceId
    $loc    = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_LocationInfo' -ErrorAction SilentlyContinue).Data
    $prb    = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_ProblemCode' -ErrorAction SilentlyContinue).Data
    $parent = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_Parent' -ErrorAction SilentlyContinue).Data
    $pLoc   = if ($parent) { (Get-PnpDeviceProperty -InstanceId $parent -KeyName 'DEVPKEY_Device_LocationInfo' -ErrorAction SilentlyContinue).Data } else { '' }

    $pciAddr = $loc
    $uuid    = 'N/A(nvidia-smi-unavailable)'
    $modeStr = ''
    if ($loc -match 'PCI bus (\d+), device (\d+), function (\d+)') {
        $b = [int]$Matches[1]; $d = [int]$Matches[2]; $f = [int]$Matches[3]
        $pciAddr = ('{0:X2}:{1:X2}.{2} (Bus {3})' -f $b, $d, $f, $b)
        if ($smiByBus.ContainsKey($b)) {
            $uuid    = $smiByBus[$b].Uuid
            $modeStr = " [$($smiByBus[$b].Mode) $($smiByBus[$b].Link)]"
        }
    }
    $row = "{0} | {1} | {2} | {3} | {4}{5} | {6} ({7}) | Problem={8} ({9})" -f $BootType, $Phase, $uuid, $id, $pciAddr, $modeStr, $parent, $pLoc, $prb, $dev.Status
    $rows.Add($row)
    Add-Line $row
}

if ($Phase -eq 'Early') {
    # Fast mode ends after checking active drvinst + since-boot ID 430
    $drvInst = @(Get-Process -Name 'drvinst' -ErrorAction SilentlyContinue)
    Add-Line ("`nActive drvinst.exe count: {0}" -f $drvInst.Count)
    $k430 = @(Get-WinEvent -FilterHashtable @{ LogName='Microsoft-Windows-Kernel-PnP/Configuration'; Id=430; StartTime=$bootTime } -Oldest -ErrorAction SilentlyContinue | Where-Object { $_.Message -match '1DF2' })
    Add-Line ("Since-boot Kernel-PnP/Cfg ID 430 (1DF2) count: {0}" -f $k430.Count)
    foreach ($e in $k430) { Add-Line ("  {0:HH:mm:ss.fff} | {1}" -f $e.TimeCreated, ($e.Message -replace '\r?\n',' ')) }
    [System.IO.File]::WriteAllText($outFile, $sb.ToString(), [System.Text.Encoding]::UTF8)
    Write-Host "[BootCompare] Saved Early snapshot -> $outFile"
    foreach ($r in $rows) { Write-Host $r }
    exit 0
}

Add-Line "`n=== 2. FULL PARENT CHAINS & DRIVER INFO ==="
foreach ($dev in $v100s) {
    $id  = $dev.InstanceId
    $loc = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_LocationInfo' -ErrorAction SilentlyContinue).Data
    $inf = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_DriverInfPath' -ErrorAction SilentlyContinue).Data
    $ver = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue).Data
    $prb = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_ProblemCode' -ErrorAction SilentlyContinue).Data
    $reg = Get-ItemProperty ("HKLM:\SYSTEM\CurrentControlSet\Enum\$id") -ErrorAction SilentlyContinue
    $cf  = if ($null -ne $reg.ConfigFlags) { ('0x{0:X}' -f [int]$reg.ConfigFlags) } else { 'N/A' }

    Add-Line ("`n--- GPU: {0} ---" -f $id)
    Add-Line ("  Status       : {0} | ProblemCode: {1} | ConfigFlags: {2}" -f $dev.Status, $prb, $cf)
    Add-Line ("  LocationInfo : {0}" -f $loc)
    Add-Line ("  Driver       : {0} ({1}) | Service: {2}" -f $inf, $ver, $reg.Service)
    Add-Line "  Parent Chain :"
    $cur = $id; $hop = 0
    while ($cur -and $hop -lt 16) {
        $pProp = (Get-PnpDeviceProperty -InstanceId $cur -KeyName 'DEVPKEY_Device_Parent' -ErrorAction SilentlyContinue).Data
        if (-not $pProp) { break }
        $pLoc  = (Get-PnpDeviceProperty -InstanceId $pProp -KeyName 'DEVPKEY_Device_LocationInfo' -ErrorAction SilentlyContinue).Data
        $hop++
        Add-Line ("    [{0}] {1}  (Loc: {2})" -f $hop, $pProp, $pLoc)
        if ($pProp -match '^HTREE\\ROOT') { break }
        $cur = $pProp
    }
}

Add-Line "`n=== 3. ALL 10DE&DEV_1DF2 REGISTRY INSTANCES (READ-ONLY ConfigFlags) ==="
Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Enum\PCI' -ErrorAction SilentlyContinue |
    Where-Object { $_.PSChildName -match 'VEN_10DE&DEV_1DF2' } |
    ForEach-Object {
        $hw = $_.PSChildName
        Get-ChildItem $_.PSPath | Sort-Object PSChildName | ForEach-Object {
            $instName = $_.PSChildName
            $fullId   = "PCI\$hw\$instName"
            $p = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
            $present = [bool]($v100s | Where-Object { $_.InstanceId -eq $fullId })
            Add-Line ("{0} | Present={1} | ConfigFlags=0x{2:X} | Service={3} | Driver={4}" -f $fullId, $present, ([int]$p.ConfigFlags), $p.Service, $p.Driver)
        }
    }

Add-Line "`n=== 4. SINCE-BOOT KERNEL-PNP/DM EVENT 1020 (RESOURCE REBALANCES) ==="
$e1020 = @(Get-WinEvent -FilterHashtable @{ LogName='Microsoft-Windows-Kernel-PnP/Device Management'; Id=1020; StartTime=$bootTime } -Oldest -ErrorAction SilentlyContinue)
Add-Line ("Count: {0}" -f $e1020.Count)
foreach ($e in $e1020) {
    Add-Line ("{0:HH:mm:ss.fff} | Rec={1} | {2}" -f $e.TimeCreated, $e.RecordId, ($e.Message -replace '\r?\n',' '))
}

Add-Line "`n=== 5. SINCE-BOOT KERNEL-PNP/CONFIGURATION (1DF2 / A12F / A170) ==="
$kCfg = @(Get-WinEvent -FilterHashtable @{ LogName='Microsoft-Windows-Kernel-PnP/Configuration'; StartTime=$bootTime } -Oldest -ErrorAction SilentlyContinue | Where-Object { $_.Message -match '1DF2|A12F|A170' })
Add-Line ("Count: {0}" -f $kCfg.Count)
foreach ($e in $kCfg) {
    Add-Line ("{0:HH:mm:ss.fff} | ID={1} | {2}" -f $e.TimeCreated, $e.Id, ($e.Message -replace '\r?\n',' '))
}

Add-Line "`n=== 6. SINCE-BOOT KERNEL-PNP/DEVICE MANAGEMENT (ID 1011 SURPRISE REMOVALS) ==="
$k1011 = @(Get-WinEvent -FilterHashtable @{ LogName='Microsoft-Windows-Kernel-PnP/Device Management'; Id=1011; StartTime=$bootTime } -Oldest -ErrorAction SilentlyContinue)
Add-Line ("Count: {0}" -f $k1011.Count)
foreach ($e in $k1011) {
    Add-Line ("{0:HH:mm:ss.fff} | Rec={1} | {2}" -f $e.TimeCreated, $e.RecordId, ($e.Message -replace '\r?\n',' '))
}

Add-Line "`n=== 7. SINCE-BOOT SETUPAPI.DEV.LOG SECTION SUMMARY ==="
$saLines = Get-Content 'C:\Windows\INF\setupapi.dev.log' -ErrorAction SilentlyContinue
$inNew = $false
foreach ($l in $saLines) {
    if (-not $inNew -and $l -match 'Section start (\d{4}/\d{2}/\d{2} \d{2}:\d{2}:\d{2})') {
        $dt = [datetime]::ParseExact($Matches[1], 'yyyy/MM/dd HH:mm:ss', $null)
        if ($dt -ge $bootTime.AddSeconds(-5)) { $inNew = $true }
    }
    if ($inNew -and $l -match '>>>\s+\[|>>>\s+Section start|<<<\s+Section end|<<<\s+\[Exit|ump: Install needed|Restarting Devices|required reboot|Primary device|Marking non-present') {
        Add-Line $l
    }
}

[System.IO.File]::WriteAllText($outFile, $sb.ToString(), [System.Text.Encoding]::UTF8)
Write-Host "[BootCompare] Saved $Phase snapshot -> $outFile ($((Get-Item $outFile).Length) bytes)"
Write-Host "`n--- PASTEABLE REVIEWER ROWS ---"
foreach ($r in $rows) { Write-Host $r }

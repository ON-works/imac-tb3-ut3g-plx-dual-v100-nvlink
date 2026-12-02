<#
.SYNOPSIS
    Evidence-grade Windows PCI/ACPI/PnP/Boot/Service/EventLog collector for Tesla V100 Thunderbolt BAR tests.
.DESCRIPTION
    - Local-first capture to C:\V100Tests\<UTC>-<RunLabel>\ so removable/shared volume failures never lose evidence.
    - Generates 00_source_manifest.json (excluding manifest & mirror verification files) with SHA-256 & byte lengths,
      then mirrors with full post-copy size + SHA-256 verification to Shared NTFS (GUID {80482726-509a-4ac5-a261-62ac0c9ebb6a})
      and Ventoy exFAT USB (Label 'Ventoy') when mounted.
    - Captures:
        * HKLM\SYSTEM\CurrentControlSet\Control\PnP\Pci (HackFlags presence/value) & DeviceInstall\Restrictions
        * pnputil Display/System/all-target resources
        * Direct .NET RegistryKey reads for LogConf\BootConfig, LogConf\BasicConfigVector, Control\AllocConfig,
          Control\FilteredConfigVector (full target ancestry + root siblings 00:1f.3 & 01:00.0)
        * Direct cfgmgr32.dll Config Manager DevNode Status, ProblemCode, ProblemStatus, and ALLOC/BOOT LogConf
        * Service/driver states (nvlddmkm, PlxSvc, Plx8000_DMA, pci, BasicDisplay, amdkmpfd) + HiberbootEnabled
        * Event logs (System, Application, Kernel-PnP, WHEA, PCI, Kernel-Boot) & crash dump inventory
        * Bounded nvidia-smi query ONLY when nvlddmkm KernelModuleStarted == True
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$RunLabel = "test-run",

    [Parameter(Mandatory = $false)]
    [string]$LocalRoot = "C:\V100Tests",

    [Parameter(Mandatory = $false)]
    [string]$OutputRoot = "",

    [Parameter(Mandatory = $false)]
    [switch]$SkipMirror
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Continue"

$undeterminedItems = New-Object System.Collections.Generic.List[string]

function Add-Undetermined {
    param([string]$Msg)
    $script:undeterminedItems.Add($Msg) | Out-Null
}

# Win32 cfgmgr32.dll native interop for DevNode status/problem & Config Manager LogConf inspection
$cmSource = @"
using System;
using System.Runtime.InteropServices;

public static class V100CfgMgr {
    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
    public static extern uint CM_Locate_DevNodeW(out uint pdnDevInst, string pDeviceID, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    public static extern uint CM_Get_DevNode_Status(out uint pulStatus, out uint pulProblemNumber, uint dnDevInst, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    public static extern uint CM_Get_First_Log_Conf(out IntPtr plcLogConf, uint dnDevInst, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    public static extern uint CM_Free_Log_Conf_Handle(IntPtr lcLogConf);

    [DllImport("cfgmgr32.dll")]
    public static extern uint CM_Get_Next_Res_Des(out IntPtr prdResDes, IntPtr rdResDes, uint ForResource, out uint pResourceID, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    public static extern uint CM_Free_Res_Des_Handle(IntPtr rdResDes);

    [DllImport("cfgmgr32.dll")]
    public static extern uint CM_Get_Res_Des_Data_Size(out uint pulSize, IntPtr rdResDes, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    public static extern uint CM_Get_Res_Des_Data(IntPtr rdResDes, byte[] Buffer, uint BufferLen, uint ulFlags);

    [StructLayout(LayoutKind.Sequential)]
    public struct DEVPROPKEY {
        public Guid fmtid;
        public uint pid;
    }

    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
    public static extern uint CM_Get_DevNode_PropertyW(
        uint dnDevInst,
        ref DEVPROPKEY PropertyKey,
        out uint PropertyType,
        byte[] PropertyBuffer,
        ref uint PropertyBufferSize,
        uint ulFlags);
}
"@

$script:cmAvailable = $false
try {
    if (-not ("V100CfgMgr" -as [type])) {
        Add-Type -TypeDefinition $cmSource -ErrorAction Stop
    }
    $script:cmAvailable = $true
} catch {
    Add-Undetermined "V100CfgMgr Add-Type failed: $($_.Exception.Message)"
}

function Resolve-MirrorTargets {
    param([string]$SessionFolderName)
    $targets = @()

    # 1. Shared NTFS volume by GPT Partition GUID or Volume Label/Serial
    $sharedDl = $null
    $sharedMethod = "NotFound"
    try {
        $part = Get-Partition -ErrorAction SilentlyContinue | Where-Object {
            $_.Guid -eq "{80482726-509a-4ac5-a261-62ac0c9ebb6a}" -and $_.DriveLetter
        } | Select-Object -First 1
        if ($part) {
            $sharedDl = [string]$part.DriveLetter
            $sharedMethod = "GPT_Partition_GUID_{80482726-509a-4ac5-a261-62ac0c9ebb6a}"
        }
    } catch {}
    if (-not $sharedDl) {
        try {
            $vol = Get-Volume -ErrorAction SilentlyContinue | Where-Object {
                $_.FileSystemLabel -eq "Shared" -and $_.DriveLetter
            } | Select-Object -First 1
            if ($vol) {
                $sharedDl = [string]$vol.DriveLetter
                $sharedMethod = "VolumeLabel_Shared"
            }
        } catch {}
    }
    if (-not $sharedDl) {
        try {
            $wmiVol = Get-CimInstance -ClassName Win32_Volume -ErrorAction SilentlyContinue | Where-Object {
                ($_.Label -eq "Shared" -or $_.SerialNumber -eq 0x32A61A3F) -and $_.DriveLetter
            } | Select-Object -First 1
            if ($wmiVol) {
                $sharedDl = ($wmiVol.DriveLetter -replace '[:\\]+$','')
                $sharedMethod = "Win32_Volume_Shared"
            }
        } catch {}
    }
    $targets += [PSCustomObject]@{
        TargetName       = "Shared"
        Available        = [bool]($sharedDl -and (Test-Path -LiteralPath "${sharedDl}:\"))
        DriveLetter      = $sharedDl
        DestinationPath  = if ($sharedDl) { "${sharedDl}:\v100-logs\windows\${SessionFolderName}" } else { $null }
        ResolutionMethod = $sharedMethod
    }

    # 2. Ventoy exFAT partition by Label 'Ventoy' / FAT serial 0x4E210000
    $ventoyDl = $null
    $ventoyMethod = "NotFound"
    try {
        $vVol = Get-Volume -ErrorAction SilentlyContinue | Where-Object {
            $_.FileSystemLabel -eq "Ventoy" -and $_.DriveLetter
        } | Select-Object -First 1
        if ($vVol) {
            $ventoyDl = [string]$vVol.DriveLetter
            $ventoyMethod = "VolumeLabel_Ventoy"
        }
    } catch {}
    if (-not $ventoyDl) {
        try {
            $vWmi = Get-CimInstance -ClassName Win32_Volume -ErrorAction SilentlyContinue | Where-Object {
                ($_.Label -eq "Ventoy" -or $_.SerialNumber -eq 0x4E210000) -and $_.DriveLetter
            } | Select-Object -First 1
            if ($vWmi) {
                $ventoyDl = ($vWmi.DriveLetter -replace '[:\\]+$','')
                $ventoyMethod = "Win32_Volume_Ventoy"
            }
        } catch {}
    }
    $targets += [PSCustomObject]@{
        TargetName       = "VentoyUSB"
        Available        = [bool]($ventoyDl -and (Test-Path -LiteralPath "${ventoyDl}:\"))
        DriveLetter      = $ventoyDl
        DestinationPath  = if ($ventoyDl) { "${ventoyDl}:\v100-win-logs\${SessionFolderName}" } else { $null }
        ResolutionMethod = $ventoyMethod
    }

    return $targets
}

function Write-FlushText {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string]$Content
    )
    $parent = Split-Path -Parent $FilePath
    if (-not (Test-Path -LiteralPath $parent)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($Content)
    $fs = New-Object System.IO.FileStream(
        $FilePath,
        [System.IO.FileMode]::Create,
        [System.IO.FileAccess]::Write,
        [System.IO.FileShare]::Read,
        4096,
        [System.IO.FileOptions]::WriteThrough
    )
    try {
        $fs.Write($bytes, 0, $bytes.Length)
        $fs.Flush($true)
    } finally {
        $fs.Dispose()
    }
}

function Get-RegistryBinaryValue {
    param(
        [Parameter(Mandatory = $true)][string]$SubKeyPath,
        [Parameter(Mandatory = $true)][string]$ValueName,
        [Parameter(Mandatory = $false)][ref]$ErrorOut
    )
    try {
        $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($SubKeyPath, $false)
        if ($null -eq $key) {
            return $null
        }
        try {
            $val = $key.GetValue($ValueName, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            if ($val -is [byte[]]) {
                return [byte[]]$val
            }
            return $null
        } finally {
            $key.Close()
        }
    } catch {
        if ($ErrorOut) {
            $ErrorOut.Value = $_.Exception.Message
        }
        return $null
    }
}

function ConvertFrom-CmResourceList {
    param([byte[]]$RawBytes)

    $results = @()
    if ($null -eq $RawBytes -or $RawBytes.Length -lt 20) {
        return $results
    }

    try {
        $listCount = [BitConverter]::ToUInt32($RawBytes, 0)
        if ($listCount -eq 0) {
            return $results
        }
        $off = 4
        for ($l = 0; $l -lt $listCount; $l++) {
            if ($off + 16 -gt $RawBytes.Length) { break }
            $partialCount = [BitConverter]::ToUInt32($RawBytes, $off + 12)
            $off += 16

            for ($i = 0; $i -lt $partialCount; $i++) {
                if ($off + 20 -gt $RawBytes.Length) {
                    break
                }
                $type  = $RawBytes[$off]
                $share = $RawBytes[$off + 1]
                $flags = [BitConverter]::ToUInt16($RawBytes, $off + 2)
                $u1 = [BitConverter]::ToUInt32($RawBytes, $off + 4)
                $u2 = [BitConverter]::ToUInt32($RawBytes, $off + 8)
                $u3 = [BitConverter]::ToUInt32($RawBytes, $off + 12)
                $bodyHex = ($RawBytes[($off + 4)..($off + 19)] | ForEach-Object { $_.ToString("x2") }) -join ""

                $typeName = switch ($type) {
                    1 { "CmResourceTypePort" }
                    2 { "CmResourceTypeInterrupt" }
                    3 { "CmResourceTypeMemory" }
                    4 { "CmResourceTypeDma" }
                    5 { "CmResourceTypeDeviceSpecific" }
                    6 { "CmResourceTypeBusNumber" }
                    7 { "CmResourceTypeMemoryLarge" }
                    129 { "CmResourceTypeDevicePrivate" }
                    default { "UnknownType_$type" }
                }

                $startAddr = $null
                $endAddr = $null
                $lengthBytes = $null
                $scaleNote = ""
                $inferredBarRole = "NonMemoryOrUnmatched"
                $isPrefetchable = (($flags -band 0x0004) -ne 0)

                if ($type -eq 1 -or $type -eq 3) {
                    $startAddr = [uint64]$u1 + ([uint64]$u2 -shl 32)
                    $lengthBytes = [uint64]$u3
                    if ($lengthBytes -gt 0) {
                        $endAddr = $startAddr + $lengthBytes - 1
                    }
                    $scaleNote = "ExactBytes"
                } elseif ($type -eq 7) {
                    $startAddr = [uint64]$u1 + ([uint64]$u2 -shl 32)
                    if (($flags -band 0x0200) -ne 0) {
                        $lengthBytes = ([uint64]$u3) -shl 8
                        $scaleNote = "CM_RESOURCE_MEMORY_LARGE_40 (u3 * 256)"
                    } elseif (($flags -band 0x0400) -ne 0) {
                        $lengthBytes = ([uint64]$u3) -shl 16
                        $scaleNote = "CM_RESOURCE_MEMORY_LARGE_48 (u3 * 65536)"
                    } elseif (($flags -band 0x0800) -ne 0) {
                        $lengthBytes = ([uint64]$u3) -shl 32
                        $scaleNote = "CM_RESOURCE_MEMORY_LARGE_64 (u3 * 4GiB)"
                    } else {
                        $lengthBytes = [uint64]$u3
                        $scaleNote = "MemoryLarge_UnscaledFlags"
                    }
                    if ($lengthBytes -gt 0) {
                        $endAddr = $startAddr + $lengthBytes - 1
                    }
                } elseif ($type -eq 129) {
                    $scaleNote = ("Private(0x{0:x}, 0x{1:x}, 0x{2:x})" -f $u1, $u2, $u3)
                }

                if ($type -eq 3 -or $type -eq 7) {
                    if ($lengthBytes -eq 0x1000000) {
                        $inferredBarRole = "V100_BAR0_16MiB_Candidate"
                    } elseif ($lengthBytes -eq 0x800000000) {
                        $inferredBarRole = "V100_BAR1_32GiB_64bit"
                    } elseif ($lengthBytes -eq 0x2000000) {
                        $inferredBarRole = "V100_BAR3_32MiB_64bit"
                    }
                }

                $results += [PSCustomObject]@{
                    DescriptorIndex  = $i
                    Type             = $type
                    TypeName         = $typeName
                    ShareDisposition = $share
                    FlagsHex         = ("0x{0:x4}" -f $flags)
                    Prefetchable     = $isPrefetchable
                    StartHex         = if ($null -ne $startAddr) { ("0x{0:x}" -f $startAddr) } else { $null }
                    EndHex           = if ($null -ne $endAddr) { ("0x{0:x}" -f $endAddr) } else { $null }
                    LengthBytes      = $lengthBytes
                    LengthHex        = if ($null -ne $lengthBytes) { ("0x{0:x}" -f $lengthBytes) } else { $null }
                    ScaleNote        = $scaleNote
                    InferredRole     = $inferredBarRole
                    RawBodyHex       = $bodyHex
                }

                $off += 20
                if ($type -eq 5) {
                    $off += [int]$u1
                }
            }
        }
    } catch {
        $results += [PSCustomObject]@{
            DescriptorIndex = -1
            TypeName        = "ParseError"
            ScaleNote       = $_.Exception.Message
        }
    }
    return $results
}

function ConvertFrom-IoResourceRequirementsList {
    param([byte[]]$RawBytes)

    $alts = @()
    if ($null -eq $RawBytes -or $RawBytes.Length -lt 40) {
        return $alts
    }

    try {
        $altCount = [BitConverter]::ToUInt32($RawBytes, 28)
        $off = 32
        for ($a = 0; $a -lt $altCount; $a++) {
            if ($off + 8 -gt $RawBytes.Length) { break }
            $descCount = [BitConverter]::ToUInt32($RawBytes, $off + 4)
            $off += 8
            $descs = @()
            for ($i = 0; $i -lt $descCount; $i++) {
                if ($off + 32 -gt $RawBytes.Length) { break }
                $opt   = $RawBytes[$off]
                $type  = $RawBytes[$off + 1]
                $flags = [BitConverter]::ToUInt16($RawBytes, $off + 4)
                $len32 = [BitConverter]::ToUInt32($RawBytes, $off + 8)
                $aln32 = [BitConverter]::ToUInt32($RawBytes, $off + 12)
                $min64 = [BitConverter]::ToUInt64($RawBytes, $off + 16)
                $max64 = [BitConverter]::ToUInt64($RawBytes, $off + 24)
                $bodyHex = ($RawBytes[($off + 8)..($off + 31)] | ForEach-Object { $_.ToString("x2") }) -join ""

                $typeName = switch ($type) {
                    1 { "IoResTypePort" }
                    2 { "IoResTypeInterrupt" }
                    3 { "IoResTypeMemory" }
                    6 { "IoResTypeBusNumber" }
                    7 { "IoResTypeMemoryLarge" }
                    129 { "IoResTypeDevicePrivate" }
                    default { "IoResType_$type" }
                }

                $lengthBytes = $null
                $alignBytes  = $null
                $note        = ""
                if ($type -eq 1 -or $type -eq 3) {
                    $lengthBytes = [uint64]$len32
                    $alignBytes  = [uint64]$aln32
                } elseif ($type -eq 7) {
                    $lengthBytes = [uint64]$len32
                    $alignBytes  = [uint64]$aln32
                    if (($flags -band 0x0200) -ne 0) {
                        $lengthBytes = ([uint64]$len32) -shl 8
                        $alignBytes  = ([uint64]$aln32) -shl 8
                        $note = "LARGE_40"
                    } elseif (($flags -band 0x0400) -ne 0) {
                        $lengthBytes = ([uint64]$len32) -shl 16
                        $alignBytes  = ([uint64]$aln32) -shl 16
                        $note = "LARGE_48"
                    } elseif (($flags -band 0x0800) -ne 0) {
                        $lengthBytes = ([uint64]$len32) -shl 32
                        $alignBytes  = ([uint64]$aln32) -shl 32
                        $note = "LARGE_64"
                    }
                } elseif ($type -eq 129) {
                    $d0 = [BitConverter]::ToUInt32($RawBytes, $off + 8)
                    $d1 = [BitConverter]::ToUInt32($RawBytes, $off + 12)
                    $d2 = [BitConverter]::ToUInt32($RawBytes, $off + 16)
                    $note = ("Private(0x{0:x}, 0x{1:x}, 0x{2:x})" -f $d0, $d1, $d2)
                }

                $descs += [PSCustomObject]@{
                    Index        = $i
                    Option       = ("0x{0:x2}" -f $opt)
                    Type         = $type
                    TypeName     = $typeName
                    FlagsHex     = ("0x{0:x4}" -f $flags)
                    Prefetchable = (($flags -band 0x0004) -ne 0)
                    LengthHex    = if ($null -ne $lengthBytes) { ("0x{0:x}" -f $lengthBytes) } else { $null }
                    AlignHex     = if ($null -ne $alignBytes)  { ("0x{0:x}" -f $alignBytes)  } else { $null }
                    MinHex       = if ($type -in 1,3,7) { ("0x{0:x}" -f $min64) } else { $null }
                    MaxHex       = if ($type -in 1,3,7) { ("0x{0:x}" -f $max64) } else { $null }
                    Note         = $note
                    RawHex       = $bodyHex
                }
                $off += 32
            }
            $alts += [PSCustomObject]@{
                AltIndex    = $a
                Descriptors = $descs
            }
        }
    } catch {
        $alts += [PSCustomObject]@{
            AltIndex    = -1
            Error       = $_.Exception.Message
            Descriptors = @()
        }
    }
    return $alts
}

function Get-CfgMgrDevNodeDetail {
    param([string]$DeviceInstanceId)

    $out = [PSCustomObject]@{
        Queried           = $false
        LocateCrHex       = $null
        StatusHex         = $null
        ProblemCode       = $null
        ProblemStatusHex  = $null
        AllocLogConf      = @()
        BootLogConf       = @()
        Error             = $null
    }

    if (-not $script:cmAvailable) {
        $out.Error = "V100CfgMgr unavailable"
        return $out
    }

    $dn = [uint32]0
    $cr = [V100CfgMgr]::CM_Locate_DevNodeW([ref]$dn, $DeviceInstanceId, 0) # CM_LOCATE_DEVNODE_NORMAL
    $out.Queried = $true
    $out.LocateCrHex = ("0x{0:x8}" -f $cr)
    if ($cr -ne 0) {
        return $out
    }

    $st = [uint32]0
    $prob = [uint32]0
    if ([V100CfgMgr]::CM_Get_DevNode_Status([ref]$st, [ref]$prob, $dn, 0) -eq 0) {
        $out.StatusHex = ("0x{0:x8}" -f $st)
        $out.ProblemCode = [int]$prob
    }

    # DEVPKEY_Device_ProblemStatus = {4321918B-F69E-470D-A5DE-4D88C75AD24B}, pid 13
    $pk = New-Object V100CfgMgr+DEVPROPKEY
    $pk.fmtid = [Guid]::Parse("4321918B-F69E-470D-A5DE-4D88C75AD24B")
    $pk.pid = 13
    $pt = [uint32]0
    $pbuf = New-Object byte[] 16
    $psz = [uint32]$pbuf.Length
    $pcr = [V100CfgMgr]::CM_Get_DevNode_PropertyW($dn, [ref]$pk, [ref]$pt, $pbuf, [ref]$psz, 0)
    if ($pcr -eq 0 -and $psz -ge 4) {
        $out.ProblemStatusHex = ("0x{0:x8}" -f ([BitConverter]::ToUInt32($pbuf, 0)))
    }

    foreach ($lcPair in @(@("AllocLogConf", 2), @("BootLogConf", 3))) {
        $lcName = $lcPair[0]
        $lcFlag = [uint32]$lcPair[1]
        $lcHandle = [IntPtr]::Zero
        $lcCr = [V100CfgMgr]::CM_Get_First_Log_Conf([ref]$lcHandle, $dn, $lcFlag)
        if ($lcCr -ne 0 -or $lcHandle -eq [IntPtr]::Zero) {
            continue
        }
        $items = @()
        try {
            $cur = $lcHandle
            $idx = 0
            while ($true) {
                $nextRd = [IntPtr]::Zero
                $resId = [uint32]0
                $rc = [V100CfgMgr]::CM_Get_Next_Res_Des([ref]$nextRd, $cur, 0, [ref]$resId, 0)
                if ($cur -ne $lcHandle) {
                    [void][V100CfgMgr]::CM_Free_Res_Des_Handle($cur)
                }
                if ($rc -ne 0 -or $nextRd -eq [IntPtr]::Zero) {
                    break
                }
                $cur = $nextRd
                $sz = [uint32]0
                if ([V100CfgMgr]::CM_Get_Res_Des_Data_Size([ref]$sz, $cur, 0) -eq 0 -and $sz -gt 0) {
                    $buf = New-Object byte[] $sz
                    if ([V100CfgMgr]::CM_Get_Res_Des_Data($cur, $buf, $sz, 0) -eq 0) {
                        $rawHex = ($buf | ForEach-Object { $_.ToString("x2") }) -join ""
                        $startHex = $null; $endHex = $null; $lenHex = $null; $flagsHex = $null
                        if (($resId -eq 1 -or $resId -eq 7) -and $buf.Length -ge 32) {
                            $s = [BitConverter]::ToUInt64($buf, 8)
                            $e = [BitConverter]::ToUInt64($buf, 16)
                            $fl = [BitConverter]::ToUInt32($buf, 24)
                            $startHex = ("0x{0:x}" -f $s)
                            $endHex = ("0x{0:x}" -f $e)
                            if ($e -ge $s) {
                                $lenHex = ("0x{0:x}" -f ($e - $s + 1))
                            }
                            $flagsHex = ("0x{0:x8}" -f $fl)
                        }
                        $items += [PSCustomObject]@{
                            Index      = $idx
                            ResType    = [int]$resId
                            StartHex   = $startHex
                            EndHex     = $endHex
                            LengthHex  = $lenHex
                            FlagsHex   = $flagsHex
                            RawDataHex = $rawHex
                        }
                    }
                }
                $idx++
            }
        } finally {
            [void][V100CfgMgr]::CM_Free_Log_Conf_Handle($lcHandle)
        }
        if ($lcName -eq "AllocLogConf") { $out.AllocLogConf = $items } else { $out.BootLogConf = $items }
    }

    return $out
}

function Get-ServiceDetail {
    param([string]$ServiceName)
    $regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName"
    $regExists = Test-Path -LiteralPath $regPath
    $props = if ($regExists) { Get-ItemProperty -LiteralPath $regPath -ErrorAction SilentlyContinue } else { $null }
    $drv = Get-CimInstance -ClassName Win32_SystemDriver -Filter "Name='$ServiceName'" -ErrorAction SilentlyContinue
    $paramsPath = Join-Path $regPath "Parameters"
    $paramsProps = if (Test-Path -LiteralPath $paramsPath) { Get-ItemProperty -LiteralPath $paramsPath -ErrorAction SilentlyContinue } else { $null }

    return [PSCustomObject]@{
        ServiceName         = $ServiceName
        RegistryExists      = $regExists
        Start               = if ($props -and $null -ne $props.PSObject.Properties["Start"]) { [int]$props.Start } else { $null }
        Type                = if ($props -and $null -ne $props.PSObject.Properties["Type"]) { [int]$props.Type } else { $null }
        ErrorControl        = if ($props -and $null -ne $props.PSObject.Properties["ErrorControl"]) { [int]$props.ErrorControl } else { $null }
        ImagePath           = if ($props -and $null -ne $props.PSObject.Properties["ImagePath"]) { [string]$props.ImagePath } else { $null }
        EnablePciBarProbe   = if ($props -and $null -ne $props.PSObject.Properties["EnablePciBarProbe"]) { $props.EnablePciBarProbe } elseif ($paramsProps -and $null -ne $paramsProps.PSObject.Properties["EnablePciBarProbe"]) { $paramsProps.EnablePciBarProbe } else { $null }
        KernelModuleState   = if ($drv) { $drv.State } else { "NotFound" }
        KernelModuleStatus  = if ($drv) { $drv.Status } else { "NotFound" }
        KernelModuleStarted = if ($drv) { [bool]$drv.Started } else { $false }
    }
}

$ts = (Get-Date).ToUniversalTime().ToString("yyyyMMddTHHmmssZ")
$sessionFolderName = "${ts}-${RunLabel}"
$primaryBase = if (-not [string]::IsNullOrWhiteSpace($OutputRoot)) { $OutputRoot } else { $LocalRoot }
$bundleDir = Join-Path $primaryBase $sessionFolderName
New-Item -ItemType Directory -Path $bundleDir -Force | Out-Null

Write-Host "=== Tesla V100 Windows PCI/Resource Collector (v2: Control\\AllocConfig + CM) ==="
Write-Host "Primary Local Bundle Directory: $bundleDir"

# 0. System, Fast Startup, Pci HackFlags, DeviceInstall Policy & Service State
$os = Get-CimInstance -ClassName Win32_OperatingSystem
$lastBoot = $os.LastBootUpTime
$bootIsoUtc = $lastBoot.ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ss.fffZ")
$commandStatuses = @{}

$hiberKey = "HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Power"
$hiberProps = if (Test-Path -LiteralPath $hiberKey) { Get-ItemProperty -LiteralPath $hiberKey -ErrorAction SilentlyContinue } else { $null }
$hiberbootEnabled = if ($hiberProps -and $null -ne $hiberProps.PSObject.Properties["HiberbootEnabled"]) { [int]$hiberProps.HiberbootEnabled } else { $null }

$pnpPciKey = "HKLM:\SYSTEM\CurrentControlSet\Control\PnP\Pci"
$pnpPciProps = if (Test-Path -LiteralPath $pnpPciKey) { Get-ItemProperty -LiteralPath $pnpPciKey -ErrorAction SilentlyContinue } else { $null }
$hackFlagsPresent = [bool]($pnpPciProps -and $null -ne $pnpPciProps.PSObject.Properties["HackFlags"])
$hackFlagsValue = if ($hackFlagsPresent) { [int64]$pnpPciProps.HackFlags } else { $null }

$devRestrKey = "HKLM:\SOFTWARE\Policies\Microsoft\Windows\DeviceInstall\Restrictions"
$devRestrProps = if (Test-Path -LiteralPath $devRestrKey) { Get-ItemProperty -LiteralPath $devRestrKey -ErrorAction SilentlyContinue } else { $null }
$denyIdsKey = Join-Path $devRestrKey "DenyDeviceIDs"
$denyIdsMap = @{}
if (Test-Path -LiteralPath $denyIdsKey) {
    $dProps = Get-ItemProperty -LiteralPath $denyIdsKey -ErrorAction SilentlyContinue
    foreach ($p in $dProps.PSObject.Properties) {
        if ($p.Name -notmatch '^PS') { $denyIdsMap[$p.Name] = [string]$p.Value }
    }
}
$deviceInstallPolicy = [PSCustomObject]@{
    RestrictionsKeyExists  = [bool]$devRestrProps
    DenyDeviceIDs          = if ($devRestrProps -and $null -ne $devRestrProps.PSObject.Properties["DenyDeviceIDs"]) { [int]$devRestrProps.DenyDeviceIDs } else { $null }
    DenyDeviceIDsRetroactive = if ($devRestrProps -and $null -ne $devRestrProps.PSObject.Properties["DenyDeviceIDsRetroactive"]) { [int]$devRestrProps.DenyDeviceIDsRetroactive } else { $null }
    DenyDeviceIDsList      = $denyIdsMap
}

$serviceNames = @("nvlddmkm", "PlxSvc", "Plx8000_DMA", "pci", "BasicDisplay", "amdkmpfd")
$serviceStates = @()
foreach ($sn in $serviceNames) {
    $serviceStates += Get-ServiceDetail -ServiceName $sn
}
$nvService = $serviceStates | Where-Object { $_.ServiceName -eq "nvlddmkm" } | Select-Object -First 1
$plxService = $serviceStates | Where-Object { $_.ServiceName -eq "PlxSvc" } | Select-Object -First 1

Write-FlushText -FilePath (Join-Path $bundleDir "06_services_and_boot_state.json") -Content (([PSCustomObject]@{
    LastBootUpTimeUtc      = $bootIsoUtc
    HiberbootEnabled       = $hiberbootEnabled
    PnPPciHackFlagsPresent = $hackFlagsPresent
    PnPPciHackFlagsHex     = if ($null -ne $hackFlagsValue) { ("0x{0:x}" -f $hackFlagsValue) } else { $null }
    DeviceInstallPolicy    = $deviceInstallPolicy
    Services               = $serviceStates
}) | ConvertTo-Json -Depth 6)

try {
    $pciRegOut = Join-Path $bundleDir "08_control_pnp_pci.reg"
    & reg.exe export "HKLM\SYSTEM\CurrentControlSet\Control\PnP\Pci" $pciRegOut /y 2>&1 | Out-Null
    $commandStatuses["reg_export_pnp_pci_exit_code"] = $LASTEXITCODE
} catch {
    $commandStatuses["reg_export_pnp_pci_error"] = $_.Exception.Message
}

# 1. pnputil captures with explicit exit code tracking
$pnpDisplayOut = Join-Path $bundleDir "01_pnputil_display_resources.txt"
$pnpSystemOut  = Join-Path $bundleDir "02_pnputil_system_resources.txt"

try {
    $dispTxt = & pnputil.exe /enum-devices /connected /class Display /resources /relations 2>&1 | Out-String
    $commandStatuses["pnputil_display_exit_code"] = $LASTEXITCODE
    Write-FlushText -FilePath $pnpDisplayOut -Content $dispTxt
} catch {
    $commandStatuses["pnputil_display_error"] = $_.Exception.Message
    Add-Undetermined "pnputil Display query failed: $($_.Exception.Message)"
}

try {
    $sysTxt = & pnputil.exe /enum-devices /connected /class System /resources /relations 2>&1 | Out-String
    $commandStatuses["pnputil_system_exit_code"] = $LASTEXITCODE
    Write-FlushText -FilePath $pnpSystemOut -Content $sysTxt
} catch {
    $commandStatuses["pnputil_system_error"] = $_.Exception.Message
    Add-Undetermined "pnputil System query failed: $($_.Exception.Message)"
}

# Bounded vendor telemetry ONLY if nvlddmkm is loaded & started in kernel
if ($nvService -and $nvService.KernelModuleStarted) {
    $nvSmiExe = Get-Command "nvidia-smi.exe" -ErrorAction SilentlyContinue
    if ($nvSmiExe) {
        $nvSmiExe = $nvSmiExe.Source
    } else {
        foreach ($cand in @("C:\Windows\System32\nvidia-smi.exe", "C:\Program Files\NVIDIA Corporation\NVSMI\nvidia-smi.exe")) {
            if (Test-Path -LiteralPath $cand) { $nvSmiExe = $cand; break }
        }
    }
    if ($nvSmiExe) {
        try {
            $smiQ = & $nvSmiExe -q 2>&1 | Out-String
            $commandStatuses["nvidia_smi_exit_code"] = $LASTEXITCODE
            Write-FlushText -FilePath (Join-Path $bundleDir "07_nvidia_smi_q.txt") -Content $smiQ
        } catch {
            $commandStatuses["nvidia_smi_error"] = $_.Exception.Message
            Add-Undetermined "nvidia-smi failed despite nvlddmkm started: $($_.Exception.Message)"
        }
    } else {
        Add-Undetermined "nvlddmkm started but nvidia-smi.exe not found"
    }
}

# 2. Enumerate target PCI & ACPI instances (ancestry + siblings 00:1f.3 & 01:00.0)
$targetPrefixes = @(
    "HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\PNP0A08",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_8086&DEV_A170",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_8086&DEV_1901",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_1002&DEV_67DF",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_8086&DEV_A114",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_8086&DEV_1578",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_8086&DEV_15D2",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_8086&DEV_15D3",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_8086&DEV_15D4",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_1B21",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_10B5",
    "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_10DE&DEV_1DF2"
)

$pnpEntities = Get-CimInstance -ClassName Win32_PnPEntity -ErrorAction SilentlyContinue
$pnpMap = @{}
foreach ($e in $pnpEntities) {
    if ($e.DeviceID) {
        $pnpMap[$e.DeviceID.ToUpperInvariant()] = $e
    }
}

$inventory = @()
foreach ($prefix in $targetPrefixes) {
    $parentDir = Split-Path -Parent $prefix
    $leafPattern = (Split-Path -Leaf $prefix) + "*"
    $devKeys = @(Get-ChildItem -LiteralPath $parentDir -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -like $leafPattern })
    foreach ($dk in $devKeys) {
        $instKeys = Get-ChildItem -LiteralPath $dk.PSPath -ErrorAction SilentlyContinue
        foreach ($ik in $instKeys) {
            $relId = ($ik.Name -replace '^HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Enum\\','').ToUpperInvariant()
            $enumSubKey = "SYSTEM\CurrentControlSet\Enum\$relId"
            $props = Get-ItemProperty -LiteralPath $ik.PSPath -ErrorAction SilentlyContinue

            $regErr = $null
            $bootRaw     = Get-RegistryBinaryValue -SubKeyPath "$enumSubKey\LogConf" -ValueName "BootConfig" -ErrorOut ([ref]$regErr)
            $basicRaw    = Get-RegistryBinaryValue -SubKeyPath "$enumSubKey\LogConf" -ValueName "BasicConfigVector" -ErrorOut ([ref]$regErr)
            $allocRaw    = Get-RegistryBinaryValue -SubKeyPath "$enumSubKey\Control" -ValueName "AllocConfig" -ErrorOut ([ref]$regErr)
            $filteredRaw = Get-RegistryBinaryValue -SubKeyPath "$enumSubKey\Control" -ValueName "FilteredConfigVector" -ErrorOut ([ref]$regErr)
            if ($null -eq $allocRaw) {
                $allocRaw = Get-RegistryBinaryValue -SubKeyPath "$enumSubKey\LogConf" -ValueName "AllocConfig" -ErrorOut ([ref]$regErr)
            }
            if ($regErr) {
                Add-Undetermined "Registry resource read error on ${relId}: $regErr"
            }

            $bootDecoded     = @(ConvertFrom-CmResourceList -RawBytes $bootRaw | Where-Object { $null -ne $_ })
            $allocDecoded    = @(ConvertFrom-CmResourceList -RawBytes $allocRaw | Where-Object { $null -ne $_ })
            $basicDecoded    = @(ConvertFrom-IoResourceRequirementsList -RawBytes $basicRaw | Where-Object { $null -ne $_ })
            $filteredDecoded = @(ConvertFrom-IoResourceRequirementsList -RawBytes $filteredRaw | Where-Object { $null -ne $_ })

            $cmDetail = Get-CfgMgrDevNodeDetail -DeviceInstanceId $relId

            $activeResources = if ($allocDecoded.Count -gt 0) { $allocDecoded } else { $bootDecoded }
            $hasBar0 = [bool]($activeResources | Where-Object { $_.InferredRole -eq "V100_BAR0_16MiB_Candidate" }) -or
                       [bool]($cmDetail.AllocLogConf | Where-Object { $_.LengthHex -eq "0x1000000" })
            $hasBar1 = [bool]($activeResources | Where-Object { $_.InferredRole -eq "V100_BAR1_32GiB_64bit" }) -or
                       [bool]($cmDetail.AllocLogConf | Where-Object { $_.LengthHex -eq "0x800000000" })
            $hasBar3 = [bool]($activeResources | Where-Object { $_.InferredRole -eq "V100_BAR3_32MiB_64bit" }) -or
                       [bool]($cmDetail.AllocLogConf | Where-Object { $_.LengthHex -eq "0x2000000" })

            $cimEntity = if ($pnpMap.ContainsKey($relId)) { $pnpMap[$relId] } else { $null }
            $errCode = if ($null -ne $cmDetail.ProblemCode) { $cmDetail.ProblemCode } elseif ($cimEntity) { $cimEntity.ConfigManagerErrorCode } else { $null }
            $errMeaning = if ($null -eq $errCode -or -not $cimEntity) {
                "Offline/NotPresent"
            } else {
                switch ($errCode) {
                    0  { "CM_PROB_NONE (Working/Started)" }
                    1  { "CM_PROB_NOT_CONFIGURED (Code 1)" }
                    10 { "CM_PROB_FAILED_START (Code 10: Driver Start Failed)" }
                    12 { "CM_PROB_NORMAL_CONFLICT (Code 12: Insufficient/Conflicting Resources)" }
                    28 { "CM_PROB_FAILED_INSTALL (Code 28: No Driver)" }
                    31 { "CM_PROB_FAILED_ADD (Code 31)" }
                    32 { "CM_PROB_DISABLED_SERVICE (Code 32: Service Disabled)" }
                    35 { "CM_PROB_BIOS_TABLE (Code 35: Firmware MPS/Resource Table)" }
                    43 { "CM_PROB_FAILED_POST_START (Code 43: Driver Reported Failure)" }
                    default { "Code $errCode" }
                }
            }

            $inventory += [PSCustomObject]@{
                InstancePath              = $relId
                FriendlyName              = if ($props -and $null -ne $props.PSObject.Properties["FriendlyName"]) { $props.FriendlyName } elseif ($props -and $null -ne $props.PSObject.Properties["DeviceDesc"]) { $props.DeviceDesc } else { $null }
                Service                   = if ($props -and $null -ne $props.PSObject.Properties["Service"]) { $props.Service } else { $null }
                LocationInformation       = if ($props -and $null -ne $props.PSObject.Properties["LocationInformation"]) { $props.LocationInformation } else { $null }
                PresentInCim              = ($null -ne $cimEntity)
                CimStatus                 = if ($cimEntity) { $cimEntity.Status } else { "NotPresent" }
                ConfigManagerErrorCode    = $errCode
                ProblemStatusHex          = $cmDetail.ProblemStatusHex
                ErrorCodeMeaning          = $errMeaning
                HasControlAllocConfig     = ($null -ne $allocRaw -and $allocRaw.Length -gt 0)
                HasBootConfig             = ($null -ne $bootRaw -and $bootRaw.Length -gt 0)
                HasBasicConfigVector      = ($null -ne $basicRaw -and $basicRaw.Length -gt 0)
                HasFilteredConfigVector   = ($null -ne $filteredRaw -and $filteredRaw.Length -gt 0)
                V100AllBarsAssigned       = if ($relId -like "*VEN_10DE&DEV_1DF2*") { ($hasBar0 -and $hasBar1 -and $hasBar3) } else { $null }
                AllocConfigRawHex         = if ($allocRaw) { ($allocRaw | ForEach-Object { $_.ToString("x2") }) -join "" } else { $null }
                BootConfigRawHex          = if ($bootRaw) { ($bootRaw | ForEach-Object { $_.ToString("x2") }) -join "" } else { $null }
                BasicConfigVectorRawHex   = if ($basicRaw) { ($basicRaw | ForEach-Object { $_.ToString("x2") }) -join "" } else { $null }
                FilteredConfigVectorRawHex = if ($filteredRaw) { ($filteredRaw | ForEach-Object { $_.ToString("x2") }) -join "" } else { $null }
                AllocConfigDescriptors    = $allocDecoded
                BootConfigDescriptors     = $bootDecoded
                BasicConfigRequirements   = $basicDecoded
                FilteredConfigRequirements = $filteredDecoded
                CfgMgrDetail              = $cmDetail
            }
        }
    }
}

Write-FlushText -FilePath (Join-Path $bundleDir "03_pci_resource_audit.json") -Content $(if ($inventory.Count -eq 0) { "[]" } else { ConvertTo-Json -InputObject @($inventory) -Depth 10 })

$acpiSsdtKeys = @()
if (Test-Path -LiteralPath "HKLM:\HARDWARE\ACPI\SSDT") {
    $acpiSsdtKeys = @(Get-ChildItem -LiteralPath "HKLM:\HARDWARE\ACPI\SSDT" -Recurse -ErrorAction SilentlyContinue | ForEach-Object { $_.Name -replace '^HKEY_LOCAL_MACHINE\\HARDWARE\\ACPI\\', '' })
}
$hasV100PreserveSsdt = [bool]($acpiSsdtKeys | Where-Object { $_ -match 'V100PRSV|V100TX' })

$mdLines = New-Object System.Collections.Generic.List[string]
$mdLines.Add("# Windows PCI & BAR Resource Audit ($RunLabel)")
$mdLines.Add("")
$mdLines.Add("- **Timestamp (UTC)**: $ts")
$mdLines.Add("- **LastBootUpTime (UTC)**: $bootIsoUtc")
$mdLines.Add("- **HiberbootEnabled (Fast Startup)**: $hiberbootEnabled")
$mdLines.Add("- **Control\\PnP\\Pci HackFlags**: Present=$hackFlagsPresent, Value=$(if ($null -ne $hackFlagsValue) { '0x{0:x}' -f $hackFlagsValue } else { '<absent>' })")
$mdLines.Add("- **ACPI SSDT V100PRSV (HKLM\\HARDWARE\\ACPI\\SSDT)**: Observed=$hasV100PreserveSsdt")
$mdLines.Add("- **DenyDeviceIDs Policy**: Enable=$($deviceInstallPolicy.DenyDeviceIDs), Retroactive=$($deviceInstallPolicy.DenyDeviceIDsRetroactive)")
$mdLines.Add("- **nvlddmkm Service**: Start=$($nvService.Start), Loaded=$($nvService.KernelModuleStarted) ($($nvService.KernelModuleState))")
$mdLines.Add("- **PlxSvc Service**: Start=$($plxService.Start), EnablePciBarProbe=$($plxService.EnablePciBarProbe), Loaded=$($plxService.KernelModuleStarted) ($($plxService.KernelModuleState))")
$mdLines.Add("")
$mdLines.Add("## Device Resource & Driver Status Summary")
$mdLines.Add("")
$mdLines.Add("| Instance | Present | PnP Status / Code / NtStatus | Control\\AllocConfig | Registry BootConfig | CM BOOT_LOG_CONF | CM ALLOC_LOG_CONF | V100 Full BARs (`16M+32G+32M`) |")
$mdLines.Add("|---|---|---|---|---|---|---|---|")
foreach ($item in $inventory) {
    $barSummary = if ($null -ne $item.V100AllBarsAssigned) { [string]$item.V100AllBarsAssigned } else { "N/A (Bridge/Sibling)" }
    $stLabel = "$($item.ErrorCodeMeaning)" + $(if ($item.ProblemStatusHex) { " ($($item.ProblemStatusHex))" } else { "" })
    $cmBootCount = @($item.CfgMgrDetail.BootLogConf).Count
    $cmAllocCount = @($item.CfgMgrDetail.AllocLogConf).Count
    $mdLines.Add("| ``$($item.InstancePath)`` | $($item.PresentInCim) | $stLabel | $($item.HasControlAllocConfig) | $($item.HasBootConfig) | $cmBootCount | $cmAllocCount | **$barSummary** |")
}
$mdLines.Add("")
$mdLines.Add("## Detailed Decoded Memory Descriptors (Connected & Root Devices)")
foreach ($item in ($inventory | Where-Object { $_.PresentInCim -or $_.InstancePath -like "*PNP0A08*" })) {
    $mdLines.Add("")
    $mdLines.Add("### ``$($item.InstancePath)`` ($($item.LocationInformation))")
    $mdLines.Add("- **PnP State**: $($item.ErrorCodeMeaning) | ProblemStatus=$($item.ProblemStatusHex)")
    $mdLines.Add("- **Control\\AllocConfig (Registry) Descriptors**:")
    if (@($item.AllocConfigDescriptors).Count -eq 0) {
        $mdLines.Add("  - *(None)*")
    } else {
        foreach ($d in @($item.AllocConfigDescriptors)) {
            $mdLines.Add("  - ``[#$($d.DescriptorIndex)]`` ``$($d.TypeName)`` Flags=``$($d.FlagsHex)`` Pref=``$($d.Prefetchable)`` Start=``$($d.StartHex)`` End=``$($d.EndHex)`` Len=``$($d.LengthHex)`` Role=``$($d.InferredRole)`` ($($d.ScaleNote))")
        }
    }
    $mdLines.Add("- **LogConf\\BootConfig (Registry) Descriptors**:")
    if (@($item.BootConfigDescriptors).Count -eq 0) {
        $mdLines.Add("  - *(None)*")
    } else {
        foreach ($d in @($item.BootConfigDescriptors)) {
            $mdLines.Add("  - ``[#$($d.DescriptorIndex)]`` ``$($d.TypeName)`` Flags=``$($d.FlagsHex)`` Pref=``$($d.Prefetchable)`` Start=``$($d.StartHex)`` End=``$($d.EndHex)`` Len=``$($d.LengthHex)`` ($($d.ScaleNote))")
        }
    }
    $mdLines.Add("- **CM BOOT_LOG_CONF (cfgmgr32.dll)**:")
    if (@($item.CfgMgrDetail.BootLogConf).Count -eq 0) {
        $mdLines.Add("  - *(None)*")
    } else {
        foreach ($cd in @($item.CfgMgrDetail.BootLogConf)) {
            $mdLines.Add("  - ``[#$($cd.Index)]`` ResType=``$($cd.ResType)`` Flags=``$($cd.FlagsHex)`` Start=``$($cd.StartHex)`` End=``$($cd.EndHex)`` Len=``$($cd.LengthHex)``")
        }
    }
    $mdLines.Add("- **CM ALLOC_LOG_CONF (cfgmgr32.dll)**:")
    if (@($item.CfgMgrDetail.AllocLogConf).Count -eq 0) {
        $mdLines.Add("  - *(None)*")
    } else {
        foreach ($cd in @($item.CfgMgrDetail.AllocLogConf)) {
            $mdLines.Add("  - ``[#$($cd.Index)]`` ResType=``$($cd.ResType)`` Flags=``$($cd.FlagsHex)`` Start=``$($cd.StartHex)`` End=``$($cd.EndHex)`` Len=``$($cd.LengthHex)``")
        }
    }
    $mdLines.Add("- **Requirements (Basic / Filtered Vectors)**:")
    foreach ($vecPair in @(@("Basic", $item.BasicConfigRequirements), @("Filtered", $item.FilteredConfigRequirements))) {
        $vName = $vecPair[0]; $vList = @($vecPair[1])
        if ($vList.Count -gt 0) {
            foreach ($alt in $vList) {
                foreach ($rd in @($alt.Descriptors)) {
                    if ($rd.Type -in 3,7,129) {
                        $mdLines.Add("  - ``$vName[alt=$($alt.AltIndex),#$($rd.Index)]`` opt=``$($rd.Option)`` ``$($rd.TypeName)`` flags=``$($rd.FlagsHex)`` len=``$($rd.LengthHex)`` align=``$($rd.AlignHex)`` min=``$($rd.MinHex)`` max=``$($rd.MaxHex)`` $($rd.Note)")
                    }
                }
            }
        }
    }
}
Write-FlushText -FilePath (Join-Path $bundleDir "03_pci_resource_audit.md") -Content ($mdLines -join "`r`n")

# 3. Dynamic Event Log Channel Discovery & Kernel-Boot Provenance Correlation
$evtxDir = Join-Path $bundleDir "04_event_logs"
New-Item -ItemType Directory -Path $evtxDir -Force | Out-Null

$xpathQuery = "*[System[TimeCreated[@SystemTime>='$bootIsoUtc']]]"
$bootWinStart = $lastBoot.AddSeconds(-120).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ss.fffZ")
$bootWinEnd   = $lastBoot.AddSeconds(300).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ss.fffZ")
$kbXpath      = "*[System[Provider[@Name='Microsoft-Windows-Kernel-Boot'] and TimeCreated[@SystemTime>='$bootWinStart' and @SystemTime<='$bootWinEnd']]]"

$allChannels = & wevtutil.exe el 2>$null
$matchedChannels = @("System", "Application")
$kernelBootSearchChannels = @("System")
if ($allChannels) {
    foreach ($ch in $allChannels) {
        if ($ch -match '(?i)(WHEA|Kernel-PnP|PCI|Thunderbolt|DriverFrameworks-UserMode|Kernel-Boot|Diagnostics-Performance)') {
            if ($matchedChannels -notcontains $ch) {
                $matchedChannels += $ch
            }
        }
        if ($ch -match '(?i)Kernel-Boot') {
            if ($kernelBootSearchChannels -notcontains $ch) {
                $kernelBootSearchChannels += $ch
            }
        }
    }
}

$channelSummary = @()
foreach ($ch in $matchedChannels) {
    $safeName = ($ch -replace '[^A-Za-z0-9_.-]','_')
    $evtxPath = Join-Path $evtxDir "${safeName}.evtx"
    $xmlPath  = Join-Path $evtxDir "${safeName}_boot_session.xml"
    & wevtutil.exe epl $ch $evtxPath "/q:$xpathQuery" /ow:true 2>$null
    $eplExit = $LASTEXITCODE
    $xmlTxt = & wevtutil.exe qe $ch "/q:$xpathQuery" /f:RenderedXml /e:Events 2>$null | Out-String
    if (-not [string]::IsNullOrWhiteSpace($xmlTxt)) {
        Write-FlushText -FilePath $xmlPath -Content $xmlTxt
    }
    $channelSummary += [PSCustomObject]@{
        ChannelName = $ch
        ExportFile  = "${safeName}.evtx"
        ExitCode    = $eplExit
    }
}

$kbRecords = @()
$kbRawXmlParts = New-Object System.Collections.Generic.List[string]
foreach ($kbCh in $kernelBootSearchChannels) {
    $rawKb = & wevtutil.exe qe $kbCh "/q:$kbXpath" /f:RenderedXml /e:Events 2>$null | Out-String
    if ([string]::IsNullOrWhiteSpace($rawKb)) {
        continue
    }
    $kbRawXmlParts.Add("<!-- Channel: $kbCh -->`r`n$rawKb") | Out-Null
    try {
        [xml]$doc = $rawKb
        $evtNodes = $doc.SelectNodes("//*[local-name()='Event']")
        foreach ($ev in $evtNodes) {
            $sys = $ev.System
            $evtId = if ($sys.EventID) { [int]$sys.EventID.'#text' } else { $null }
            if ($null -eq $evtId -and $sys.EventID) {
                try { $evtId = [int]$sys.EventID } catch {}
            }
            $recId = if ($sys.EventRecordID) { $sys.EventRecordID } else { $null }
            $tc = if ($sys.TimeCreated) { $sys.TimeCreated.SystemTime } else { $null }
            $fields = @{}
            if ($ev.EventData -and $ev.EventData.Data) {
                foreach ($d in $ev.EventData.Data) {
                    $k = if ($d.Name) { [string]$d.Name } else { "unnamed" }
                    $fields[$k] = [string]$d.'#text'
                }
            }
            $kbRecords += [PSCustomObject]@{
                Channel              = $kbCh
                RecordId             = $recId
                EventId              = $evtId
                TimeCreatedUtc       = $tc
                CorrelatedToLastBoot = $true
                NamedFields          = $fields
            }
        }
    } catch {
        Add-Undetermined "Kernel-Boot XML parse warning on channel ${kbCh}: $($_.Exception.Message)"
    }
}

if ($kbRawXmlParts.Count -gt 0) {
    Write-FlushText -FilePath (Join-Path $evtxDir "kernel_boot_events.xml") -Content ($kbRawXmlParts -join "`r`n")
} else {
    Add-Undetermined "No Microsoft-Windows-Kernel-Boot events found in window [$bootWinStart .. $bootWinEnd] across ($($kernelBootSearchChannels -join ', '))"
}
Write-FlushText -FilePath (Join-Path $evtxDir "kernel_boot_correlation.json") -Content (([PSCustomObject]@{
    LastBootUpTimeUtc     = $bootIsoUtc
    SearchWindowStartUtc  = $bootWinStart
    SearchWindowEndUtc    = $bootWinEnd
    SearchedChannels      = $kernelBootSearchChannels
    MatchedEventCount     = $kbRecords.Count
    Events                = $kbRecords
}) | ConvertTo-Json -Depth 6)

# 4. Crash & LiveKernelReports Inventory
$dumpPaths = @(
    "C:\Windows\Minidump",
    "C:\Windows\LiveKernelReports",
    "C:\Windows\MEMORY.DMP"
)
$dumpInventory = @()
foreach ($dp in $dumpPaths) {
    if (Test-Path -LiteralPath $dp) {
        $items = Get-ChildItem -LiteralPath $dp -Recurse -File -ErrorAction SilentlyContinue
        foreach ($f in $items) {
            $dumpInventory += [PSCustomObject]@{
                FullName         = $f.FullName
                LengthBytes      = $f.Length
                LastWriteTimeUtc = $f.LastWriteTimeUtc.ToString("o")
                CreatedThisBoot  = ($f.LastWriteTime -ge $lastBoot)
            }
        }
    }
}
Write-FlushText -FilePath (Join-Path $bundleDir "05_dumps_inventory.json") -Content $(if ($dumpInventory.Count -eq 0) { "[]" } else { ConvertTo-Json -InputObject @($dumpInventory) -Depth 4 })

# 5. Collection Metadata (written before manifest so it is included in 00_source_manifest.json)
$meta = [PSCustomObject]@{
    RunLabel                = $RunLabel
    CollectorVersion        = "v3-CMBootAlloc-ACPI"
    CollectionUtc           = $ts
    LocalBundleDir          = $bundleDir
    OSCaption               = $os.Caption
    OSVersion               = $os.Version
    OSBuildNumber           = $os.BuildNumber
    LastBootUpTimeUtc       = $bootIsoUtc
    HiberbootEnabled        = $hiberbootEnabled
    AcpiV100PreserveFound   = $hasV100PreserveSsdt
    AcpiSsdtRegistryKeys    = $acpiSsdtKeys
    PnPPciHackFlagsPresent  = $hackFlagsPresent
    PnPPciHackFlagsHex      = if ($null -ne $hackFlagsValue) { ("0x{0:x}" -f $hackFlagsValue) } else { $null }
    DeviceInstallPolicy     = $deviceInstallPolicy
    ServiceStates           = $serviceStates
    KernelBootEventCount    = $kbRecords.Count
    CommandStatuses         = $commandStatuses
    EventLogChannels        = $channelSummary
    UndeterminedAndFailed   = $undeterminedItems
}
Write-FlushText -FilePath (Join-Path $bundleDir "00_collection_metadata.json") -Content ($meta | ConvertTo-Json -Depth 6)

# 6. Generate 00_source_manifest.json (excluding manifest & mirror receipt files)
$excludedFromManifest = @("00_source_manifest.json", "00_source_manifest.sha256.txt", "99_mirror_verification.json")
$sourceFiles = Get-ChildItem -LiteralPath $bundleDir -Recurse -File | Sort-Object FullName
$manifestEntries = @()
$normBase = ($bundleDir.TrimEnd('\')) + "\"
foreach ($sf in $sourceFiles) {
    if ($excludedFromManifest -contains $sf.Name) {
        continue
    }
    $rel = $sf.FullName.Substring($normBase.Length)
    $h = (Get-FileHash -LiteralPath $sf.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $manifestEntries += [PSCustomObject]@{
        RelativePath = $rel
        LengthBytes  = [int64]$sf.Length
        SHA256       = $h
    }
}
$manifestObj = [PSCustomObject]@{
    SessionFolder   = $sessionFolderName
    CreatedUtc      = (Get-Date).ToUniversalTime().ToString("o")
    IntegrityNote   = "SHA256 verifies accidental corruption/mirror completeness; not cryptographic provenance."
    ExcludedFiles   = $excludedFromManifest
    FileCount       = $manifestEntries.Count
    Files           = $manifestEntries
}
$manifestPath = Join-Path $bundleDir "00_source_manifest.json"
Write-FlushText -FilePath $manifestPath -Content ($manifestObj | ConvertTo-Json -Depth 6)
$manifestSelfSha = (Get-FileHash -LiteralPath $manifestPath -Algorithm SHA256).Hash.ToLowerInvariant()
Write-FlushText -FilePath (Join-Path $bundleDir "00_source_manifest.sha256.txt") -Content "$manifestSelfSha  00_source_manifest.json`r`n"

# 7. Mirror with size + SHA-256 verification to available targets (never fail local capture)
$mirrorResults = @()
if (-not $SkipMirror) {
    $targets = Resolve-MirrorTargets -SessionFolderName $sessionFolderName
    foreach ($t in $targets) {
        if (-not $t.Available -or [string]::IsNullOrWhiteSpace($t.DestinationPath)) {
            $mirrorResults += [PSCustomObject]@{
                TargetName       = $t.TargetName
                Available        = $false
                ResolutionMethod = $t.ResolutionMethod
                DestinationPath  = $t.DestinationPath
                Status           = "SKIPPED_NOT_MOUNTED_OR_ABSENT"
                VerifiedCount    = 0
                ExpectedCount    = $manifestEntries.Count
                MismatchFiles    = @()
            }
            continue
        }

        if ($t.DestinationPath.TrimEnd('\') -eq $bundleDir.TrimEnd('\')) {
            continue
        }

        $verifiedCount = 0
        $mismatches = @()
        $copyError = $null
        try {
            New-Item -ItemType Directory -Path $t.DestinationPath -Force | Out-Null
            foreach ($me in $manifestEntries) {
                $srcPath = Join-Path $bundleDir $me.RelativePath
                $dstPath = Join-Path $t.DestinationPath $me.RelativePath
                $dstParent = Split-Path -Parent $dstPath
                if (-not (Test-Path -LiteralPath $dstParent)) {
                    New-Item -ItemType Directory -Path $dstParent -Force | Out-Null
                }
                Copy-Item -LiteralPath $srcPath -Destination $dstPath -Force
                $dstItem = Get-Item -LiteralPath $dstPath -ErrorAction SilentlyContinue
                $dstSha = if ($dstItem) { (Get-FileHash -LiteralPath $dstPath -Algorithm SHA256).Hash.ToLowerInvariant() } else { $null }
                if ($dstItem -and ([int64]$dstItem.Length -eq $me.LengthBytes) -and ($dstSha -eq $me.SHA256)) {
                    $verifiedCount++
                } else {
                    $mismatches += [PSCustomObject]@{
                        RelativePath   = $me.RelativePath
                        ExpectedBytes  = $me.LengthBytes
                        ActualBytes    = if ($dstItem) { [int64]$dstItem.Length } else { -1 }
                        ExpectedSHA256 = $me.SHA256
                        ActualSHA256   = $dstSha
                    }
                }
            }
            Copy-Item -LiteralPath $manifestPath -Destination (Join-Path $t.DestinationPath "00_source_manifest.json") -Force
            Copy-Item -LiteralPath (Join-Path $bundleDir "00_source_manifest.sha256.txt") -Destination (Join-Path $t.DestinationPath "00_source_manifest.sha256.txt") -Force
            try {
                if ($t.DriveLetter -match '^[A-Za-z]$') {
                    Write-VolumeCache -DriveLetter $t.DriveLetter -ErrorAction SilentlyContinue
                }
            } catch {}
        } catch {
            $copyError = $_.Exception.Message
        }

        $okMirror = ($null -eq $copyError) -and ($mismatches.Count -eq 0) -and ($verifiedCount -eq $manifestEntries.Count)
        $mirrorResults += [PSCustomObject]@{
            TargetName       = $t.TargetName
            Available        = $true
            ResolutionMethod = $t.ResolutionMethod
            DestinationPath  = $t.DestinationPath
            Status           = if ($okMirror) { "VERIFIED_OK" } elseif ($copyError) { "COPY_ERROR: $copyError" } else { "HASH_OR_SIZE_MISMATCH" }
            VerifiedCount    = $verifiedCount
            ExpectedCount    = $manifestEntries.Count
            MismatchFiles    = $mismatches
        }
    }
}

$mirrorReceiptPath = Join-Path $bundleDir "99_mirror_verification.json"
Write-FlushText -FilePath $mirrorReceiptPath -Content (([PSCustomObject]@{
    PrimaryLocalDir       = $bundleDir
    SourceManifestSHA256  = $manifestSelfSha
    Mirrors               = $mirrorResults
}) | ConvertTo-Json -Depth 6)

foreach ($mr in $mirrorResults) {
    if ($mr.Available -and $mr.DestinationPath) {
        try {
            Copy-Item -LiteralPath $mirrorReceiptPath -Destination (Join-Path $mr.DestinationPath "99_mirror_verification.json") -Force
        } catch {}
    }
}

try {
    $localDl = ($bundleDir -replace '^([A-Za-z]):.*$','$1')
    if ($localDl -match '^[A-Za-z]$') {
        Write-VolumeCache -DriveLetter $localDl -ErrorAction SilentlyContinue
    }
} catch {}

Write-Host "[COMPLETE] Primary Local Bundle: $bundleDir ($($manifestEntries.Count) files, manifest SHA256=$manifestSelfSha)"
foreach ($mr in $mirrorResults) {
    Write-Host "  Mirror [$($mr.TargetName)]: $($mr.Status) -> $($mr.DestinationPath) ($($mr.VerifiedCount)/$($mr.ExpectedCount) verified)"
}

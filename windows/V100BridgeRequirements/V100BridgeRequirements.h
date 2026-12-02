#pragma once

#ifdef V100_USERMODE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#ifndef _NTDEF_
typedef LONG NTSTATUS;
#endif
#else
#include <ntddk.h>
#include <wdmsec.h>
#include <ntstrsafe.h>
#include <TraceLoggingProvider.h>
#endif

#include "v100_req_policy.h"

#define V100_POOL_TAG '001V'

#define V100_CTRL_DEVICE_NAME   L"\\Device\\V100BridgeReqDiag"
#define V100_CTRL_SYMLINK_NAME  L"\\DosDevices\\V100BridgeReqDiag"
#define V100_CTRL_WIN32_PATH    L"\\\\.\\V100BridgeReqDiag"

#ifndef V100_USERMODE
/* {A17C9B42-81E5-4D1F-9B6E-10DE1DF20001} */
TRACELOGGING_DECLARE_PROVIDER(gV100EtwProvider);
#endif

#define FILE_DEVICE_V100_DIAG 0x8749U
#define IOCTL_V100_GET_TELEMETRY CTL_CODE(FILE_DEVICE_V100_DIAG, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_V100_SAMPLE_HOPS   CTL_CODE(FILE_DEVICE_V100_DIAG, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

#define V100_MAX_HOP_SAMPLES    32U

typedef enum _V100_DO_KIND {
    V100DoKindControl = 0,
    V100DoKindRegisteredBridgeUpper = 1,
    V100DoKindEarlyChildBusFilter = 2
} V100_DO_KIND;

typedef enum _V100_TRACE_PHASE {
    V100PhaseDriverEntry = 0,
    V100PhaseAddDevice,
    V100PhaseChildAttach,
    V100PhaseIrpDown,
    V100PhaseIrpComplete,
    V100PhaseMutate,
    V100PhaseStartRaw,
    V100PhaseStartTranslated,
    V100PhaseRemove,
    V100PhaseFastIoDetach,
    V100PhaseError
} V100_TRACE_PHASE;

#define V100_RING_CAPACITY      512U
#define V100_MAX_SNAP_DESCS     32U
#define V100_EXP_ID_MAX_CHARS   64U

#pragma pack(push, 1)
typedef struct _V100_TRACE_RECORD {
    UINT64 SequenceId;
    UINT64 InterruptTime100ns;
    UINT32 DoKind;
    UINT32 Role;
    UINT32 Mode;
    UINT32 Phase;
    UINT32 IrpMinor;
    UINT32 Decision;
    NTSTATUS Status;
    UINT32 BusNumber;
    UINT32 DevFunc;         /* (Device << 16) | Function */
    UINT32 AltIndex;
    UINT32 DescIndex;
    UINT8  ResType;
    UINT8  ResOption;
    UINT16 ResFlags;
    UINT64 MinAddress;
    UINT64 MaxAddress;
    UINT64 Length;
    UINT64 Alignment;
} V100_TRACE_RECORD;

typedef struct _V100_MUTATION_SUMMARY {
    BOOLEAN Attempted;
    BOOLEAN Applied;
    UINT8   Reserved[2];
    UINT32  Role;
    UINT32  IrpMinor;
    UINT32  Decision;
    NTSTATUS EncodeStatus;
    UINT32  AltCount;
    UINT32  MutatedAltCount;
    UINT64  OrigLength;
    UINT64  OrigAlignment;
    UINT64  NewLength;
    UINT64  NewAlignment;
    UINT64  InterruptTime100ns;
} V100_MUTATION_SUMMARY;

typedef struct _V100_REQ_SNAPSHOT {
    BOOLEAN Valid;
    UINT8   Reserved[3];
    UINT32  Role;
    UINT32  IrpMinor;
    UINT32  AltCount;
    UINT32  EntryCount;
    UINT64  InterruptTime100ns;
    V100_TRACE_RECORD Entries[V100_MAX_SNAP_DESCS];
} V100_REQ_SNAPSHOT;

typedef struct _V100_TELEMETRY_SNAPSHOT {
    UINT32 StructVersion;
    UINT32 StructSize;
    CHAR   ExperimentId[V100_EXP_ID_MAX_CHARS];
    UINT32 ActiveMode;
    UINT32 TargetRoleMask;
    UINT32 AllowIrpPathMask;
    UINT32 AttachedRoleMask;     /* Distinguishes FilterAbsentFromTargetStack vs NoRelevantDescriptor */
    BOOLEAN SelfCheckPassed;
    UINT8   Reserved[3];
    NTSTATUS SelfCheckStatus;
    UINT64 TotalEvents;
    UINT64 DroppedEvents;
    UINT32 RingCount;
    UINT32 Reserved2;
    BOOLEAN FirstErrorValid;
    UINT8   Reserved3[7];
    V100_TRACE_RECORD FirstError;
    V100_MUTATION_SUMMARY MutationSummary;
    V100_REQ_SNAPSHOT RelevantReqSnapshot;
    V100_TRACE_RECORD Ring[V100_RING_CAPACITY];
} V100_TELEMETRY_SNAPSHOT;

typedef struct _V100_HOP_SAMPLE {
    UINT64   InterruptTime100ns;
    UINT64   EndInterruptTime100ns;
    UINT32   Role;
    UINT32   BusNumber;
    UINT32   DevFunc;
    NTSTATUS ReadStatus;
    UINT32   BytesRead;
    UINT16   VendorId;
    UINT16   DeviceId;
    UINT16   Command;
    UINT16   Status;
    UINT8    HeaderType;
    UINT8    PmCapOff;
    UINT16   PmCsr;
    UINT8    PcieCapOff;
    UINT8    PciePortType;
    UINT16   PcieDevCtl;
    UINT16   PcieDevSta;
    UINT32   PcieLnkCap;
    UINT16   PcieLnkCtl;
    UINT16   PcieLnkSta;
    UINT16   MemBase;
    UINT16   MemLimit;
    UINT16   PrefBase;
    UINT16   PrefLimit;
    UINT32   PrefBaseUpper32;
    UINT32   PrefLimitUpper32;
    UINT32   BusNumbers18;
    UINT32   Bars[6];
} V100_HOP_SAMPLE;

typedef struct _V100_HOP_SNAPSHOT {
    UINT32          StructVersion;
    UINT32          StructSize;
    UINT64          SnapshotTime100ns;
    UINT32          Count;
    UINT32          Reserved;
    V100_HOP_SAMPLE Hops[V100_MAX_HOP_SAMPLES];
} V100_HOP_SNAPSHOT;
#pragma pack(pop)

#ifndef V100_USERMODE
typedef struct _V100_FILTER_EXT {
    LIST_ENTRY         ActiveLink;
    BOOLEAN            InActiveList;
    V100_DO_KIND       Kind;
    v100_bridge_role_t Role;
    PDEVICE_OBJECT     SelfDo;
    PDEVICE_OBJECT     LowerDevice;
    PDEVICE_OBJECT     PhysicalDeviceObject;
    IO_REMOVE_LOCK     RemoveLock;
    EX_RUNDOWN_REF     IoRundown;
    ULONG              BusNumber;
    ULONG              DevFuncAddress;
    BOOLEAN            Removed;
    BOOLEAN            DetachedByFastIo;
    volatile LONG      SurpriseRemoved;
    volatile LONG      DeletedFlag;
    PDEVICE_OBJECT     NhiChildPdo;
} V100_FILTER_EXT, *PV100_FILTER_EXT;

typedef struct _V100_TRACKED_CHILD_PDO {
    LIST_ENTRY         Link;
    PDEVICE_OBJECT     ChildPdo;
    PDEVICE_OBJECT     BusFilterDo;
    v100_bridge_role_t Role;
    BOOLEAN            SeenInLastBusRelations;
} V100_TRACKED_CHILD_PDO, *PV100_TRACKED_CHILD_PDO;
#endif

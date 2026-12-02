#include "V100BridgeRequirements.h"

/* Ensure Windows kernel headers match portable policy constants at compile time */
C_ASSERT(CmResourceTypeMemory == V100_CM_RESOURCE_MEMORY_TYPE);
C_ASSERT(CmResourceTypeMemoryLarge == V100_CM_RESOURCE_MEMORY_LARGE_TYPE);
C_ASSERT(CM_RESOURCE_MEMORY_PREFETCHABLE == V100_CM_RESOURCE_MEMORY_PREFETCHABLE);
C_ASSERT(CM_RESOURCE_MEMORY_WINDOW_DECODE == V100_CM_RESOURCE_MEMORY_WINDOW_DECODE);
C_ASSERT(CM_RESOURCE_MEMORY_LARGE_40 == V100_CM_RESOURCE_MEMORY_LARGE_40);
C_ASSERT(CM_RESOURCE_MEMORY_LARGE_48 == V100_CM_RESOURCE_MEMORY_LARGE_48);
C_ASSERT(CM_RESOURCE_MEMORY_LARGE_64 == V100_CM_RESOURCE_MEMORY_LARGE_64);

/* {B428749D-9526-4E0A-A391-10DE1DF28749} */
static const GUID V100_CTRL_DEVCLASS_GUID = {
    0xb428749d, 0x9526, 0x4e0a, { 0xa3, 0x91, 0x10, 0xde, 0x1d, 0xf2, 0x87, 0x49 }
};

/* {A17C9B42-81E5-4D1F-9B6E-10DE1DF20001} */
TRACELOGGING_DEFINE_PROVIDER(
    gV100EtwProvider,
    "V100BridgeRequirements",
    (0xa17c9b42, 0x81e5, 0x4d1f, 0x9b, 0x6e, 0x10, 0xde, 0x1d, 0xf2, 0x00, 0x01));

#define V100_MAX_ALTERNATIVES_SCAN  32U
#define V100_MAX_DESCS_PER_ALT      256U

typedef struct _V100_GLOBALS {
    PDRIVER_OBJECT          DriverObject;
    PDEVICE_OBJECT          ControlDo;
    BOOLEAN                 SymlinkCreated;
    BOOLEAN                 EtwRegistered;

    v100_filter_mode_t      Mode;
    v100_pad_spec_t         PadSpec;

    KSPIN_LOCK              ChildListLock;
    KMUTEX                  BusRelationsMutex;
    LIST_ENTRY              TrackedChildrenHead;

    KSPIN_LOCK              ActiveDevicesLock;
    LIST_ENTRY              ActiveDevicesHead;

    KSPIN_LOCK              TelemetryLock;
    V100_TELEMETRY_SNAPSHOT Telemetry;
    UINT32                  RingWriteIdx;
} V100_GLOBALS;

static V100_GLOBALS gV100;

DRIVER_INITIALIZE DriverEntry;
static DRIVER_UNLOAD V100DriverUnload;
static DRIVER_ADD_DEVICE V100AddDevice;
static FAST_IO_DETACH_DEVICE V100FastIoDetachDevice;
static IO_COMPLETION_ROUTINE V100SyncCompletion;

_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLOSE)
_Dispatch_type_(IRP_MJ_CLEANUP)
static DRIVER_DISPATCH V100DispatchCreateClose;

_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
static DRIVER_DISPATCH V100DispatchDeviceControl;

_Dispatch_type_(IRP_MJ_POWER)
static DRIVER_DISPATCH V100DispatchPower;

_Dispatch_type_(IRP_MJ_PNP)
static DRIVER_DISPATCH V100DispatchPnp;

static DRIVER_DISPATCH V100DispatchPassThrough;

static FAST_IO_DISPATCH gV100FastIoDispatch = {
    sizeof(FAST_IO_DISPATCH),
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    V100FastIoDetachDevice
};

/* --- Telemetry & ETW Helpers --- */

static void V100RecordEvent(_In_ const V100_TRACE_RECORD *srcRec, _In_ BOOLEAN isError)
{
    KIRQL oldIrql;
    V100_TRACE_RECORD rec = *srcRec;

    rec.InterruptTime100ns = KeQueryInterruptTime();
    rec.Mode = (UINT32)gV100.Mode;

    KeAcquireSpinLock(&gV100.TelemetryLock, &oldIrql);
    gV100.Telemetry.TotalEvents++;
    rec.SequenceId = gV100.Telemetry.TotalEvents;

    if (isError && !gV100.Telemetry.FirstErrorValid) {
        gV100.Telemetry.FirstErrorValid = TRUE;
        gV100.Telemetry.FirstError = rec;
    }

    if (gV100.Telemetry.RingCount == V100_RING_CAPACITY) {
        gV100.Telemetry.DroppedEvents++;
    } else {
        gV100.Telemetry.RingCount++;
    }
    gV100.Telemetry.Ring[gV100.RingWriteIdx] = rec;
    gV100.RingWriteIdx = (gV100.RingWriteIdx + 1U) % V100_RING_CAPACITY;
    KeReleaseSpinLock(&gV100.TelemetryLock, oldIrql);

    if (gV100.EtwRegistered) {
        TraceLoggingWrite(
            gV100EtwProvider,
            "V100TraceEvent",
            TraceLoggingUInt64(rec.SequenceId, "SeqId"),
            TraceLoggingUInt32(rec.DoKind, "DoKind"),
            TraceLoggingUInt32(rec.Role, "Role"),
            TraceLoggingUInt32(rec.Mode, "Mode"),
            TraceLoggingUInt32(rec.Phase, "Phase"),
            TraceLoggingUInt32(rec.IrpMinor, "IrpMinor"),
            TraceLoggingUInt32(rec.Decision, "Decision"),
            TraceLoggingHexInt32(rec.Status, "Status"),
            TraceLoggingUInt32(rec.BusNumber, "Bus"),
            TraceLoggingHexUInt32(rec.DevFunc, "DevFunc"),
            TraceLoggingUInt32(rec.AltIndex, "Alt"),
            TraceLoggingUInt32(rec.DescIndex, "Desc"),
            TraceLoggingUInt8(rec.ResType, "ResType"),
            TraceLoggingHexUInt16(rec.ResFlags, "ResFlags"),
            TraceLoggingHexUInt64(rec.MinAddress, "MinAddr"),
            TraceLoggingHexUInt64(rec.MaxAddress, "MaxAddr"),
            TraceLoggingHexUInt64(rec.Length, "Length"),
            TraceLoggingHexUInt64(rec.Alignment, "Align"));
    }
}

static void V100LogSimple(
    _In_opt_ const V100_FILTER_EXT *ext,
    _In_ V100_TRACE_PHASE phase,
    _In_ UINT32 irpMinor,
    _In_ UINT32 decision,
    _In_ NTSTATUS status)
{
    V100_TRACE_RECORD rec;
    RtlZeroMemory(&rec, sizeof(rec));
    rec.DoKind = ext ? (UINT32)ext->Kind : (UINT32)V100DoKindControl;
    rec.Role = ext ? (UINT32)ext->Role : (UINT32)V100_ROLE_PASSTHROUGH;
    rec.Phase = (UINT32)phase;
    rec.IrpMinor = irpMinor;
    rec.Decision = decision;
    rec.Status = status;
    rec.BusNumber = ext ? ext->BusNumber : 0xFFFFFFFFU;
    rec.DevFunc = ext ? ext->DevFuncAddress : 0xFFFFFFFFU;
    V100RecordEvent(&rec, (phase == V100PhaseError) || !NT_SUCCESS(status));
}

static void V100MarkAttachedRole(_In_ v100_bridge_role_t role)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&gV100.TelemetryLock, &oldIrql);
    gV100.Telemetry.AttachedRoleMask |= V100_ROLE_BIT(role);
    KeReleaseSpinLock(&gV100.TelemetryLock, oldIrql);
}

/* --- WDK Native Resource Self-Check --- */

static NTSTATUS V100RunNativeResourceSelfCheck(void)
{
    IO_RESOURCE_DESCRIPTOR desc;
    ULONGLONG minOut = 0, maxOut = 0, lenOut = 0, alignOut = 0;
    NTSTATUS status;

    RtlZeroMemory(&desc, sizeof(desc));
    desc.Type = CmResourceTypeMemoryLarge;
    desc.Flags = CM_RESOURCE_MEMORY_PREFETCHABLE |
                 CM_RESOURCE_MEMORY_WINDOW_DECODE |
                 CM_RESOURCE_MEMORY_LARGE_40;

    status = RtlIoEncodeMemIoResource(
        &desc,
        CmResourceTypeMemoryLarge,
        V100_INNER_COLLAPSED_64G_64M,
        V100_MIN_ALIGN_32G,
        0ULL,
        0xFFFFFFFFFFFFFFFFULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    lenOut = RtlIoDecodeMemIoResource(&desc, &alignOut, &minOut, &maxOut);
    if (lenOut != V100_INNER_COLLAPSED_64G_64M || alignOut != V100_MIN_ALIGN_32G) {
        return STATUS_DATA_ERROR;
    }

    status = RtlIoEncodeMemIoResource(
        &desc,
        CmResourceTypeMemoryLarge,
        V100_TARGET_LEN_128G,
        V100_MIN_ALIGN_32G,
        minOut,
        maxOut);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    lenOut = RtlIoDecodeMemIoResource(&desc, &alignOut, &minOut, &maxOut);
    if (lenOut != V100_TARGET_LEN_128G ||
        alignOut != V100_MIN_ALIGN_32G ||
        (desc.Flags & CM_RESOURCE_MEMORY_LARGE_40) == 0) {
        return STATUS_DATA_ERROR;
    }

    return STATUS_SUCCESS;
}

/* --- Registry Parameter Loader --- */

static void V100QueryRegDword(_In_ HANDLE key, _In_ PCWSTR name, _Inout_ UINT32 *val)
{
    UNICODE_STRING valName;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG resultLen = 0;

    RtlInitUnicodeString(&valName, name);
    if (NT_SUCCESS(ZwQueryValueKey(key, &valName, KeyValuePartialInformation, buf, sizeof(buf), &resultLen))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            *val = *(const ULONG *)info->Data;
        }
    }
}

static void V100QueryRegQword(_In_ HANDLE key, _In_ PCWSTR name, _Inout_ UINT64 *val)
{
    UNICODE_STRING valName;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONGLONG)];
    ULONG resultLen = 0;

    RtlInitUnicodeString(&valName, name);
    if (NT_SUCCESS(ZwQueryValueKey(key, &valName, KeyValuePartialInformation, buf, sizeof(buf), &resultLen))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_QWORD && info->DataLength == sizeof(ULONGLONG)) {
            *val = *(const ULONGLONG *)info->Data;
        }
    }
}

static void V100QueryRegSzAscii(_In_ HANDLE key, _In_ PCWSTR name, _Out_writes_(dstCap) CHAR *dst, _In_ SIZE_T dstCap)
{
    UNICODE_STRING valName;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + V100_EXP_ID_MAX_CHARS * sizeof(WCHAR)];
    ULONG resultLen = 0;

    if (dstCap == 0) {
        return;
    }
    dst[0] = '\0';

    RtlInitUnicodeString(&valName, name);
    if (NT_SUCCESS(ZwQueryValueKey(key, &valName, KeyValuePartialInformation, buf, sizeof(buf), &resultLen))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_SZ && info->DataLength >= sizeof(WCHAR)) {
            SIZE_T wcharCount = info->DataLength / sizeof(WCHAR);
            const WCHAR *wstr = (const WCHAR *)info->Data;
            SIZE_T i;
            for (i = 0; i + 1 < dstCap && i < wcharCount && wstr[i] != L'\0'; ++i) {
                dst[i] = (wstr[i] < 0x80) ? (CHAR)wstr[i] : '?';
            }
            dst[i] = '\0';
        }
    }
}

static void V100LoadParameters(_In_ PUNICODE_STRING serviceRegPath)
{
    UNICODE_STRING paramSuffix;
    UNICODE_STRING fullPath;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    WCHAR pathBuf[512];
    UINT32 modeVal = (UINT32)V100_MODE_OBSERVE;
    UINT32 tmp32 = 0;

    /* Safe defaults: Observe only, fail-closed ExpectedOrigLength = 0 */
    gV100.Mode = V100_MODE_OBSERVE;
    RtlZeroMemory(&gV100.PadSpec, sizeof(gV100.PadSpec));
    gV100.PadSpec.allowed_role_mask = V100_ROLE_BIT(V100_ROLE_PLX_UPSTREAM);
    gV100.PadSpec.allowed_irp_path_mask = (1U << (unsigned)V100_IRP_PATH_QUERY_REQ_0B);
    gV100.PadSpec.expected_type = V100_CM_RESOURCE_MEMORY_LARGE_TYPE;
    gV100.PadSpec.required_flags_mask =
        V100_CM_RESOURCE_MEMORY_PREFETCHABLE | V100_CM_RESOURCE_MEMORY_WINDOW_DECODE;
    gV100.PadSpec.required_flags_value =
        V100_CM_RESOURCE_MEMORY_PREFETCHABLE | V100_CM_RESOURCE_MEMORY_WINDOW_DECODE;
    gV100.PadSpec.forbidden_flags_mask = 0;
    gV100.PadSpec.expected_orig_length = 0ULL;
    gV100.PadSpec.min_orig_alignment = 0ULL;
    gV100.PadSpec.target_length = V100_TARGET_LEN_128G;
    gV100.PadSpec.min_target_alignment = V100_MIN_ALIGN_32G;
    RtlStringCchCopyA(gV100.Telemetry.ExperimentId, sizeof(gV100.Telemetry.ExperimentId), "D1-observe-default");

    RtlInitUnicodeString(&paramSuffix, L"\\Parameters");
    RtlZeroMemory(pathBuf, sizeof(pathBuf));
    fullPath.Buffer = pathBuf;
    fullPath.Length = 0;
    fullPath.MaximumLength = sizeof(pathBuf);

    if (NT_SUCCESS(RtlAppendUnicodeStringToString(&fullPath, serviceRegPath)) &&
        NT_SUCCESS(RtlAppendUnicodeStringToString(&fullPath, &paramSuffix))) {
        InitializeObjectAttributes(&oa, &fullPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_READ, &oa))) {
            V100QueryRegDword(hKey, L"Mode", &modeVal);
            gV100.Mode = (modeVal == (UINT32)V100_MODE_PAD_PREFETCH) ? V100_MODE_PAD_PREFETCH : V100_MODE_OBSERVE;
            V100QueryRegDword(hKey, L"TargetRoleMask", &gV100.PadSpec.allowed_role_mask);
            V100QueryRegDword(hKey, L"AllowIrpPathMask", &gV100.PadSpec.allowed_irp_path_mask);

            tmp32 = gV100.PadSpec.expected_type;
            V100QueryRegDword(hKey, L"ExpectedType", &tmp32);
            gV100.PadSpec.expected_type = (UINT8)tmp32;

            tmp32 = gV100.PadSpec.required_flags_mask;
            V100QueryRegDword(hKey, L"RequiredFlagsMask", &tmp32);
            gV100.PadSpec.required_flags_mask = (UINT16)tmp32;

            tmp32 = gV100.PadSpec.required_flags_value;
            V100QueryRegDword(hKey, L"RequiredFlagsValue", &tmp32);
            gV100.PadSpec.required_flags_value = (UINT16)tmp32;

            V100QueryRegQword(hKey, L"ExpectedOrigLength", &gV100.PadSpec.expected_orig_length);
            V100QueryRegQword(hKey, L"MinOrigAlignment", &gV100.PadSpec.min_orig_alignment);
            V100QueryRegQword(hKey, L"TargetLength", &gV100.PadSpec.target_length);
            V100QueryRegQword(hKey, L"MinTargetAlignment", &gV100.PadSpec.min_target_alignment);
            V100QueryRegSzAscii(hKey, L"ExperimentId", gV100.Telemetry.ExperimentId, sizeof(gV100.Telemetry.ExperimentId));

            /* Fail-closed: if Mode != PAD_PREFETCH or ExpectedOrigLength == 0, stay in pure Observe mode */
            if (gV100.Mode == V100_MODE_PAD_PREFETCH && gV100.PadSpec.expected_orig_length == 0ULL) {
                gV100.Mode = V100_MODE_OBSERVE;
            }

            ZwClose(hKey);
        }
    }

    gV100.Telemetry.ActiveMode = (UINT32)gV100.Mode;
    gV100.Telemetry.TargetRoleMask = gV100.PadSpec.allowed_role_mask;
    gV100.Telemetry.AllowIrpPathMask = gV100.PadSpec.allowed_irp_path_mask;
}

/* --- Hardware ID & Device Property Parsing (PASSIVE_LEVEL) --- */

static BOOLEAN V100ParseHex4(_In_reads_(4) const WCHAR *p, _Out_ USHORT *out)
{
    USHORT v = 0;
    int i;
    for (i = 0; i < 4; ++i) {
        WCHAR c = p[i];
        v <<= 4;
        if (c >= L'0' && c <= L'9') {
            v |= (USHORT)(c - L'0');
        } else if (c >= L'A' && c <= L'F') {
            v |= (USHORT)(c - L'A' + 10);
        } else if (c >= L'a' && c <= L'f') {
            v |= (USHORT)(c - L'a' + 10);
        } else {
            return FALSE;
        }
    }
    *out = v;
    return TRUE;
}

static WCHAR V100UpCaseW(_In_ WCHAR c)
{
    return (c >= L'a' && c <= L'z') ? (WCHAR)(c - (L'a' - L'A')) : c;
}

static BOOLEAN V100MatchPrefixNoCase(_In_ const WCHAR *s, _In_ const WCHAR *lit, _In_ SIZE_T n)
{
    SIZE_T i;
    for (i = 0; i < n; ++i) {
        if (V100UpCaseW(s[i]) != V100UpCaseW(lit[i])) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN V100ReadPdoIdentity(
    _In_ PDEVICE_OBJECT pdo,
    _Out_ USHORT *venOut,
    _Out_ USHORT *devOut,
    _Out_ ULONG *busOut,
    _Out_ ULONG *addrOut)
{
    WCHAR hwBuf[256];
    ULONG len = 0;
    SIZE_T idx = 0;
    SIZE_T maxChars;
    BOOLEAN gotVen = FALSE, gotDev = FALSE;

    *venOut = 0;
    *devOut = 0;
    *busOut = 0xFFFFFFFFU;
    *addrOut = 0xFFFFFFFFU;

    RtlZeroMemory(hwBuf, sizeof(hwBuf));
    if (NT_SUCCESS(IoGetDeviceProperty(pdo, DevicePropertyHardwareID, sizeof(hwBuf) - sizeof(WCHAR), hwBuf, &len))) {
        maxChars = len / sizeof(WCHAR);
        while (idx + 8 <= maxChars && hwBuf[idx] != L'\0') {
            if (!gotVen && idx + 8 <= maxChars && V100MatchPrefixNoCase(&hwBuf[idx], L"VEN_", 4)) {
                gotVen = V100ParseHex4(&hwBuf[idx + 4], venOut);
            }
            if (!gotDev && idx + 8 <= maxChars && V100MatchPrefixNoCase(&hwBuf[idx], L"DEV_", 4)) {
                gotDev = V100ParseHex4(&hwBuf[idx + 4], devOut);
            }
            if (gotVen && gotDev) {
                break;
            }
            idx++;
        }
    }

    (void)IoGetDeviceProperty(pdo, DevicePropertyBusNumber, sizeof(ULONG), busOut, &len);
    (void)IoGetDeviceProperty(pdo, DevicePropertyAddress, sizeof(ULONG), addrOut, &len);
    return (gotVen && gotDev);
}

static v100_bridge_role_t V100ClassifyChildRole(
    _In_ v100_bridge_role_t parentRole,
    _In_ USHORT ven,
    _In_ USHORT dev)
{
    if (parentRole == V100_ROLE_HOST_PARENT && ven == 0x1B21 && dev == 0x2461) {
        return V100_ROLE_ASMEDIA_UPSTREAM;
    }
    if (parentRole == V100_ROLE_ASMEDIA_UPSTREAM && ven == 0x1B21 && dev == 0x2461) {
        return V100_ROLE_ASMEDIA_DOWNSTREAM;
    }
    if (parentRole == V100_ROLE_ASMEDIA_DOWNSTREAM && ven == 0x10B5 && dev == 0x8749) {
        return V100_ROLE_PLX_UPSTREAM;
    }
    return V100_ROLE_PASSTHROUGH;
}

/* --- Sync IRP Helper (PASSIVE_LEVEL) --- */

static NTSTATUS V100SyncCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    if (Context != NULL) {
        KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS V100ForwardIrpSync(_In_ PDEVICE_OBJECT LowerDevice, _In_ PIRP Irp)
{
    KEVENT evt;
    NTSTATUS status;

    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, V100SyncCompletion, &evt, TRUE, TRUE, TRUE);
    status = IoCallDriver(LowerDevice, Irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        status = Irp->IoStatus.Status;
    } else {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
    }
    return status;
}

/* --- Tracked Child PDO Management & Early Bus Filter Attachment --- */

static PV100_TRACKED_CHILD_PDO V100FindTrackedChildLocked(_In_opt_ PDEVICE_OBJECT pdo, _In_opt_ PDEVICE_OBJECT filterDo)
{
    PLIST_ENTRY cur;
    for (cur = gV100.TrackedChildrenHead.Flink; cur != &gV100.TrackedChildrenHead; cur = cur->Flink) {
        PV100_TRACKED_CHILD_PDO entry = CONTAINING_RECORD(cur, V100_TRACKED_CHILD_PDO, Link);
        if ((pdo != NULL && entry->ChildPdo == pdo) ||
            (filterDo != NULL && entry->BusFilterDo == filterDo)) {
            return entry;
        }
    }
    return NULL;
}

static void V100UntrackChildByFilterDo(_In_ PDEVICE_OBJECT filterDo)
{
    PV100_TRACKED_CHILD_PDO removed = NULL;
    KIRQL oldIrql;

    KeAcquireSpinLock(&gV100.ChildListLock, &oldIrql);
    removed = V100FindTrackedChildLocked(NULL, filterDo);
    if (removed != NULL) {
        RemoveEntryList(&removed->Link);
    }
    KeReleaseSpinLock(&gV100.ChildListLock, oldIrql);

    if (removed != NULL) {
        ObDereferenceObject(removed->ChildPdo);
        ExFreePoolWithTag(removed, V100_POOL_TAG);
    }
}

static void V100AttachEarlyChildBusFilterOnce(
    _In_ PDEVICE_OBJECT childPdo,
    _In_ v100_bridge_role_t childRole,
    _In_ ULONG busNum,
    _In_ ULONG devFunc)
{
    PV100_TRACKED_CHILD_PDO existing;
    PV100_TRACKED_CHILD_PDO entry = NULL;
    PDEVICE_OBJECT filterDo = NULL;
    PDEVICE_OBJECT lowerDo = NULL;
    PV100_FILTER_EXT fext = NULL;
    KIRQL oldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&gV100.ChildListLock, &oldIrql);
    existing = V100FindTrackedChildLocked(childPdo, NULL);
    if (existing != NULL) {
        existing->SeenInLastBusRelations = TRUE;
        KeReleaseSpinLock(&gV100.ChildListLock, oldIrql);
        return;
    }
    KeReleaseSpinLock(&gV100.ChildListLock, oldIrql);

    entry = (PV100_TRACKED_CHILD_PDO)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(V100_TRACKED_CHILD_PDO),
        V100_POOL_TAG);
    if (entry == NULL) {
        V100LogSimple(NULL, V100PhaseError, IRP_MN_QUERY_DEVICE_RELATIONS, (UINT32)childRole, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    status = IoCreateDevice(
        gV100.DriverObject,
        sizeof(V100_FILTER_EXT),
        NULL,
        FILE_DEVICE_BUS_EXTENDER,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &filterDo);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(entry, V100_POOL_TAG);
        V100LogSimple(NULL, V100PhaseError, IRP_MN_QUERY_DEVICE_RELATIONS, (UINT32)childRole, status);
        return;
    }

    fext = (PV100_FILTER_EXT)filterDo->DeviceExtension;
    RtlZeroMemory(fext, sizeof(*fext));
    fext->Kind = V100DoKindEarlyChildBusFilter;
    fext->Role = childRole;
    fext->SelfDo = filterDo;
    fext->PhysicalDeviceObject = childPdo;
    fext->BusNumber = busNum;
    fext->DevFuncAddress = devFunc;
    IoInitializeRemoveLock(&fext->RemoveLock, V100_POOL_TAG, 0, 0);

    filterDo->Flags |= (childPdo->Flags & (DO_POWER_PAGABLE | DO_POWER_INRUSH));
    status = IoAttachDeviceToDeviceStackSafe(filterDo, childPdo, &lowerDo);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(filterDo);
        ExFreePoolWithTag(entry, V100_POOL_TAG);
        V100LogSimple(NULL, V100PhaseError, IRP_MN_QUERY_DEVICE_RELATIONS, (UINT32)childRole, status);
        return;
    }
    fext->LowerDevice = lowerDo;
    filterDo->Flags &= ~DO_DEVICE_INITIALIZING;

    ObReferenceObject(childPdo);
    entry->ChildPdo = childPdo;
    entry->BusFilterDo = filterDo;
    entry->Role = childRole;
    entry->SeenInLastBusRelations = TRUE;

    KeAcquireSpinLock(&gV100.ChildListLock, &oldIrql);
    existing = V100FindTrackedChildLocked(childPdo, NULL);
    if (existing == NULL) {
        InsertTailList(&gV100.TrackedChildrenHead, &entry->Link);
        entry = NULL;
    }
    KeReleaseSpinLock(&gV100.ChildListLock, oldIrql);

    if (entry != NULL) {
        /* Concurrent duplicate raced despite BusRelationsMutex: undo cleanly */
        IoDetachDevice(lowerDo);
        IoDeleteDevice(filterDo);
        ObDereferenceObject(childPdo);
        ExFreePoolWithTag(entry, V100_POOL_TAG);
        return;
    }

    V100MarkAttachedRole(childRole);
    V100LogSimple(fext, V100PhaseChildAttach, IRP_MN_QUERY_DEVICE_RELATIONS, (UINT32)childRole, STATUS_SUCCESS);
}

static void V100HandleBusRelations(_In_ PV100_FILTER_EXT ext, _In_ PDEVICE_RELATIONS rel)
{
    ULONG i;

    if (rel == NULL || rel->Count == 0 || rel->Count > 1024U) {
        return;
    }

    KeWaitForSingleObject(&gV100.BusRelationsMutex, Executive, KernelMode, FALSE, NULL);
    for (i = 0; i < rel->Count; ++i) {
        PDEVICE_OBJECT childPdo = rel->Objects[i];
        USHORT ven = 0, dev = 0;
        ULONG bus = 0xFFFFFFFFU, addr = 0xFFFFFFFFU;
        v100_bridge_role_t childRole;

        if (childPdo == NULL) {
            continue;
        }
        if (!V100ReadPdoIdentity(childPdo, &ven, &dev, &bus, &addr)) {
            continue;
        }

        childRole = V100ClassifyChildRole(ext->Role, ven, dev);
        if (childRole != V100_ROLE_PASSTHROUGH) {
            V100AttachEarlyChildBusFilterOnce(childPdo, childRole, bus, addr);
        }
    }
    KeReleaseMutex(&gV100.BusRelationsMutex, FALSE);
}

/* --- Resource Requirements & Allocation Inspection / Mutation --- */

static void V100UpdateRelevantSnapshotLocked(
    _In_ v100_bridge_role_t role,
    _In_ UINT32 irpMinor,
    _In_ UINT32 altCount,
    _In_ const V100_TRACE_RECORD *entries,
    _In_ UINT32 entryCount)
{
    KIRQL oldIrql;
    UINT32 copyCount = (entryCount > V100_MAX_SNAP_DESCS) ? V100_MAX_SNAP_DESCS : entryCount;

    KeAcquireSpinLock(&gV100.TelemetryLock, &oldIrql);
    gV100.Telemetry.RelevantReqSnapshot.Valid = TRUE;
    gV100.Telemetry.RelevantReqSnapshot.Role = (UINT32)role;
    gV100.Telemetry.RelevantReqSnapshot.IrpMinor = irpMinor;
    gV100.Telemetry.RelevantReqSnapshot.AltCount = altCount;
    gV100.Telemetry.RelevantReqSnapshot.EntryCount = copyCount;
    gV100.Telemetry.RelevantReqSnapshot.InterruptTime100ns = KeQueryInterruptTime();
    RtlZeroMemory(
        gV100.Telemetry.RelevantReqSnapshot.Entries,
        sizeof(gV100.Telemetry.RelevantReqSnapshot.Entries));
    if (copyCount > 0) {
        RtlCopyMemory(
            gV100.Telemetry.RelevantReqSnapshot.Entries,
            entries,
            copyCount * sizeof(V100_TRACE_RECORD));
    }
    KeReleaseSpinLock(&gV100.TelemetryLock, oldIrql);
}

static void V100RecordMutationSummary(
    _In_ BOOLEAN attempted,
    _In_ BOOLEAN applied,
    _In_ v100_bridge_role_t role,
    _In_ UINT32 irpMinor,
    _In_ v100_policy_decision_t decision,
    _In_ NTSTATUS encodeStatus,
    _In_ UINT32 altCount,
    _In_ UINT32 mutatedAltCount,
    _In_ UINT64 origLen,
    _In_ UINT64 origAlign,
    _In_ UINT64 newLen,
    _In_ UINT64 newAlign)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&gV100.TelemetryLock, &oldIrql);
    gV100.Telemetry.MutationSummary.Attempted = attempted;
    gV100.Telemetry.MutationSummary.Applied = applied;
    gV100.Telemetry.MutationSummary.Role = (UINT32)role;
    gV100.Telemetry.MutationSummary.IrpMinor = irpMinor;
    gV100.Telemetry.MutationSummary.Decision = (UINT32)decision;
    gV100.Telemetry.MutationSummary.EncodeStatus = encodeStatus;
    gV100.Telemetry.MutationSummary.AltCount = altCount;
    gV100.Telemetry.MutationSummary.MutatedAltCount = mutatedAltCount;
    gV100.Telemetry.MutationSummary.OrigLength = origLen;
    gV100.Telemetry.MutationSummary.OrigAlignment = origAlign;
    gV100.Telemetry.MutationSummary.NewLength = newLen;
    gV100.Telemetry.MutationSummary.NewAlignment = newAlign;
    gV100.Telemetry.MutationSummary.InterruptTime100ns = KeQueryInterruptTime();
    KeReleaseSpinLock(&gV100.TelemetryLock, oldIrql);
}

static PIO_RESOURCE_LIST V100NextAlt(_In_ PIO_RESOURCE_LIST alt)
{
    SIZE_T offset = FIELD_OFFSET(IO_RESOURCE_LIST, Descriptors) +
                    ((SIZE_T)alt->Count * sizeof(IO_RESOURCE_DESCRIPTOR));
    return (PIO_RESOURCE_LIST)((PUCHAR)alt + offset);
}

static void V100ProcessRequirementsList(
    _In_ PV100_FILTER_EXT ext,
    _In_ PIRP Irp,
    _In_ PIO_STACK_LOCATION irpSp,
    _In_ v100_irp_path_t irpPath)
{
    PIO_RESOURCE_REQUIREMENTS_LIST origList = NULL;
    PIO_RESOURCE_REQUIREMENTS_LIST newList = NULL;
    PIO_RESOURCE_LIST alt = NULL;
    V100_TRACE_RECORD snapBuf[V100_MAX_SNAP_DESCS];
    UINT32 snapCount = 0;
    UINT32 a;
    BOOLEAN allReadyToApply = FALSE;
    UINT32 appliedAlts = 0;
    UINT64 firstOrigLen = 0, firstOrigAlign = 0, firstNewLen = 0, firstNewAlign = 0;
    v100_policy_decision_t summaryDecision = V100_DECISION_OBSERVE_ONLY;
    NTSTATUS encodeStatus = STATUS_SUCCESS;
    v100_pad_spec_t activeSpec = gV100.PadSpec;

    if (ext->Role == V100_ROLE_UPSTREAM_TB3 && activeSpec.expected_orig_length != 0ULL) {
        activeSpec.expected_orig_length = 0x100b000000ULL;
        activeSpec.target_length = 0x200b000000ULL;
    }

    if (Irp->IoStatus.Information != 0) {
        origList = (PIO_RESOURCE_REQUIREMENTS_LIST)Irp->IoStatus.Information;
    } else if (irpSp->MinorFunction == IRP_MN_FILTER_RESOURCE_REQUIREMENTS) {
        origList = irpSp->Parameters.FilterResourceRequirements.IoResourceRequirementList;
    }

    if (origList == NULL ||
        origList->ListSize < sizeof(IO_RESOURCE_REQUIREMENTS_LIST) ||
        origList->AlternativeLists == 0 ||
        origList->AlternativeLists > V100_MAX_ALTERNATIVES_SCAN) {
        V100LogSimple(ext, V100PhaseIrpComplete, irpSp->MinorFunction, V100_DECISION_NO_MATCH_IN_ALTERNATIVE, Irp->IoStatus.Status);
        return;
    }

    RtlZeroMemory(snapBuf, sizeof(snapBuf));
    alt = &origList->List[0];

    /* Pass 1: Decode and log all alternatives & descriptors; evaluate policy */
    allReadyToApply = (gV100.Mode == V100_MODE_PAD_PREFETCH);

    for (a = 0; a < origList->AlternativeLists; ++a) {
        PUCHAR altEnd = (PUCHAR)V100NextAlt(alt);
        v100_norm_mem_req_t *normDescs = NULL;
        ULONG d;

        if (altEnd > ((PUCHAR)origList + origList->ListSize) || alt->Count > V100_MAX_DESCS_PER_ALT) {
            allReadyToApply = FALSE;
            summaryDecision = V100_DECISION_RANGE_INVALID_OR_OVERFLOW;
            V100LogSimple(ext, V100PhaseError, irpSp->MinorFunction, summaryDecision, STATUS_BUFFER_OVERFLOW);
            break;
        }

        if (alt->Count > 0) {
            normDescs = (v100_norm_mem_req_t *)ExAllocatePool2(
                POOL_FLAG_PAGED,
                (SIZE_T)alt->Count * sizeof(v100_norm_mem_req_t),
                V100_POOL_TAG);
            if (normDescs == NULL) {
                allReadyToApply = FALSE;
                V100LogSimple(ext, V100PhaseError, irpSp->MinorFunction, summaryDecision, STATUS_INSUFFICIENT_RESOURCES);
                break;
            }
        }

        for (d = 0; d < alt->Count; ++d) {
            IO_RESOURCE_DESCRIPTOR *raw = &alt->Descriptors[d];
            ULONGLONG align = 0, minA = 0, maxA = 0, len = 0;
            V100_TRACE_RECORD rec;

            normDescs[d].type = raw->Type;
            normDescs[d].flags = raw->Flags;
            normDescs[d].option = raw->Option;

            if (raw->Type == CmResourceTypeMemory || raw->Type == CmResourceTypeMemoryLarge) {
                len = RtlIoDecodeMemIoResource(raw, &align, &minA, &maxA);
                normDescs[d].length = len;
                normDescs[d].alignment = align;
                normDescs[d].min_address = minA;
                normDescs[d].max_address = maxA;
            }

            RtlZeroMemory(&rec, sizeof(rec));
            rec.DoKind = (UINT32)ext->Kind;
            rec.Role = (UINT32)ext->Role;
            rec.Phase = (UINT32)V100PhaseIrpComplete;
            rec.IrpMinor = irpSp->MinorFunction;
            rec.Status = Irp->IoStatus.Status;
            rec.BusNumber = ext->BusNumber;
            rec.DevFunc = ext->DevFuncAddress;
            rec.AltIndex = a;
            rec.DescIndex = d;
            rec.ResType = raw->Type;
            rec.ResOption = raw->Option;
            rec.ResFlags = raw->Flags;
            rec.MinAddress = minA;
            rec.MaxAddress = maxA;
            rec.Length = len;
            rec.Alignment = align;
            V100RecordEvent(&rec, FALSE);

            if ((raw->Type == CmResourceTypeMemory || raw->Type == CmResourceTypeMemoryLarge) &&
                snapCount < V100_MAX_SNAP_DESCS) {
                snapBuf[snapCount++] = rec;
            }
        }

        if (normDescs != NULL) {
            v100_alt_eval_result_t eval = v100_eval_alternative(
                gV100.Mode,
                ext->Role,
                irpPath,
                &activeSpec,
                normDescs,
                alt->Count);
            if (a == 0 &&
                ext->Role == V100_ROLE_UPSTREAM_TB3 &&
                eval.decision != V100_DECISION_APPLY_PAD &&
                gV100.PadSpec.expected_orig_length != 0ULL &&
                activeSpec.expected_orig_length != gV100.PadSpec.expected_orig_length) {
                v100_pad_spec_t fallbackSpec = gV100.PadSpec;
                v100_alt_eval_result_t eval2 = v100_eval_alternative(
                    gV100.Mode,
                    ext->Role,
                    irpPath,
                    &fallbackSpec,
                    normDescs,
                    alt->Count);
                if (eval2.decision == V100_DECISION_APPLY_PAD) {
                    activeSpec = fallbackSpec;
                    eval = eval2;
                }
            }
            if (a == 0) {
                summaryDecision = eval.decision;
            }
            if (eval.decision == V100_DECISION_APPLY_PAD) {
                if (firstOrigLen == 0) {
                    firstOrigLen = normDescs[eval.matched_index].length;
                    firstOrigAlign = normDescs[eval.matched_index].alignment;
                    firstNewLen = eval.new_length;
                    firstNewAlign = eval.new_alignment;
                }
            } else {
                allReadyToApply = FALSE;
                if (summaryDecision == V100_DECISION_APPLY_PAD) {
                    summaryDecision = eval.decision;
                }
            }
            ExFreePoolWithTag(normDescs, V100_POOL_TAG);
        } else {
            allReadyToApply = FALSE;
        }

        alt = (PIO_RESOURCE_LIST)altEnd;
    }

    if (ext->Role != V100_ROLE_PASSTHROUGH && snapCount > 0) {
        V100UpdateRelevantSnapshotLocked(ext->Role, irpSp->MinorFunction, origList->AlternativeLists, snapBuf, snapCount);
    }

    if (gV100.Mode != V100_MODE_PAD_PREFETCH || !allReadyToApply) {
        if (gV100.Mode == V100_MODE_PAD_PREFETCH &&
            (V100_ROLE_BIT(ext->Role) & gV100.PadSpec.allowed_role_mask) != 0 &&
            ((1U << (unsigned)irpPath) & gV100.PadSpec.allowed_irp_path_mask) != 0) {
            V100RecordMutationSummary(
                TRUE, FALSE, ext->Role, irpSp->MinorFunction, summaryDecision,
                STATUS_SUCCESS, origList->AlternativeLists, 0,
                firstOrigLen, firstOrigAlign, firstNewLen, firstNewAlign);
        }
        return;
    }

    /* Pass 2: Safe atomic copy & RtlIoEncodeMemIoResource update across ALL alternatives */
    newList = (PIO_RESOURCE_REQUIREMENTS_LIST)ExAllocatePool2(POOL_FLAG_PAGED, origList->ListSize, V100_POOL_TAG);
    if (newList == NULL) {
        V100RecordMutationSummary(
            TRUE, FALSE, ext->Role, irpSp->MinorFunction, summaryDecision,
            STATUS_INSUFFICIENT_RESOURCES, origList->AlternativeLists, 0,
            firstOrigLen, firstOrigAlign, firstNewLen, firstNewAlign);
        return;
    }
    RtlCopyMemory(newList, origList, origList->ListSize);

    alt = &newList->List[0];
    for (a = 0; a < newList->AlternativeLists; ++a) {
        v100_norm_mem_req_t *normDescs = (v100_norm_mem_req_t *)ExAllocatePool2(
            POOL_FLAG_PAGED,
            (SIZE_T)alt->Count * sizeof(v100_norm_mem_req_t),
            V100_POOL_TAG);
        v100_alt_eval_result_t eval;
        ULONG d;

        if (normDescs == NULL) {
            encodeStatus = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        for (d = 0; d < alt->Count; ++d) {
            IO_RESOURCE_DESCRIPTOR *raw = &alt->Descriptors[d];
            normDescs[d].type = raw->Type;
            normDescs[d].flags = raw->Flags;
            normDescs[d].option = raw->Option;
            if (raw->Type == CmResourceTypeMemory || raw->Type == CmResourceTypeMemoryLarge) {
                ULONGLONG align = 0, minA = 0, maxA = 0;
                normDescs[d].length = RtlIoDecodeMemIoResource(raw, &align, &minA, &maxA);
                normDescs[d].alignment = align;
                normDescs[d].min_address = minA;
                normDescs[d].max_address = maxA;
            }
        }
        eval = v100_eval_alternative(gV100.Mode, ext->Role, irpPath, &activeSpec, normDescs, alt->Count);
        ExFreePoolWithTag(normDescs, V100_POOL_TAG);

        if (eval.decision != V100_DECISION_APPLY_PAD || eval.matched_index < 0) {
            encodeStatus = STATUS_INVALID_PARAMETER;
            break;
        }

        {
            IO_RESOURCE_DESCRIPTOR *target = &alt->Descriptors[(ULONG)eval.matched_index];
            ULONGLONG origAlign = 0, minA = 0, maxA = 0;
            (void)RtlIoDecodeMemIoResource(target, &origAlign, &minA, &maxA);
            encodeStatus = RtlIoEncodeMemIoResource(
                target,
                target->Type,
                eval.new_length,
                eval.new_alignment,
                minA,
                maxA);
            if (!NT_SUCCESS(encodeStatus)) {
                break;
            }
            appliedAlts++;
        }
        alt = V100NextAlt(alt);
    }

    if (NT_SUCCESS(encodeStatus) && appliedAlts == newList->AlternativeLists) {
        Irp->IoStatus.Information = (ULONG_PTR)newList;
        if (irpSp->MinorFunction == IRP_MN_FILTER_RESOURCE_REQUIREMENTS) {
            irpSp->Parameters.FilterResourceRequirements.IoResourceRequirementList = newList;
        }
        ExFreePool(origList);
        V100RecordMutationSummary(
            TRUE, TRUE, ext->Role, irpSp->MinorFunction, V100_DECISION_APPLY_PAD,
            STATUS_SUCCESS, newList->AlternativeLists, appliedAlts,
            firstOrigLen, firstOrigAlign, firstNewLen, firstNewAlign);
        V100LogSimple(ext, V100PhaseMutate, irpSp->MinorFunction, V100_DECISION_APPLY_PAD, STATUS_SUCCESS);
    } else {
        ExFreePoolWithTag(newList, V100_POOL_TAG);
        V100RecordMutationSummary(
            TRUE, FALSE, ext->Role, irpSp->MinorFunction, summaryDecision,
            encodeStatus, origList->AlternativeLists, appliedAlts,
            firstOrigLen, firstOrigAlign, firstNewLen, firstNewAlign);
        V100LogSimple(ext, V100PhaseError, irpSp->MinorFunction, summaryDecision, encodeStatus);
    }
}

static NTSTATUS V100ReadConfigSafe(
    _In_ PDEVICE_OBJECT targetDo,
    _In_ ULONG offset,
    _Out_writes_bytes_(len) PVOID buf,
    _In_ ULONG len,
    _Out_ PULONG bytesReadOut)
{
    PIRP irp;
    PIO_STACK_LOCATION nextSp;
    KEVENT evt;
    NTSTATUS status;

    *bytesReadOut = 0;
    if (targetDo == NULL || buf == NULL || len == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }

    irp = IoAllocateIrp(targetDo->StackSize, FALSE);
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;

    nextSp = IoGetNextIrpStackLocation(irp);
    nextSp->MajorFunction = IRP_MJ_PNP;
    nextSp->MinorFunction = IRP_MN_READ_CONFIG;
    nextSp->Parameters.ReadWriteConfig.WhichSpace = PCI_WHICHSPACE_CONFIG;
    nextSp->Parameters.ReadWriteConfig.Buffer = buf;
    nextSp->Parameters.ReadWriteConfig.Offset = offset;
    nextSp->Parameters.ReadWriteConfig.Length = len;

    IoSetCompletionRoutine(irp, V100SyncCompletion, &evt, TRUE, TRUE, TRUE);
    status = IoCallDriver(targetDo, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
    }

    *bytesReadOut = (ULONG)irp->IoStatus.Information;
    IoFreeIrp(irp);
    return status;
}

static UINT16 V100ReadU16LE(_In_reads_bytes_(2) const UCHAR *p)
{
    return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 V100ReadU32LE(_In_reads_bytes_(4) const UCHAR *p)
{
    return ((UINT32)p[0]) | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static void V100DecodeHopSample(
    _In_ PV100_FILTER_EXT ext,
    _In_opt_ PDEVICE_OBJECT targetDo,
    _Out_ V100_HOP_SAMPLE *out)
{
    UCHAR cfg[256];
    ULONG bytesRead = 0;
    NTSTATUS st;

    RtlZeroMemory(out, sizeof(*out));
    out->InterruptTime100ns = KeQueryInterruptTime();
    out->Role = (UINT32)ext->Role;
    out->BusNumber = ext->BusNumber;
    out->DevFunc = ext->DevFuncAddress;

    if (targetDo == NULL) {
        out->ReadStatus = STATUS_NO_SUCH_DEVICE;
        out->EndInterruptTime100ns = KeQueryInterruptTime();
        return;
    }

    RtlZeroMemory(cfg, sizeof(cfg));
    st = V100ReadConfigSafe(targetDo, 0, cfg, sizeof(cfg), &bytesRead);
    out->EndInterruptTime100ns = KeQueryInterruptTime();
    out->ReadStatus = st;
    out->BytesRead = bytesRead;

    if (!NT_SUCCESS(st) || bytesRead < 64U) {
        return;
    }

    out->VendorId = V100ReadU16LE(&cfg[0x00]);
    out->DeviceId = V100ReadU16LE(&cfg[0x02]);
    out->Command = V100ReadU16LE(&cfg[0x04]);
    out->Status = V100ReadU16LE(&cfg[0x06]);
    out->HeaderType = cfg[0x0E];

    if (out->VendorId == 0xFFFFU) {
        return;
    }

    if ((out->HeaderType & 0x7FU) == 0x01U) {
        out->BusNumbers18 = V100ReadU32LE(&cfg[0x18]);
        out->MemBase = V100ReadU16LE(&cfg[0x20]);
        out->MemLimit = V100ReadU16LE(&cfg[0x22]);
        out->PrefBase = V100ReadU16LE(&cfg[0x24]);
        out->PrefLimit = V100ReadU16LE(&cfg[0x26]);
        out->PrefBaseUpper32 = V100ReadU32LE(&cfg[0x28]);
        out->PrefLimitUpper32 = V100ReadU32LE(&cfg[0x2C]);
    } else if ((out->HeaderType & 0x7FU) == 0x00U) {
        UINT32 b;
        for (b = 0; b < 6U; ++b) {
            out->Bars[b] = V100ReadU32LE(&cfg[0x10U + (b * 4U)]);
        }
    }

    if ((out->Status & 0x0010U) != 0) {
        UINT8 capOff = cfg[0x34] & 0xFCU;
        UINT32 hops = 0;
        while (capOff >= 0x40U && (ULONG)capOff + 2U <= bytesRead && hops < 48U) {
            UINT8 capId = cfg[capOff];
            UINT8 nextOff = cfg[capOff + 1U] & 0xFCU;
            if (capId == 0x01U && out->PmCapOff == 0 && (ULONG)capOff + 6U <= bytesRead) {
                out->PmCapOff = capOff;
                out->PmCsr = V100ReadU16LE(&cfg[capOff + 4U]);
            } else if (capId == 0x10U && out->PcieCapOff == 0 && (ULONG)capOff + 20U <= bytesRead) {
                UINT16 pcieCaps = V100ReadU16LE(&cfg[capOff + 2U]);
                out->PcieCapOff = capOff;
                out->PciePortType = (UINT8)((pcieCaps >> 4) & 0x0FU);
                out->PcieDevCtl = V100ReadU16LE(&cfg[capOff + 8U]);
                out->PcieDevSta = V100ReadU16LE(&cfg[capOff + 10U]);
                out->PcieLnkCap = V100ReadU32LE(&cfg[capOff + 12U]);
                out->PcieLnkCtl = V100ReadU16LE(&cfg[capOff + 16U]);
                out->PcieLnkSta = V100ReadU16LE(&cfg[capOff + 18U]);
            }
            if (nextOff == 0 || nextOff == capOff) {
                break;
            }
            capOff = nextOff;
            hops++;
        }
    }
}

static BOOLEAN V100IsSharedAncestorRole(_In_ v100_bridge_role_t role)
{
    return (role == V100_ROLE_HOST_PARENT ||
            role == V100_ROLE_ASMEDIA_UPSTREAM ||
            role == V100_ROLE_ASMEDIA_DOWNSTREAM ||
            role == V100_ROLE_PLX_UPSTREAM);
}

static void V100SetNhiChildPdo(_In_ PV100_FILTER_EXT ext, _In_opt_ PDEVICE_OBJECT newPdo)
{
    PDEVICE_OBJECT oldPdo = NULL;
    KIRQL oldIrql;

    if (newPdo != NULL) {
        ObReferenceObject(newPdo);
    }
    KeAcquireSpinLock(&gV100.ActiveDevicesLock, &oldIrql);
    oldPdo = ext->NhiChildPdo;
    ext->NhiChildPdo = newPdo;
    KeReleaseSpinLock(&gV100.ActiveDevicesLock, oldIrql);
    if (oldPdo != NULL) {
        ObDereferenceObject(oldPdo);
    }
}

static void V100ReleaseNhiChildPdo(_In_ PV100_FILTER_EXT ext)
{
    V100SetNhiChildPdo(ext, NULL);
}

static void V100SampleAllHops(_Out_ V100_HOP_SNAPSHOT *snap)
{
    PDEVICE_OBJECT heldDos[V100_MAX_HOP_SAMPLES];
    UINT32 heldCount = 0;
    KIRQL oldIrql;
    PLIST_ENTRY entry;
    UINT32 i;
    BOOLEAN lostSharedAncestor = FALSE;

    RtlZeroMemory(snap, sizeof(*snap));
    snap->StructVersion = 3U;
    snap->StructSize = sizeof(V100_HOP_SNAPSHOT);
    snap->SnapshotTime100ns = KeQueryInterruptTime();

    /* Only reference device objects under lock; never hold RemoveLock/IoRundown across multiple hops */
    KeAcquireSpinLock(&gV100.ActiveDevicesLock, &oldIrql);
    for (entry = gV100.ActiveDevicesHead.Flink;
         entry != &gV100.ActiveDevicesHead && heldCount < V100_MAX_HOP_SAMPLES;
         entry = entry->Flink) {
        PV100_FILTER_EXT ext = CONTAINING_RECORD(entry, V100_FILTER_EXT, ActiveLink);
        if (!ext->Removed && !ext->DetachedByFastIo &&
            InterlockedCompareExchange(&ext->SurpriseRemoved, 0, 0) == 0 &&
            ext->SelfDo != NULL) {
            ObReferenceObject(ext->SelfDo);
            heldDos[heldCount++] = ext->SelfDo;
        }
    }
    KeReleaseSpinLock(&gV100.ActiveDevicesLock, oldIrql);

    for (i = 0; i < heldCount; ++i) {
        PV100_FILTER_EXT ext = (PV100_FILTER_EXT)heldDos[i]->DeviceExtension;
        if (!lostSharedAncestor &&
            !ext->Removed &&
            !ext->DetachedByFastIo &&
            InterlockedCompareExchange(&ext->SurpriseRemoved, 0, 0) == 0 &&
            snap->Count < V100_MAX_HOP_SAMPLES) {
            if (ExAcquireRundownProtection(&ext->IoRundown)) {
                PDEVICE_OBJECT targetDo = (PDEVICE_OBJECT)InterlockedCompareExchangePointer(
                    (PVOID *)&ext->LowerDevice, NULL, NULL);
                V100_HOP_SAMPLE *out = &snap->Hops[snap->Count];
                V100DecodeHopSample(ext, targetDo, out);
                snap->Count++;

                if (ext->BusNumber == 6U && ext->DevFuncAddress == 0U &&
                    snap->Count < V100_MAX_HOP_SAMPLES) {
                    PDEVICE_OBJECT nhiPdo = NULL;
                    KeAcquireSpinLock(&gV100.ActiveDevicesLock, &oldIrql);
                    nhiPdo = ext->NhiChildPdo;
                    if (nhiPdo != NULL) {
                        ObReferenceObject(nhiPdo);
                    }
                    KeReleaseSpinLock(&gV100.ActiveDevicesLock, oldIrql);
                    if (nhiPdo != NULL) {
                        V100_FILTER_EXT tmpExt;
                        RtlZeroMemory(&tmpExt, sizeof(tmpExt));
                        tmpExt.Role = V100_ROLE_PASSTHROUGH;
                        tmpExt.BusNumber = 7U;
                        tmpExt.DevFuncAddress = 0U;
                        V100DecodeHopSample(&tmpExt, nhiPdo, &snap->Hops[snap->Count]);
                        snap->Count++;
                        ObDereferenceObject(nhiPdo);
                    }
                }

                ExReleaseRundownProtection(&ext->IoRundown);

                if (V100IsSharedAncestorRole(ext->Role) &&
                    (!NT_SUCCESS(out->ReadStatus) || out->BytesRead < 64U || out->VendorId == 0xFFFFU)) {
                    lostSharedAncestor = TRUE;
                }
            }
        }
        ObDereferenceObject(heldDos[i]);
    }
}

static void V100RemoveFromActiveList(_In_ PV100_FILTER_EXT ext)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&gV100.ActiveDevicesLock, &oldIrql);
    if (ext->InActiveList) {
        RemoveEntryList(&ext->ActiveLink);
        InitializeListHead(&ext->ActiveLink);
        ext->InActiveList = FALSE;
    }
    KeReleaseSpinLock(&gV100.ActiveDevicesLock, oldIrql);
}

static void V100LogCmResourceList(
    _In_ PV100_FILTER_EXT ext,
    _In_ V100_TRACE_PHASE phase,
    _In_opt_ PCM_RESOURCE_LIST list)
{
    ULONG i, d;
    if (list == NULL || list->Count == 0 || list->Count > 8) {
        return;
    }
    for (i = 0; i < list->Count; ++i) {
        CM_PARTIAL_RESOURCE_LIST *plist = &list->List[i].PartialResourceList;
        if (plist->Count > V100_MAX_DESCS_PER_ALT) {
            continue;
        }
        for (d = 0; d < plist->Count; ++d) {
            CM_PARTIAL_RESOURCE_DESCRIPTOR *desc = &plist->PartialDescriptors[d];
            if (desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeMemoryLarge) {
                V100_TRACE_RECORD rec;
                ULONGLONG start = 0;
                ULONGLONG len = RtlCmDecodeMemIoResource(desc, &start);
                RtlZeroMemory(&rec, sizeof(rec));
                rec.DoKind = (UINT32)ext->Kind;
                rec.Role = (UINT32)ext->Role;
                rec.Phase = (UINT32)phase;
                rec.IrpMinor = IRP_MN_START_DEVICE;
                rec.Status = STATUS_SUCCESS;
                rec.BusNumber = ext->BusNumber;
                rec.DevFunc = ext->DevFuncAddress;
                rec.AltIndex = i;
                rec.DescIndex = d;
                rec.ResType = desc->Type;
                rec.ResFlags = desc->Flags;
                rec.MinAddress = start;
                rec.MaxAddress = (len > 0) ? (start + len - 1ULL) : start;
                rec.Length = len;
                V100RecordEvent(&rec, FALSE);
            }
        }
    }
}

/* --- Device Control & Standard Dispatch --- */

static NTSTATUS V100DispatchCreateClose(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PV100_FILTER_EXT ext = (PV100_FILTER_EXT)DeviceObject->DeviceExtension;
    if (ext->Kind == V100DoKindControl) {
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }
    return V100DispatchPassThrough(DeviceObject, Irp);
}

static NTSTATUS V100DispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PV100_FILTER_EXT ext = (PV100_FILTER_EXT)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION irpSp;
    NTSTATUS status;

    if (ext->Kind != V100DoKindControl) {
        return V100DispatchPassThrough(DeviceObject, Irp);
    }

    irpSp = IoGetCurrentIrpStackLocation(Irp);
    if (irpSp->Parameters.DeviceIoControl.IoControlCode == IOCTL_V100_GET_TELEMETRY) {
        ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
        if (outLen < sizeof(V100_TELEMETRY_SNAPSHOT) || Irp->AssociatedIrp.SystemBuffer == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = 0;
        } else {
            KIRQL oldIrql;
            KeAcquireSpinLock(&gV100.TelemetryLock, &oldIrql);
            gV100.Telemetry.StructVersion = 1U;
            gV100.Telemetry.StructSize = sizeof(V100_TELEMETRY_SNAPSHOT);
            RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &gV100.Telemetry, sizeof(V100_TELEMETRY_SNAPSHOT));
            KeReleaseSpinLock(&gV100.TelemetryLock, oldIrql);
            status = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(V100_TELEMETRY_SNAPSHOT);
        }
    } else if (irpSp->Parameters.DeviceIoControl.IoControlCode == IOCTL_V100_SAMPLE_HOPS) {
        ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
        if (outLen < sizeof(V100_HOP_SNAPSHOT) || Irp->AssociatedIrp.SystemBuffer == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = 0;
        } else {
            V100SampleAllHops((V100_HOP_SNAPSHOT *)Irp->AssociatedIrp.SystemBuffer);
            status = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(V100_HOP_SNAPSHOT);
        }
    } else {
        status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
    }

    Irp->IoStatus.Status = status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS V100DispatchPassThrough(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PV100_FILTER_EXT ext = (PV100_FILTER_EXT)DeviceObject->DeviceExtension;
    if (ext->Kind == V100DoKindControl || ext->LowerDevice == NULL) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS V100DispatchPower(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    return V100DispatchPassThrough(DeviceObject, Irp);
}

static void V100LogEndpointDevCtl(_In_ PV100_FILTER_EXT ext, _In_ V100_TRACE_PHASE phase)
{
    UCHAR cfg[256];
    ULONG bytesRead = 0;
    NTSTATUS st;
    UINT16 ven = 0, dev = 0, cmd = 0, pciSta = 0, devCtl = 0, devSta = 0;
    UINT8 capOff = 0;
    V100_TRACE_RECORD rec;

    if (ext == NULL || ext->LowerDevice == NULL || ext->BusNumber < 13U) {
        return;
    }

    RtlZeroMemory(cfg, sizeof(cfg));
    st = V100ReadConfigSafe(ext->LowerDevice, 0, cfg, sizeof(cfg), &bytesRead);
    if (NT_SUCCESS(st) && bytesRead >= 64U) {
        ven = V100ReadU16LE(&cfg[0x00]);
        dev = V100ReadU16LE(&cfg[0x02]);
        cmd = V100ReadU16LE(&cfg[0x04]);
        pciSta = V100ReadU16LE(&cfg[0x06]);
        if (ven != 0xFFFFU && (pciSta & 0x0010U) != 0) {
            UINT8 off = cfg[0x34] & 0xFCU;
            UINT32 hops = 0;
            while (off >= 0x40U && (ULONG)off + 12U <= bytesRead && hops < 48U) {
                if (cfg[off] == 0x10U) {
                    capOff = off;
                    devCtl = V100ReadU16LE(&cfg[off + 8U]);
                    devSta = V100ReadU16LE(&cfg[off + 10U]);
                    break;
                }
                if (cfg[off + 1U] == 0 || (cfg[off + 1U] & 0xFCU) == off) {
                    break;
                }
                off = cfg[off + 1U] & 0xFCU;
                hops++;
            }
        }
    }

    RtlZeroMemory(&rec, sizeof(rec));
    rec.DoKind = (UINT32)ext->Kind;
    rec.Role = (UINT32)ext->Role;
    rec.Phase = (UINT32)phase;
    rec.IrpMinor = IRP_MN_START_DEVICE;
    rec.Status = st;
    rec.BusNumber = ext->BusNumber;
    rec.DevFunc = ext->DevFuncAddress;
    rec.ResFlags = devCtl;
    rec.MinAddress = ((UINT64)ven << 16) | (UINT64)dev;
    rec.MaxAddress = (UINT64)devSta;
    rec.Length = (UINT64)cmd;
    rec.Alignment = (UINT64)capOff;
    V100RecordEvent(&rec, FALSE);
}

static NTSTATUS V100DispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PV100_FILTER_EXT ext = (PV100_FILTER_EXT)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION irpSp;
    NTSTATUS status;

    if (ext->Kind == V100DoKindControl || ext->LowerDevice == NULL) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    status = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    irpSp = IoGetCurrentIrpStackLocation(Irp);
    switch (irpSp->MinorFunction) {
    case IRP_MN_QUERY_DEVICE_RELATIONS:
        (void)V100HandleBusRelations;
        if (irpSp->Parameters.QueryDeviceRelations.Type == BusRelations &&
            ext->BusNumber == 6U &&
            ext->DevFuncAddress == 0U) {
            status = V100ForwardIrpSync(ext->LowerDevice, Irp);
            if (NT_SUCCESS(status) && Irp->IoStatus.Information != 0) {
                PDEVICE_RELATIONS rel = (PDEVICE_RELATIONS)Irp->IoStatus.Information;
                PDEVICE_OBJECT foundNhi = NULL;
                ULONG r;
                for (r = 0; r < rel->Count && r < 64U; ++r) {
                    PDEVICE_OBJECT childPdo = rel->Objects[r];
                    USHORT ven = 0, dev = 0;
                    ULONG cbus = 0, caddr = 0;
                    if (childPdo != NULL &&
                        V100ReadPdoIdentity(childPdo, &ven, &dev, &cbus, &caddr) &&
                        ven == 0x8086U && dev == 0x15D2U) {
                        foundNhi = childPdo;
                        break;
                    }
                }
                V100SetNhiChildPdo(ext, foundNhi);
            }
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            return status;
        }
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDevice, Irp);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_QUERY_RESOURCE_REQUIREMENTS:
        status = V100ForwardIrpSync(ext->LowerDevice, Irp);
        if (NT_SUCCESS(status)) {
            V100ProcessRequirementsList(ext, Irp, irpSp, V100_IRP_PATH_QUERY_REQ_0B);
        }
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_FILTER_RESOURCE_REQUIREMENTS:
        status = V100ForwardIrpSync(ext->LowerDevice, Irp);
        if (NT_SUCCESS(status)) {
            V100ProcessRequirementsList(ext, Irp, irpSp, V100_IRP_PATH_FILTER_REQ_0D);
        }
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_START_DEVICE:
        V100LogCmResourceList(ext, V100PhaseStartRaw, irpSp->Parameters.StartDevice.AllocatedResources);
        V100LogCmResourceList(ext, V100PhaseStartTranslated, irpSp->Parameters.StartDevice.AllocatedResourcesTranslated);
        V100LogEndpointDevCtl(ext, V100PhaseIrpDown);
        status = V100ForwardIrpSync(ext->LowerDevice, Irp);
        if (NT_SUCCESS(status)) {
            V100LogEndpointDevCtl(ext, V100PhaseIrpComplete);
        }
        V100LogSimple(ext, V100PhaseIrpComplete, IRP_MN_START_DEVICE, (UINT32)ext->Role, status);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_SURPRISE_REMOVAL:
        InterlockedExchange(&ext->SurpriseRemoved, 1);
        V100RemoveFromActiveList(ext);
        V100LogSimple(ext, V100PhaseRemove, IRP_MN_SURPRISE_REMOVAL, (UINT32)ext->Role, STATUS_SUCCESS);
        ExWaitForRundownProtectionRelease(&ext->IoRundown);
        V100ReleaseNhiChildPdo(ext);
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDevice, Irp);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_REMOVE_DEVICE:
    {
        PDEVICE_OBJECT lowerToDetach;
        V100LogSimple(ext, V100PhaseRemove, IRP_MN_REMOVE_DEVICE, (UINT32)ext->Role, STATUS_SUCCESS);
        InterlockedExchange(&ext->SurpriseRemoved, 1);
        ext->Removed = TRUE;
        V100RemoveFromActiveList(ext);
        ExWaitForRundownProtectionRelease(&ext->IoRundown);
        V100ReleaseNhiChildPdo(ext);
        ObReferenceObject(DeviceObject);
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDevice, Irp);
        if (ext->Kind == V100DoKindEarlyChildBusFilter) {
            V100UntrackChildByFilterDo(DeviceObject);
        }
        IoReleaseRemoveLockAndWait(&ext->RemoveLock, Irp);
        lowerToDetach = (PDEVICE_OBJECT)InterlockedExchangePointer((PVOID *)&ext->LowerDevice, NULL);
        if (!ext->DetachedByFastIo && lowerToDetach != NULL) {
            IoDetachDevice(lowerToDetach);
        }
        if (InterlockedExchange(&ext->DeletedFlag, 1) == 0) {
            IoDeleteDevice(DeviceObject);
        }
        ObDereferenceObject(DeviceObject);
        return status;
    }

    default:
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDevice, Irp);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;
    }
}

static void V100FastIoDetachDevice(_In_ PDEVICE_OBJECT SourceDevice, _In_ PDEVICE_OBJECT TargetDevice)
{
    PV100_FILTER_EXT ext = (PV100_FILTER_EXT)SourceDevice->DeviceExtension;
    if (ext != NULL && ext->Kind != V100DoKindControl) {
        InterlockedExchange(&ext->SurpriseRemoved, 1);
        ext->DetachedByFastIo = TRUE;
        ext->Removed = TRUE;
        V100RemoveFromActiveList(ext);
        ExWaitForRundownProtectionRelease(&ext->IoRundown);
        V100ReleaseNhiChildPdo(ext);
        V100LogSimple(ext, V100PhaseFastIoDetach, 0, (UINT32)ext->Role, STATUS_SUCCESS);
        if (ext->Kind == V100DoKindEarlyChildBusFilter) {
            V100UntrackChildByFilterDo(SourceDevice);
        }
        (void)InterlockedExchangePointer((PVOID *)&ext->LowerDevice, NULL);
    }
    IoDetachDevice(TargetDevice);
    if (ext == NULL || InterlockedExchange(&ext->DeletedFlag, 1) == 0) {
        IoDeleteDevice(SourceDevice);
    }
}

/* --- AddDevice & Lifecycle --- */

static NTSTATUS V100AddDevice(_In_ PDRIVER_OBJECT DriverObject, _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    PDEVICE_OBJECT filterDo = NULL;
    PDEVICE_OBJECT lowerDo = NULL;
    PV100_FILTER_EXT ext = NULL;
    USHORT ven = 0, dev = 0;
    ULONG bus = 0xFFFFFFFFU, addr = 0xFFFFFFFFU;
    v100_bridge_role_t role = V100_ROLE_PASSTHROUGH;
    NTSTATUS status;
    KIRQL oldIrql;

    if (V100ReadPdoIdentity(PhysicalDeviceObject, &ven, &dev, &bus, &addr)) {
        if (ven == 0x8086 && dev == 0x15D3 && (addr == 0x00010000U || addr == 0x00040000U)) {
            role = V100_ROLE_HOST_PARENT;
        } else if (ven == 0x8086 && dev == 0xA114 && addr == 0x001C0004U) {
            role = V100_ROLE_UPSTREAM_TB3;
        } else if (ven == 0x8086 && dev == 0x1578 && addr == 0x00000000U) {
            role = V100_ROLE_UPSTREAM_TB3;
        } else if (ven == 0x1B21 && dev == 0x2461 && addr == 0x00000000U) {
            /* Classify ASMedia switch port via read-only PCIe Capability Port Type (0x5=Up, 0x6=Down) */
            UCHAR cfg[256];
            ULONG bytesRead = 0;
            RtlZeroMemory(cfg, sizeof(cfg));
            if (NT_SUCCESS(V100ReadConfigSafe(PhysicalDeviceObject, 0, cfg, sizeof(cfg), &bytesRead)) &&
                bytesRead >= 64U &&
                V100ReadU16LE(&cfg[0x00]) == 0x1B21U &&
                (V100ReadU16LE(&cfg[0x06]) & 0x0010U) != 0) {
                UINT8 capOff = cfg[0x34] & 0xFCU;
                UINT32 hops = 0;
                while (capOff >= 0x40U && (ULONG)capOff + 4U <= bytesRead && hops < 48U) {
                    if (cfg[capOff] == 0x10U) {
                        UINT8 portType = (UINT8)((V100ReadU16LE(&cfg[capOff + 2U]) >> 4) & 0x0FU);
                        if (portType == 0x05U) {
                            role = V100_ROLE_ASMEDIA_UPSTREAM;
                        } else if (portType == 0x06U) {
                            role = V100_ROLE_ASMEDIA_DOWNSTREAM;
                        }
                        break;
                    }
                    if (cfg[capOff + 1U] == 0 || (cfg[capOff + 1U] & 0xFCU) == capOff) {
                        break;
                    }
                    capOff = cfg[capOff + 1U] & 0xFCU;
                    hops++;
                }
            }
        } else if (ven == 0x10B5 && dev == 0x8749 && addr == 0x00000000U) {
            role = V100_ROLE_PLX_UPSTREAM;
        }
    }

    status = IoCreateDevice(
        DriverObject,
        sizeof(V100_FILTER_EXT),
        NULL,
        FILE_DEVICE_BUS_EXTENDER,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &filterDo);
    if (!NT_SUCCESS(status)) {
        V100LogSimple(NULL, V100PhaseError, 0, (UINT32)role, status);
        return status;
    }

    ext = (PV100_FILTER_EXT)filterDo->DeviceExtension;
    RtlZeroMemory(ext, sizeof(*ext));
    InitializeListHead(&ext->ActiveLink);
    ext->Kind = V100DoKindRegisteredBridgeUpper;
    ext->Role = role;
    ext->SelfDo = filterDo;
    ext->PhysicalDeviceObject = PhysicalDeviceObject;
    ext->BusNumber = bus;
    ext->DevFuncAddress = addr;
    IoInitializeRemoveLock(&ext->RemoveLock, V100_POOL_TAG, 0, 0);
    ExInitializeRundownProtection(&ext->IoRundown);

    filterDo->Flags |= (PhysicalDeviceObject->Flags & (DO_POWER_PAGABLE | DO_POWER_INRUSH));
    status = IoAttachDeviceToDeviceStackSafe(filterDo, PhysicalDeviceObject, &lowerDo);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(filterDo);
        V100LogSimple(NULL, V100PhaseError, 0, (UINT32)role, status);
        return status;
    }
    ext->LowerDevice = lowerDo;
    filterDo->Flags &= ~DO_DEVICE_INITIALIZING;

    KeAcquireSpinLock(&gV100.ActiveDevicesLock, &oldIrql);
    InsertTailList(&gV100.ActiveDevicesHead, &ext->ActiveLink);
    ext->InActiveList = TRUE;
    KeReleaseSpinLock(&gV100.ActiveDevicesLock, oldIrql);

    V100MarkAttachedRole(role);
    V100LogSimple(ext, V100PhaseAddDevice, 0, (UINT32)role, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static void V100DriverUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    PLIST_ENTRY cur;
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(DriverObject);

    KeAcquireSpinLock(&gV100.ChildListLock, &oldIrql);
    while (!IsListEmpty(&gV100.TrackedChildrenHead)) {
        cur = RemoveHeadList(&gV100.TrackedChildrenHead);
        KeReleaseSpinLock(&gV100.ChildListLock, oldIrql);
        {
            PV100_TRACKED_CHILD_PDO entry = CONTAINING_RECORD(cur, V100_TRACKED_CHILD_PDO, Link);
            ObDereferenceObject(entry->ChildPdo);
            ExFreePoolWithTag(entry, V100_POOL_TAG);
        }
        KeAcquireSpinLock(&gV100.ChildListLock, &oldIrql);
    }
    KeReleaseSpinLock(&gV100.ChildListLock, oldIrql);

    if (gV100.SymlinkCreated) {
        UNICODE_STRING symLink;
        RtlInitUnicodeString(&symLink, V100_CTRL_SYMLINK_NAME);
        IoDeleteSymbolicLink(&symLink);
        gV100.SymlinkCreated = FALSE;
    }
    if (gV100.ControlDo != NULL) {
        IoDeleteDevice(gV100.ControlDo);
        gV100.ControlDo = NULL;
    }
    if (gV100.EtwRegistered) {
        TraceLoggingUnregister(gV100EtwProvider);
        gV100.EtwRegistered = FALSE;
    }
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING devName, symLink, sddl;
    PDEVICE_OBJECT ctrlDo = NULL;
    PV100_FILTER_EXT cext = NULL;
    NTSTATUS status;
    ULONG i;

    RtlZeroMemory(&gV100, sizeof(gV100));
    gV100.DriverObject = DriverObject;
    KeInitializeSpinLock(&gV100.ChildListLock);
    KeInitializeMutex(&gV100.BusRelationsMutex, 0);
    InitializeListHead(&gV100.TrackedChildrenHead);
    KeInitializeSpinLock(&gV100.ActiveDevicesLock);
    InitializeListHead(&gV100.ActiveDevicesHead);
    KeInitializeSpinLock(&gV100.TelemetryLock);
    gV100.Telemetry.StructVersion = 1U;
    gV100.Telemetry.StructSize = sizeof(V100_TELEMETRY_SNAPSHOT);

    if (NT_SUCCESS(TraceLoggingRegister(gV100EtwProvider))) {
        gV100.EtwRegistered = TRUE;
    }

    V100LoadParameters(RegistryPath);
    gV100.Telemetry.SelfCheckStatus = V100RunNativeResourceSelfCheck();
    gV100.Telemetry.SelfCheckPassed = NT_SUCCESS(gV100.Telemetry.SelfCheckStatus);

    RtlInitUnicodeString(&devName, V100_CTRL_DEVICE_NAME);
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    status = IoCreateDeviceSecure(
        DriverObject,
        sizeof(V100_FILTER_EXT),
        &devName,
        FILE_DEVICE_V100_DIAG,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &sddl,
        &V100_CTRL_DEVCLASS_GUID,
        &ctrlDo);
    if (NT_SUCCESS(status)) {
        cext = (PV100_FILTER_EXT)ctrlDo->DeviceExtension;
        RtlZeroMemory(cext, sizeof(*cext));
        cext->Kind = V100DoKindControl;
        cext->SelfDo = ctrlDo;
        gV100.ControlDo = ctrlDo;
        ctrlDo->Flags &= ~DO_DEVICE_INITIALIZING;

        RtlInitUnicodeString(&symLink, V100_CTRL_SYMLINK_NAME);
        if (NT_SUCCESS(IoCreateSymbolicLink(&symLink, &devName))) {
            gV100.SymlinkCreated = TRUE;
        }
    }

    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) {
        DriverObject->MajorFunction[i] = V100DispatchPassThrough;
    }
    DriverObject->MajorFunction[IRP_MJ_CREATE] = V100DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = V100DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = V100DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = V100DispatchDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_POWER] = V100DispatchPower;
    DriverObject->MajorFunction[IRP_MJ_PNP] = V100DispatchPnp;

    DriverObject->DriverExtension->AddDevice = V100AddDevice;
    DriverObject->DriverUnload = V100DriverUnload;
    DriverObject->FastIoDispatch = &gV100FastIoDispatch;

    V100LogSimple(NULL, V100PhaseDriverEntry, 0, (UINT32)gV100.Telemetry.SelfCheckPassed, gV100.Telemetry.SelfCheckStatus);
    return STATUS_SUCCESS;
}

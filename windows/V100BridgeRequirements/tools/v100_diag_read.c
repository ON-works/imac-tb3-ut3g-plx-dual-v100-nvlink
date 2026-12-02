#define V100_USERMODE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../V100BridgeRequirements.h"

static const char *role_str(UINT32 r)
{
    switch (r) {
    case V100_ROLE_PASSTHROUGH:        return "PASSTHROUGH";
    case V100_ROLE_HOST_PARENT:        return "HOST_PARENT(06:01.0)";
    case V100_ROLE_ASMEDIA_UPSTREAM:   return "ASMEDIA_UPSTREAM";
    case V100_ROLE_ASMEDIA_DOWNSTREAM: return "ASMEDIA_DOWNSTREAM";
    case V100_ROLE_PLX_UPSTREAM:       return "PLX_UPSTREAM";
    case V100_ROLE_UPSTREAM_TB3:       return "UPSTREAM_TB3(00:1c.4/05:00.0)";
    default:                           return "UNKNOWN_ROLE";
    }
}

static const char *phase_str(UINT32 p)
{
    switch (p) {
    case V100PhaseDriverEntry:     return "DriverEntry";
    case V100PhaseAddDevice:       return "AddDevice";
    case V100PhaseChildAttach:     return "ChildAttach";
    case V100PhaseIrpDown:         return "IrpDown";
    case V100PhaseIrpComplete:     return "IrpComplete";
    case V100PhaseMutate:          return "Mutate";
    case V100PhaseStartRaw:        return "StartRaw";
    case V100PhaseStartTranslated: return "StartTranslated";
    case V100PhaseRemove:          return "Remove";
    case V100PhaseFastIoDetach:    return "FastIoDetach";
    case V100PhaseError:           return "Error";
    default:                       return "PhaseUnknown";
    }
}

static void print_record_json(const V100_TRACE_RECORD *r)
{
    printf(
        "{\"seq\":%llu,\"t100ns\":%llu,\"do_kind\":%u,\"role\":\"%s\",\"mode\":%u,"
        "\"phase\":\"%s\",\"irp_minor\":\"0x%02X\",\"decision\":\"%s\",\"status\":\"0x%08X\","
        "\"bus\":%u,\"dev_func\":\"0x%08X\",\"alt\":%u,\"desc\":%u,"
        "\"res_type\":%u,\"res_opt\":%u,\"res_flags\":\"0x%04X\","
        "\"min\":\"0x%llx\",\"max\":\"0x%llx\",\"length\":\"0x%llx\",\"align\":\"0x%llx\"}",
        (unsigned long long)r->SequenceId,
        (unsigned long long)r->InterruptTime100ns,
        r->DoKind,
        role_str(r->Role),
        r->Mode,
        phase_str(r->Phase),
        r->IrpMinor,
        v100_decision_str((v100_policy_decision_t)r->Decision),
        (unsigned int)r->Status,
        r->BusNumber,
        r->DevFunc,
        r->AltIndex,
        r->DescIndex,
        r->ResType,
        r->ResOption,
        r->ResFlags,
        (unsigned long long)r->MinAddress,
        (unsigned long long)r->MaxAddress,
        (unsigned long long)r->Length,
        (unsigned long long)r->Alignment);
}

int main(int argc, char **argv)
{
    BOOL json_mode = FALSE;
    BOOL hops_mode = FALSE;
    HANDLE hDev = INVALID_HANDLE_VALUE;
    V100_TELEMETRY_SNAPSHOT snap;
    DWORD bytesRet = 0;
    UINT32 startIdx = 0;
    UINT32 i;

    for (i = 1; i < (UINT32)argc; ++i) {
        if (strcmp(argv[i], "--json") == 0) {
            json_mode = TRUE;
        } else if (strcmp(argv[i], "--hops") == 0) {
            hops_mode = TRUE;
        }
    }

    hDev = CreateFileW(
        V100_CTRL_WIN32_PATH,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (hDev == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (json_mode) {
            printf("{\"driver_reachable\":false,\"win32_error\":%lu,\"classification\":\"DriverNotLoadedOrControlDeviceMissing\"}\n",
                   (unsigned long)err);
        } else {
            fprintf(stderr, "ERROR: Failed to open \\\\.\\V100BridgeReqDiag (win32_error=%lu)\n", (unsigned long)err);
        }
        return 2;
    }

    if (hops_mode) {
        V100_HOP_SNAPSHOT hsnap;
        ZeroMemory(&hsnap, sizeof(hsnap));
        if (!DeviceIoControl(hDev, IOCTL_V100_SAMPLE_HOPS, NULL, 0, &hsnap, sizeof(hsnap), &bytesRet, NULL)) {
            DWORD err = GetLastError();
            CloseHandle(hDev);
            fprintf(stderr, "ERROR: IOCTL_V100_SAMPLE_HOPS failed (win32_error=%lu)\n", (unsigned long)err);
            return 3;
        }
        CloseHandle(hDev);
        if (json_mode) {
            printf("{\"t100ns\":%llu,\"count\":%u,\"hops\":[",
                   (unsigned long long)hsnap.SnapshotTime100ns, (unsigned)hsnap.Count);
            for (i = 0; i < hsnap.Count; ++i) {
                const V100_HOP_SAMPLE *h = &hsnap.Hops[i];
                if (i > 0) printf(",");
                printf("{\"t100ns\":%llu,\"end_t100ns\":%llu,\"role\":\"%s\",\"bus\":%u,\"dev_func\":\"0x%08X\",\"status\":\"0x%08X\",\"bytes\":%u,"
                       "\"ven\":\"0x%04X\",\"dev\":\"0x%04X\",\"cmd\":\"0x%04X\",\"pci_sta\":\"0x%04X\",\"hdr\":\"0x%02X\","
                       "\"pm_off\":\"0x%02X\",\"pm_csr\":\"0x%04X\",\"pcie_off\":\"0x%02X\",\"port_type\":%u,"
                       "\"dev_ctl\":\"0x%04X\",\"dev_sta\":\"0x%04X\",\"lnk_cap\":\"0x%08X\",\"lnk_ctl\":\"0x%04X\",\"lnk_sta\":\"0x%04X\","
                       "\"mem_base\":\"0x%04X\",\"mem_lim\":\"0x%04X\",\"pref_base\":\"0x%04X\",\"pref_lim\":\"0x%04X\","
                       "\"pref_base_hi\":\"0x%08X\",\"pref_lim_hi\":\"0x%08X\","
                       "\"bus_18\":\"0x%08X\",\"pri_bus\":%u,\"sec_bus\":%u,\"sub_bus\":%u,"
                       "\"bars\":[\"0x%08X\",\"0x%08X\",\"0x%08X\",\"0x%08X\",\"0x%08X\",\"0x%08X\"]}",
                       (unsigned long long)h->InterruptTime100ns, (unsigned long long)h->EndInterruptTime100ns,
                       role_str(h->Role), (unsigned)h->BusNumber,
                       (unsigned)h->DevFunc, (unsigned)h->ReadStatus, (unsigned)h->BytesRead,
                       (unsigned)h->VendorId, (unsigned)h->DeviceId, (unsigned)h->Command, (unsigned)h->Status,
                       (unsigned)h->HeaderType, (unsigned)h->PmCapOff, (unsigned)h->PmCsr,
                       (unsigned)h->PcieCapOff, (unsigned)h->PciePortType,
                       (unsigned)h->PcieDevCtl, (unsigned)h->PcieDevSta, (unsigned)h->PcieLnkCap,
                       (unsigned)h->PcieLnkCtl, (unsigned)h->PcieLnkSta,
                       (unsigned)h->MemBase, (unsigned)h->MemLimit, (unsigned)h->PrefBase, (unsigned)h->PrefLimit,
                       (unsigned)h->PrefBaseUpper32, (unsigned)h->PrefLimitUpper32,
                       (unsigned)h->BusNumbers18,
                       (unsigned)(h->BusNumbers18 & 0xFFU),
                       (unsigned)((h->BusNumbers18 >> 8) & 0xFFU),
                       (unsigned)((h->BusNumbers18 >> 16) & 0xFFU),
                       (unsigned)h->Bars[0], (unsigned)h->Bars[1], (unsigned)h->Bars[2],
                       (unsigned)h->Bars[3], (unsigned)h->Bars[4], (unsigned)h->Bars[5]);
            }
            printf("]}\n");
        } else {
            printf("V100 Hop Snapshot (t100ns=%llu, count=%u):\n",
                   (unsigned long long)hsnap.SnapshotTime100ns, (unsigned)hsnap.Count);
            for (i = 0; i < hsnap.Count; ++i) {
                const V100_HOP_SAMPLE *h = &hsnap.Hops[i];
                printf("  [%02u] %-28s bdf=%02u:%02u.%u st=0x%08X bytes=%3u id=%04X:%04X cmd=0x%04X dstate=D%u pt=%u devctl=0x%04X lnksta=0x%04X (gen%u x%u dllla=%u)",
                       (unsigned)i, role_str(h->Role), (unsigned)h->BusNumber,
                       (unsigned)((h->DevFunc >> 16) & 0xFFFFU), (unsigned)(h->DevFunc & 0xFFFFU),
                       (unsigned)h->ReadStatus, (unsigned)h->BytesRead,
                       (unsigned)h->VendorId, (unsigned)h->DeviceId, (unsigned)h->Command,
                       (unsigned)(h->PmCapOff ? (h->PmCsr & 3U) : 9U),
                       (unsigned)h->PciePortType, (unsigned)h->PcieDevCtl, (unsigned)h->PcieLnkSta,
                       (unsigned)(h->PcieLnkSta & 0xFU), (unsigned)((h->PcieLnkSta >> 4) & 0x3FU),
                       (unsigned)((h->PcieLnkSta >> 13) & 1U));
                if ((h->HeaderType & 0x7FU) == 0x01U) {
                    printf(" bus=%u->%u..%u",
                           (unsigned)(h->BusNumbers18 & 0xFFU),
                           (unsigned)((h->BusNumbers18 >> 8) & 0xFFU),
                           (unsigned)((h->BusNumbers18 >> 16) & 0xFFU));
                } else if ((h->HeaderType & 0x7FU) == 0x00U) {
                    printf(" bars=[%08X,%08X,%08X,%08X,%08X,%08X]",
                           (unsigned)h->Bars[0], (unsigned)h->Bars[1], (unsigned)h->Bars[2],
                           (unsigned)h->Bars[3], (unsigned)h->Bars[4], (unsigned)h->Bars[5]);
                }
                printf("\n");
            }
        }
        return 0;
    }

    ZeroMemory(&snap, sizeof(snap));
    if (!DeviceIoControl(
            hDev,
            IOCTL_V100_GET_TELEMETRY,
            NULL,
            0,
            &snap,
            sizeof(snap),
            &bytesRet,
            NULL)) {
        DWORD err = GetLastError();
        CloseHandle(hDev);
        if (json_mode) {
            printf("{\"driver_reachable\":true,\"ioctl_ok\":false,\"win32_error\":%lu}\n", (unsigned long)err);
        } else {
            fprintf(stderr, "ERROR: IOCTL_V100_GET_TELEMETRY failed (win32_error=%lu)\n", (unsigned long)err);
        }
        return 3;
    }
    CloseHandle(hDev);

    {
        UINT32 hostBit = V100_ROLE_BIT(V100_ROLE_HOST_PARENT);
        UINT32 plxBit  = V100_ROLE_BIT(V100_ROLE_PLX_UPSTREAM);
        const char *diagClass = "Ready";
        if ((snap.AttachedRoleMask & hostBit) == 0) {
            diagClass = "FilterAbsentFromHostParentStack";
        } else if ((snap.AttachedRoleMask & plxBit) == 0) {
            diagClass = "FilterAbsentFromTargetSwitchStack";
        } else if (!snap.RelevantReqSnapshot.Valid) {
            diagClass = "NoRelevantDescriptor";
        }

        if (json_mode) {
            printf("{\n");
            printf("  \"driver_reachable\": true,\n");
            printf("  \"struct_version\": %u,\n", snap.StructVersion);
            printf("  \"experiment_id\": \"%s\",\n", snap.ExperimentId);
            printf("  \"active_mode\": %u,\n", snap.ActiveMode);
            printf("  \"target_role_mask\": \"0x%08x\",\n", snap.TargetRoleMask);
            printf("  \"allow_irp_path_mask\": \"0x%08x\",\n", snap.AllowIrpPathMask);
            printf("  \"attached_role_mask\": \"0x%08x\",\n", snap.AttachedRoleMask);
            printf("  \"classification\": \"%s\",\n", diagClass);
            printf("  \"self_check_passed\": %s,\n", snap.SelfCheckPassed ? "true" : "false");
            printf("  \"self_check_status\": \"0x%08X\",\n", (unsigned int)snap.SelfCheckStatus);
            printf("  \"total_events\": %llu,\n", (unsigned long long)snap.TotalEvents);
            printf("  \"dropped_events\": %llu,\n", (unsigned long long)snap.DroppedEvents);
            printf("  \"ring_count\": %u,\n", snap.RingCount);
            printf("  \"first_error_valid\": %s,\n", snap.FirstErrorValid ? "true" : "false");
            if (snap.FirstErrorValid) {
                printf("  \"first_error\": ");
                print_record_json(&snap.FirstError);
                printf(",\n");
            }
            printf("  \"mutation_summary\": {\"attempted\":%s,\"applied\":%s,\"role\":\"%s\",\"irp_minor\":\"0x%02X\","
                   "\"decision\":\"%s\",\"encode_status\":\"0x%08X\",\"alt_count\":%u,\"mutated_alt_count\":%u,"
                   "\"orig_len\":\"0x%llx\",\"orig_align\":\"0x%llx\",\"new_len\":\"0x%llx\",\"new_align\":\"0x%llx\"},\n",
                   snap.MutationSummary.Attempted ? "true" : "false",
                   snap.MutationSummary.Applied ? "true" : "false",
                   role_str(snap.MutationSummary.Role),
                   snap.MutationSummary.IrpMinor,
                   v100_decision_str((v100_policy_decision_t)snap.MutationSummary.Decision),
                   (unsigned int)snap.MutationSummary.EncodeStatus,
                   snap.MutationSummary.AltCount,
                   snap.MutationSummary.MutatedAltCount,
                   (unsigned long long)snap.MutationSummary.OrigLength,
                   (unsigned long long)snap.MutationSummary.OrigAlignment,
                   (unsigned long long)snap.MutationSummary.NewLength,
                   (unsigned long long)snap.MutationSummary.NewAlignment);

            printf("  \"relevant_snapshot\": {\"valid\":%s,\"role\":\"%s\",\"irp_minor\":\"0x%02X\",\"alt_count\":%u,\"entries\":[\n",
                   snap.RelevantReqSnapshot.Valid ? "true" : "false",
                   role_str(snap.RelevantReqSnapshot.Role),
                   snap.RelevantReqSnapshot.IrpMinor,
                   snap.RelevantReqSnapshot.AltCount);
            for (i = 0; i < snap.RelevantReqSnapshot.EntryCount; ++i) {
                printf("    ");
                print_record_json(&snap.RelevantReqSnapshot.Entries[i]);
                printf("%s\n", (i + 1 < snap.RelevantReqSnapshot.EntryCount) ? "," : "");
            }
            printf("  ]},\n");

            printf("  \"ring\": [\n");
            startIdx = (snap.TotalEvents > V100_RING_CAPACITY) ? (UINT32)(snap.TotalEvents % V100_RING_CAPACITY) : 0;
            for (i = 0; i < snap.RingCount; ++i) {
                UINT32 idx = (startIdx + i) % V100_RING_CAPACITY;
                printf("    ");
                print_record_json(&snap.Ring[idx]);
                printf("%s\n", (i + 1 < snap.RingCount) ? "," : "");
            }
            printf("  ]\n");
            printf("}\n");
        } else {
            printf("V100BridgeRequirements Telemetry (ExperimentId=%s)\n", snap.ExperimentId);
            printf("  Classification    : %s\n", diagClass);
            printf("  ActiveMode        : %u  TargetRoleMask=0x%08x  AllowIrpPathMask=0x%08x\n",
                   snap.ActiveMode, snap.TargetRoleMask, snap.AllowIrpPathMask);
            printf("  AttachedRoleMask  : 0x%08x  SelfCheck=%s (0x%08X)\n",
                   snap.AttachedRoleMask, snap.SelfCheckPassed ? "PASS" : "FAIL", (unsigned int)snap.SelfCheckStatus);
            printf("  Events / Dropped  : %llu / %llu  (RingCount=%u)\n",
                   (unsigned long long)snap.TotalEvents, (unsigned long long)snap.DroppedEvents, snap.RingCount);
            printf("  MutationSummary   : attempted=%d applied=%d role=%s irp=0x%02X decision=%s orig=0x%llx -> new=0x%llx\n",
                   snap.MutationSummary.Attempted, snap.MutationSummary.Applied,
                   role_str(snap.MutationSummary.Role), snap.MutationSummary.IrpMinor,
                   v100_decision_str((v100_policy_decision_t)snap.MutationSummary.Decision),
                   (unsigned long long)snap.MutationSummary.OrigLength,
                   (unsigned long long)snap.MutationSummary.NewLength);
            if (snap.RelevantReqSnapshot.Valid) {
                printf("  Latest Snapshot   : %s irp=0x%02X alts=%u entries=%u\n",
                       role_str(snap.RelevantReqSnapshot.Role),
                       snap.RelevantReqSnapshot.IrpMinor,
                       snap.RelevantReqSnapshot.AltCount,
                       snap.RelevantReqSnapshot.EntryCount);
            }
        }
    }

    return 0;
}

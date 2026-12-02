# Track D Runbook — `V100BridgeRequirements` (Option A Native Windows PCI Filter)

> **Firmware Profile Baseline (D1 & D2 Initial):** **Option A** — boot Windows via the normal internal Boot Camp / OpenCore `Boot0080` route. **Do NOT use USB OpenCore allocator (`V100OcBoot`) or `V100PRSV` ACPI SSDT** in D1 or initial D2. Do NOT alter UEFI `BootOrder`.

---

## Pre-Conditions (Keep Locked Through D2)
- `nvlddmkm` `Start = 4` (`Disabled`)
- `PlxSvc` `Start = 4` (`Disabled`)
- `amdkmpfd` untouched (`Start = 0`, `ACPI\PNP0A08\0` `LowerFilters`)
- `HiberbootEnabled = 0`

---

## Stage D0 — Toolchain Discovery & WDK Compile/Sign Gate (Current Step)
**Authorized now — zero system mutation:**
1. Run `scripts\discover_toolchain.ps1` (read-only).
   - If WDK/VS Build Tools are missing, STOP and submit an exact installation proposal before installing anything.
2. If ready, run `scripts\build_and_sign.ps1` (`x64|Release`).
   - Produces `build\package\x64\Release\{V100BridgeRequirements.sys, V100BridgeRequirements.inf, V100BridgeRequirements.cat, v100_diag_read.exe}` + local PFX/CER under `build\cert\`.
   - Does **NOT** install certificates into `LocalMachine\Root`, enable `testsigning`, modify `bcdedit`, or run `pnputil /install`.
3. Return exact build log, SHA256 hashes, `InfVerif`/signature output, and planned install diff for explicit D1 approval.

---

## Stage D1 — `Observe` Mode (`Mode = 0`, `ExpectedOrigLength = 0`)
**Start ONLY after explicit approval of Stage D0 output:**
1. Enable test-signing & trust local test cert explicitly:
   ```powershell
   .\scripts\trust_and_testsign.ps1 -Action enable -ConfirmAction
   ```
   Reboot Windows once so `testsigning = Yes` is active.
2. Install the Extension INF (`Mode = 0`, fail-closed):
   ```powershell
   .\scripts\install_filter.ps1 -ConfirmD1Install
   ```
   Verify `Start = 3`, `ErrorControl = 0`, backup files in `C:\V100Tests\driver-backups\`, and reboot Windows cleanly.
3. Run post-boot capture:
   ```powershell
   .\scripts\capture_d1_observe.ps1 -RunLabel "trackD-D1-observe-isolated"
   ```
4. **Decisive D1 Gate Questions:**
   - Is `classification != FilterAbsentFromHostParentStack` and did `AttachedRoleMask` reach `HOST_PARENT (0x02)`, `ASMEDIA_UPSTREAM (0x04)`, `ASMEDIA_DOWNSTREAM (0x08)`, and `PLX_UPSTREAM (0x10)`? *(If `0x04`–`0x10` did not attach because `pci.sys` does not pass child `BusRelations` down a bridge stack, note exact `AttachedRoleMask` and expand Extension INF targeting to `1B21:2461` / `10B5:8749` as D1b.)*
   - Exactly which `(Role, IrpMinor 0x0B vs 0x0D, AltIndex, DescIndex, ResType, ResFlags, Length, Alignment)` corresponds to the `64 GiB + 64 MiB` (`0x1004000000`) `PREF64` window Windows assigned to `0a:00.0` / `0b:00.0` (`0x5800000000..0x6803ffffff`)?

---

## Stage D2 — `PadPrefetch` (`Mode = 1`)
**Start ONLY after D1 proves the exact target descriptor & IRP path:**
1. Populate `HKLM\SYSTEM\CurrentControlSet\Services\V100BridgeRequirements\Parameters`:
   - `ExpectedOrigLength` (`QWORD` from D1 fixture, e.g. `0x1004000000`)
   - `TargetLength` = `0x2000000000` (`128 GiB`)
   - `MinTargetAlignment` = `0x0800000000` (`32 GiB`)
   - `TargetRoleMask` (e.g. `0x10` for `PLX_UPSTREAM`, or `0x18` if D1 proves `ASMEDIA_DOWNSTREAM` also clamps)
   - `AllowIrpPathMask` = exact single IRP path (`0x1` for `0x0B` OR `0x2` for `0x0D`)
   - `Mode = 1`, `ExperimentId = "trackD-D2-pad128g"`
2. Reboot and capture `capture_d1_observe.ps1 -RunLabel "trackD-D2-pad128g-isolated"`.
3. **D2 Pass Gate:**
   - `MutationSummary.Applied == true` across all alternatives.
   - `0a:00.0`, `0b:00.0`, and **both** populated `0c:*` GPU root ports receive coherent `PREF64` apertures (`>= 32 GiB + 32 MiB` per GPU branch, `>= 96 GiB + 32 MiB` / `128 GiB` parent), with both `10DE:1DF2` GPUs cleanly BAR-assigned and all sibling devices (`amdkmpfd`, USB, TB3, audio) error-free.
   - *(Fallback D2b only if `Option A` shows parent `06:01.0`/`PCI0` rejects 128 GiB without EFI budget reservation: re-test with existing EFI reservation, without changing OS/GPUs.)*

---

## Stages D3–D6 — NVIDIA `566.03` & NVLink Verification
- **D3:** Keep `PlxSvc` `Start = 4`. Set `nvlddmkm` `Start = 3`, verify PCI tree first via `collect_win_pci_state.ps1`, then enable GPUs cleanly -> verify `Code 0` on both `10DE:1DF2` adapters -> run `nvidia-smi` (bounded `<=15s` timeout).
- **D4:** Concurrent CUDA compute & host<->device copy verification across both GPUs.
- **D5:** Bidirectional NVLink P2P copy / `nvidia-smi nvlink -s` & bandwidth check.
- **D6:** Cold/warm reboot repeatability (`0` hangs, `0` AER / `Kernel-Power` resets).

# Safe Mode & Offline Recovery Guide — `V100BridgeRequirements`

> **Safety Invariant:** Never touch macOS/OpenCore EFI (`disk0s1`), `BootOrder`, `bcdedit` boot entries for other OSes, or unrelated PCI/class filters (`amdkmpfd`). Always remove filter registrations **before** deleting `Services\V100BridgeRequirements` or the driver binary.

---

## 1. Live Windows or Safe Mode Rollback (Preferred)

1. Boot Windows normally (or **Shift + Restart** -> *Troubleshoot -> Advanced options -> Startup Settings -> Restart -> Press `4` (Safe Mode)* or `7` (Disable driver signature enforcement)).
2. Open elevated PowerShell and run:
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File D:\v100-logs\driver\V100BridgeRequirements\scripts\rollback_filter.ps1 -ConfirmRollback
   ```
3. Optional: remove test certificate trust and disable `testsigning`:
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File D:\v100-logs\driver\V100BridgeRequirements\scripts\trust_and_testsign.ps1 -Action disable -ConfirmAction
   ```
4. Reboot Windows once to verify clean device enumeration.

---

## 2. WinRE Offline Registry Recovery (If Windows Cannot Boot)

1. Boot Windows Recovery Environment (**Command Prompt**):
2. Locate the Windows OS drive (example `C:` or check `bcdedit | find "osdevice"`), and load the offline `SYSTEM` hive:
   ```cmd
   reg load HKLM\OFFLINE_SYSTEM C:\Windows\System32\config\SYSTEM
   ```
3. **Resolve the active ControlSet dynamically (never assume `ControlSet001`):**
   ```cmd
   reg query HKLM\OFFLINE_SYSTEM\Select
   ```
   Read `Current` and `Default` DWORD values (e.g. `0x1` -> `ControlSet001`, `0x2` -> `ControlSet002`). Replace `<CS>` below with `ControlSet00<N>` for **both** `Current` and `Default` (if they differ).
4. **Remove filter registrations FIRST before touching Services:**
   Inspect PCI `8086:15D3` (and any `1B21:2461` / `10B5:8749` instances):
   ```cmd
   reg query "HKLM\OFFLINE_SYSTEM\<CS>\Enum\PCI" /s /f "V100BridgeRequirements"
   ```
   For every hit with `UpperFilters` containing `V100BridgeRequirements`, inspect the full `REG_MULTI_SZ` value first so you preserve any other driver names, then rewrite or delete ONLY the `V100BridgeRequirements` token:
   - If `V100BridgeRequirements` was the only entry:
     ```cmd
     reg delete "HKLM\OFFLINE_SYSTEM\<CS>\Enum\PCI\<DEV>\<INST>" /v UpperFilters /f
     ```
   - Or remove Extension INF binding / disable the driver service (`Start = 4`) as a failsafe:
     ```cmd
     reg add "HKLM\OFFLINE_SYSTEM\<CS>\Services\V100BridgeRequirements" /v Start /t REG_DWORD /d 4 /f
     ```
   - Also check `DriverDatabase\DeviceIds\PCI\VEN_8086&DEV_15D3*` inside `HKLM\OFFLINE_SYSTEM\DriverDatabase` if an Extension INF rule still binds it, or disable the service via `Start=4` + uninstall via `pnputil` after booting back into Safe Mode.
5. Unload the hive cleanly before rebooting:
   ```cmd
   reg unload HKLM\OFFLINE_SYSTEM
   ```

---

## 3. Linux Offline Recovery (`ntfs-3g` + `hivexregedit` / `chntpw`)

If Windows cannot boot to WinRE, boot Ubuntu and recover from Linux without touching EFI partitions:

1. Identify and mount the Windows NTFS partition cleanly (only when Fast Startup / hibernation is disabled — verified `HiberbootEnabled = 0`):
   ```bash
   sudo mkdir -p /mnt/winrecover
   sudo mount -t ntfs3 -o rw /dev/<WIN_NTFS_PART> /mnt/winrecover
   ls -la /mnt/winrecover/Windows/System32/config/SYSTEM
   ```
2. Resolve `Select\Current` & `Select\Default` dynamically using `hivexsh` / `hivexget` (never hardcode `ControlSet001`):
   ```bash
   hivexget /mnt/winrecover/Windows/System32/config/SYSTEM '\Select' Current
   hivexget /mnt/winrecover/Windows/System32/config/SYSTEM '\Select' Default
   ```
3. Export & edit ONLY the resolved `<ControlSet00N>`:
   - Remove any `V100BridgeRequirements` token from `Enum\PCI\...\UpperFilters` while preserving other entries.
   - Set `<ControlSet00N>\Services\V100BridgeRequirements\Start` to `dword:00000004` (`SERVICE_DISABLED`) if an Extension INF still references it until `pnputil /delete-driver ... /uninstall` can run in Windows Safe Mode.
4. Sync and unmount cleanly before rebooting:
   ```bash
   sync
   sudo umount /mnt/winrecover
   ```

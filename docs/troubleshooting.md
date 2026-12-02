# Troubleshooting Guide & Known Gotchas

A key engineering lesson of this project is that **PCIe BAR allocation**, **GPU driver initialization**, and **workload execution** are three separate gates. Passing one gate does not guarantee the next. Each entry below is organized by the exact symptom you will see.

---

## Linux (`Ubuntu 24.04` / `6.8.12-v100either2`)

### 1. PCIe BAR1 Allocation Fails (`no space for [mem size 0x800000000 64bit pref]`)
- **Phase:** Linux PCIe enumeration (hot-plug or cold boot on stock kernel).
- **Evidence:** `dmesg` shows `BAR 1: no space for [mem size 0x800000000 64bit pref]` on one or both `10de:1df2` GPUs even with `pci=realloc`.
- **Root Cause:** Apple EFI + Alpine Ridge TB3 bridges do not reserve enough 64-bit prefetchable window space (`2 × 32 GiB` + alignment headroom) across the TB3 upstream/downstream bridges.
- **Fix:** Build and boot the 4-patch stack in [`../linux/kernel-patches/`](../linux/kernel-patches/README.md) with `v100_tb_mode=either` (carves `2 × 96 GiB PREF64 @ 32 GiB` + `2 × 48 MiB MEM32 @ 16 MiB` across `06:01.0` and `06:04.0`).

### 2. Plugged-In Cold Boot Aborts with `reason=hp2_invalid`
- **Phase:** Linux boot with enclosure already plugged into TB3 Port #1 (`06:01.0`).
- **Evidence:** `/sys/kernel/v100_tb/status` reports inactive with `hp2_invalid` (observed on earlier `either1` candidate).
- **Root Cause:** Apple EFI overlaps Port #1's aperture onto the empty Port #2 (`06:04.0`), causing `pcibios_allocate_bridge_resources()` to zero `06:04.0`'s window flags before bridge validation.
- **Fix:** Apply `04-v100-either2-candidate.patch`, which permits `flags == 0` strictly on unclaimed, childless, empty-subordinate TB3 downstream ports and lets `pci_bridge_check_ranges()` restore capability-derived flags.

### 3. Shutdown Kernel Oops in `_nv000739kms+0xc/0x40 [nvidia_modeset]` After Hot-Unplug
- **Phase:** Linux reboot/poweroff after hot-unplugging the V100 enclosure.
- **Evidence:** Kernel panic/oops stack trace in `nvidia_modeset` / `nvidia_drm` during Xorg teardown.
- **Root Cause:** Xorg opens `/dev/dri/card*` on the headless V100s via `nvidia_drm` and holds stale file descriptors across hot-unplug.
- **Fix:** Suppress `nvidia_drm` and `nvidia_modeset` via `/etc/modprobe.d/v100-headless-nodrm.conf` (installed by [`../linux/scripts/setup_v100_hotswap_ergonomics.sh`](../linux/scripts/setup_v100_hotswap_ergonomics.sh)). The iMac display runs on the internal Radeon Pro 575 (`amdgpu`), so headless V100s do not need `nvidia_drm`.

### 4. `v100-safe-eject.sh` Refuses to Eject or Fails Module Unload
- **Phase:** Live hot-unplug preparation.
- **Evidence:** Script exits non-zero reporting active `/dev/nvidia*` clients, `/dev/dri` holders, missing `V100_UT4G_UUID`, or resident `nvidia*` modules.
- **Fix:** This is intentional fail-closed protection. Stop any active LLM/CUDA workloads first, ensure `V100_UT4G_UUID` matches `/sys/bus/thunderbolt/devices/0-*/unique_id`, and confirm `nvidia_drm`/`nvidia_modeset` are blocked by `v100-headless-nodrm.conf`. Never force-remove PCI devices while `nvidia` modules remain loaded.

### 5. Patch Apply Hunk Failure (`patch -p1`)
- **Phase:** Kernel build.
- **Cause:** Applying `02-v100-tb-pref128.patch` before `01-v100-telemetry.patch` fails Hunk #2.
- **Fix:** Apply strictly in numbered order `01 → 02 → 03 → 04` on an `ext4` (case-sensitive) filesystem—never build the Linux kernel source tree on NTFS.

### 6. Apple `05ac:8296` Bluetooth Keyboard Unresponsive at Apple Startup Manager After Ubuntu Warm Reboot
- **Phase:** Firmware Boot Picker (`Option` key) after warming rebooting out of Ubuntu (not observed between Windows and macOS).
- **Evidence:** Keyboard reconnects automatically inside Ubuntu without re-pairing, and a manual `btmgmt power off` + `usbreset` on `05ac:8296` did **not** restore Startup Manager input.
- **Workaround:** Connect the Magic Keyboard via USB cable (or use a wired keyboard) when holding `Option` to enter Apple Startup Manager after Ubuntu. Do not install persistent BT shutdown services or rewrite LinkKeys for this symptom.

---

## Windows 11 Pro (Native Boot Camp, Track D)

### 7. GPU #2 Stuck at `Code 12` (`CM_PROB_OUT_OF_MEMORY`)
- **Phase:** Windows PCIe enumeration without `V100BridgeRequirements`.
- **Evidence:** `pci.sys` squeezes `0a:00.0` / `0b:00.0` to `64 GiB + 64 MiB`; GPU #1 gets `32 GiB`, GPU #2 gets `MEM32` only (`Code 12`).
- **Fix:** Install bridge-only [`V100BridgeRequirements 0.1.5.4`](../windows/V100BridgeRequirements/README.md) with stock WHQL NVIDIA Data Center **`539.41`** (`Plx8000_DMA=4`, `PlxSvc=4`).

### 8. 27-Device `Event 1020` Rebalance Cascade & USB/BT/Wi-Fi Drops (`ID 1011`)
- **Phase:** Windows driver install or boot after modifying `V100BridgeRequirements.inf`.
- **Root Cause:** Matching endpoint HWIDs (`PCI\VEN_10DE&DEV_1DF2` or `PCI\VEN_8086&DEV_A170`) in the bridge filter INF causes PnP `Query-remove` cascades up to `ACPI\PNP0A08\0`.
- **Fix:** Use **`0.1.5.4` bridge-only** (ONLY the 5 bridge HWIDs: `DEV_A114`, `DEV_1578`, `DEV_15D3`, `DEV_2461`, `DEV_8749`) and remove any older `oem*.inf` filter copies via `pnputil`.

### 9. Both BARs Allocated, Yet NVIDIA Driver Fails to Initialize or Drops Under Load
- **Phase:** Adapter initialization (`nvlddmkm`).
- **Root Cause:** Driver branch regressions on `10de:1df2` over TB3 + PLX. Across 8 tested branches (R470, R515, R525, R535, R550, R565, R575, R580), newer branches either drop `DEV_1DF2` or exhibit TB3 stability regressions.
- **Fix:** Use unmodified official WHQL **NVIDIA Data Center `539.41`** (`31.0.15.3941`), which natively matches `PCI\VEN_10DE&DEV_1DF2&SUBSYS_13F610DE` with zero INF edits. Also note PLX cold-boot vs. warm-boot slot shifts (`0c:10.0` vs. `0c:11.0`/`0c:13.0`)—avoid hardcoding static PCI BDFs.

### 10. iMac Internal Speakers Silent After PCIe Rebalance
- **Phase:** Windows boot after PCIe rebalance moves `00:1f.3` (`8086:a170`) above 4 GiB (`0x5FFFFF0000`).
- **Fix:** Stop `Audiosrv`, restart the HDA controller (`pnputil /restart-device` on `VEN_8086&DEV_A170`), and restart `Audiosrv` (can be automated via a delayed `AtStartup` scheduled task that respects `Global\V100WorkloadActive`).

### 11. DirectX 12 Hybrid `Present` Freeze (`0x141 nvlddmkm+10ae440` → `0x101 amdkmpfd`)
- **Phase:** Windows 11 Hybrid DX12 workload execution (offscreen D3D12 compute/copy works 100%, but unfenced swapchain `Present` hangs on `PRES_PRE depth=2`).
- **Evidence:** `WATCHDOG` `0x141` (`VIDEO_ENGINE_TIMEOUT_DETECTED` in `nvlddmkm+10ae440`) escalating to `0x101` (`amdkmpfd` reading `0xFFFFFFFF` from PCI config space).
- **Fix:** Build [`../windows/dxgi-fence-proxy/`](../windows/dxgi-fence-proxy/README.md) and place `dxgi.dll` **next to the target offline DX12 `.exe`** (never in `System32`). Also disable AMD Adrenalin `Anti-Lag` and `Enhanced Sync` for Hybrid stability.

### 12. BSOD `0xC2 BAD_POOL_CALLER` (`nvlddmkm+0x999e2f`) on Live `WDDM → TCC` Switch
- **Phase:** Switching GPU mode after a WDDM graphics session.
- **Root Cause:** Hot-switching `WDDM → TCC` via `nvidia-smi -dm 1` / live device restart triggers `ExFreePoolWithTag(0x1)` in `nvlddmkm`.
- **Fix:** Never live-switch `WDDM → TCC` after graphics sessions. Stage the mode change (`switch_v100_mode.ps1` without `-ApplyNow`) and reboot cleanly.

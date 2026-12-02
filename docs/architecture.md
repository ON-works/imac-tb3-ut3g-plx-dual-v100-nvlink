# Cross-OS Architecture & Verified Results

This document distills the verified hardware topology, PCIe resource-allocation math, and cross-OS software architecture for running **Dual NVIDIA Tesla V100 SXM2 32GB (`10de:1df2`, `PG503-216`)** behind a **PLX PEX8749 (`10b5:8749`)** switch and **Thunderbolt 3 (`ADT-Link UT4G`)** on an **Apple `iMac18,3`**.

---

## 1. Hardware & PCIe Hierarchy

- **Host:** Apple `iMac18,3` (Intel Kaby Lake, internal Radeon Pro 575, Alpine Ridge Thunderbolt 3 controller).
- **Root Port & TB3 Bridges:**
  - `0000:00:1c.4` (`8086:a114`) → Root Port
  - `0000:05:00.0` (`8086:1578`) → Alpine Ridge TB3 Upstream Bridge
  - `0000:06:01.0` (`8086:15d3`) → TB3 Downstream Hotplug Port #1
  - `0000:06:04.0` (`8086:15d3`) → TB3 Downstream Hotplug Port #2
- **External Enclosure:**
  - **Verified hardware:** `ADT-Link UT3G V1.4` (silkscreen `T3G`, USB4 / TB3, ASMedia `ASM2464PD` `1b21:2461` upstream + downstream bridges). Note: ADT-Link firmware reports `device_name = UT4G` in Thunderbolt `sysfs` on `UT3G` boards.
  - **Expected compatible:** `ADT-Link UT4G` (`T4G`) and other `ASM2464PD` (`1b21:2461`) docks use the same PCIe bridge controller and are architecturally compatible with both the Linux kernel patches and Windows `V100BridgeRequirements` (`PCI\VEN_1B21&DEV_2461`).
  - `PLX PEX8749` (`10b5:8749`) PCIe Gen3 switch
  - `2 × NVIDIA Tesla PG503-216` (`10de:1df2`, `SM_70`, `32 GiB` HBM2 each, **`32 GiB` 64-bit prefetchable BAR1** + `16 MiB` `MEM32` BAR0 + `32 MiB` `PREF64` BAR3 per GPU)
  - **Interconnect:** All **6× NVLink 2.0 (`NV6`)** lanes active between the two SXM2 GPUs (`6 × 25.781 GB/s` raw).

> **Worked Example — Reference Hardware UUIDs (Explicit Documentation Exception):**
> In our tested unit, the two V100 GPUs reported `GPU-fbb0f9b7-c257-3bc5-cd35-04c3d1d09e26` and `GPU-d7c0d9e5-e935-e119-131f-8cec3e84b6d9`, and the UT4G enclosure reported Thunderbolt `unique_id` `11664c17-a0cd-becd-ffff-ffffffffffff`. Public scripts in this repository do **not** hardcode these values as operational defaults; pass your own values via environment variables (`V100_UT4G_UUID`, `V100_GPU_A_UUID`, `V100_GPU_B_UUID`).

---

## 2. Linux Architecture (`Ubuntu 24.04.4 LTS` + `6.8.12-v100either2`)

### Kernel Resource Carving (`v100_tb_mode=either`)
- Ordered 4-patch stack in [`../linux/kernel-patches/`](../linux/kernel-patches/README.md) on top of Ubuntu `linux-source-6.8.0` (`6.8.0-149.149`, upstream `6.8.12`).
- Pre-carves **`2 × 96 GiB PREF64 @ 32 GiB` alignment** + **`2 × 48 MiB MEM32 @ 16 MiB`** across both TB3 downstream ports (`06:01.0` and `06:04.0`).
- Upstream bridge `05:00.0` receives an allocator-derived **`208 GiB`** `PREF64` window while `up_mem` (`226 MiB`) and all sibling bridges experience **`0` window moves**.
- Cold-boot fix (`04-v100-either2-candidate.patch`): when Apple EFI overlaps `06:01.0` onto an empty `06:04.0`, `pcibios_allocate_bridge_resources()` clears `06:04.0`'s window flags; `either2` accepts `flags == 0` strictly on unclaimed, childless, empty-subordinate TB3 downstream ports and lets `pci_bridge_check_ranges()` restore capability-derived flags.
- Verified by [`../linux/harness/either_port_harness.c`](../linux/harness/either_port_harness.c) (`17/17` PASS under `-Werror`) and `W=1` compile (`0` warnings).

### Plug-and-Play Hot-Swap Ergonomics
- **Headless `nodrm` (`/etc/modprobe.d/v100-headless-nodrm.conf`):** Suppresses `nvidia_drm` and `nvidia_modeset` (`install ... /bin/true`), eliminating Xorg stale `/dev/dri/card*` descriptors that otherwise cause `_nv000739kms` kernel oops on shutdown after hot-unplug.
- **Workload Lock (`/run/v100-workload.lock`, `0660 root:<group>`):** Shared `flock` (`LOCK_SH`) held by LLM servers (`model_switcher.py`); exclusive `flock` (`LOCK_EX`) acquired by [`v100-safe-eject.sh`](../linux/scripts/v100-safe-eject.sh).
- **Safe Eject (`v100-safe-eject.sh`):** Fails closed on active clients, checks enclosure `/dev/dri` holders, stops `nvidia-persistenced`, unbinds both `10de:1df2` GPUs, strictly requires **`0` resident `nvidia*` modules**, and deauthorizes the enrolled UT4G UUID via Thunderbolt `domain0` `deauthorization=1` (waiting for all 17 descendant BDFs to vanish).
- **Automatic Bring-Up (`udev` → `v100-hotplug-ready.service`):** Waits for both `10de:1df2` GPUs, loads `nvidia_uvm`, starts `nvidia-persistenced`, and validates via `resolve_v100_gpus.py --check-only` (`STATE=ready`).

### Verified Linux Performance Matrix
- **Driver & Stack:** Proprietary NVIDIA `580.178.04` (DKMS) + CUDA `12.8.93` + `llama.cpp` + `1Cat-vLLM` (`SM_70`) + Open WebUI `0.13.3` (CPU-only).
- **Verified Transitions:** Unplugged boot → live Port #1 (`109.631 GB/s` NV6 P2P) → live Port #2 (`111.891 GB/s`) → live Port #1 (`112.459 GB/s`, `0` sibling moves); plugged-in cold boot Port #1 (`112.409 GB/s`) and Port #2 (`110.916 GB/s`); `0` ECC errors, `0` AER deltas.
- **LLM Inference (`Inkling-2-Mini-NVFP4-256K`, `1Cat-vLLM` `TP=2`):** `83.3–85.9 tok/s` aggregate at `c=4` parallel (`42.6 tok/s` single stream via `:8100`), `45°C/48°C`. See [`../benchmarks/M1Max-vs-DualV100-Qwen2.5-7B-Benchmark-Report.md`](../benchmarks/M1Max-vs-DualV100-Qwen2.5-7B-Benchmark-Report.md) for Qwen2.5-7B comparisons.

---

## 3. Windows 11 Architecture (Native Boot Camp, Track D)

### Bridge-Only WDM Lower Filter (`V100BridgeRequirements 0.1.5.4`)
- Pairs with **unmodified official WHQL NVIDIA Data Center `539.41`** (`31.0.15.3941`, zero INF edits, zero ACPI patches, zero registry hacks), `Plx8000_DMA=4`, `PlxSvc=4`.
- Attaches **exclusively** to the 5 PCIe bridge HWIDs (`DEV_A114`, `DEV_1578`, `DEV_15D3`, `DEV_2461`, `DEV_8749`) — never endpoint devices.
- Verified across warm restart and cold boot: both V100s reach `Code 0` (`65,536 MiB` VRAM, `0` ECC errors, `0` `Event 14`, `0` `WHEA`, `0` `Event 1020` cascades during driver installs).
- **Windows CUDA `12.2` Gates A–F:** `1.508 GB/s` HtoD / `1.643 GB/s` DtoH pinned DMA, concurrent `sm_70` PTX FMA (`max_abs_err = 0.0`), and **`143.85–145.02 GB/s` unidirectional / `289.86–289.94 GB/s` simultaneous bidirectional NV6 NVLink P2P** (`0` mismatches).

### Workload Mode Routing & DX12 Pre-Present Fence Proxy
- **Default Boot:** **Dual-TCC** (CUDA / NVLink compute).
- **Single-GPU Graphics:** **Hybrid (`1 WDDM + 1 TCC`)** with `EnableMsHybrid=2` on the internal Radeon Pro 575.
- **2-GPU Graphics:** **Dual-WDDM** strictly on-demand (verified: *Control* 4K DX11, GravityMark 4K/5K Vulkan, 2-way Vulkan SFR `64.6 FPS` & AFR `54.1 FPS`).
- **DirectX 12 Fix (`windows/dxgi-fence-proxy/`):** Minimal app-local `dxgi.dll` proxy (forwards all 20 `System32\dxgi.dll` exports, drains one `ID3D12Fence` before `Present`/`Present1`/`ResizeBuffers*`). Eliminates unfenced Hybrid `PRES_PRE depth=2` `0x141` → `0x101` TDR stalls; verified on synthetic D3D12 stress tests and 4K *Control_DX12.exe* (`9,000+` frames, `0` `nvlddmkm`/`Display 4101`/`WATCHDOG`/`WHEA`/ECC errors).
- **Mode Switching:** Stage via [`switch_v100_mode.ps1`](../windows/scripts/switch_v100_mode.ps1) / [`V100ModeTray.cs`](../windows/scripts/V100ModeTray.cs) and **reboot**; never live-switch `WDDM → TCC` after graphics sessions.

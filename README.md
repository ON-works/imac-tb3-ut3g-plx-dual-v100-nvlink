# Dual Tesla V100 SXM2 over Thunderbolt 3 & PLX PEX8749 (Linux + Windows 11)

Verified, source-only Linux and Windows 11 solutions for running **two large-BAR GPUs** (`2 × 32 GiB` 64-bit prefetchable BAR1 — specifically **Dual NVIDIA Tesla V100 SXM2 32GB / `PG503-216`**, PCI `10de:1df2`, linked by **6× NVLink 2.0** lanes) inside a **PLX PEX8749 (`10b5:8749`)** switch enclosure connected via **Thunderbolt 3** to an **Apple `iMac18,3`** (Intel Alpine Ridge `8086:1578` / `8086:15d3`).

> **Exact Tested Hardware:** Tested on an **ADT-Link UT3G V1.4 (`T3G`)** with ASMedia `ASM2464PD` (`1b21:2461`). Thunderbolt `sysfs` reports `device_name = UT4G`; a physical `UT4G` (`T4G`) board and other `ASM2464PD` docks were not separately validated.

## Hardware Topology

```mermaid
flowchart LR
    HOST["Host: iMac18,3<br/>RP 00:1c.4 (8086:a114)"] --> TB_UP["Alpine Ridge TB3<br/>05:00.0 (8086:1578)"]
    TB_UP --> PORT1["TB3 Port #1<br/>06:01.0 (8086:15d3)"]
    TB_UP --> PORT2["TB3 Port #2<br/>06:04.0 (8086:15d3)"]
    PORT1 -. "Hot-swap / Cold-boot<br/>(either port on Linux)" .-> UT3G["ADT-Link UT3G V1.4 (T3G)<br/>ASMedia ASM2464PD (1b21:2461)"]
    PORT2 -. "Hot-swap / Cold-boot" .-> UT3G
    UT3G --> PLX["PLX PEX8749 Switch<br/>10b5:8749"]
    PLX --> GPU0["Tesla V100 SXM2 32GB<br/>10de:1df2 (32 GiB BAR1)"]
    PLX --> GPU1["Tesla V100 SXM2 32GB<br/>10de:1df2 (32 GiB BAR1)"]
    GPU0 <== "6x NVLink 2.0 (NV6)<br/>GPU-to-GPU: 112 GB/s uni / 289.9 GB/s bidir" ==> GPU1
```

## Verified Capability Matrix

| Capability | Linux (`Ubuntu 24.04.4`, `6.8.12-v100either2`, NVIDIA `580.178.04`, CUDA `12.8.93`) | Windows 11 Pro (Boot Camp, `V100BridgeRequirements 0.1.5.4`, WHQL NVIDIA `539.41`, CUDA `12.2`) |
| :--- | :--- | :--- |
| **Plugged-in Cold Boot** | **Verified** on both TB3 Port #1 (`06:01.0`) & Port #2 (`06:04.0`) (`0` sibling moves) | **Verified** native boot (both V100s `Code 0`, `0` `Event 1020` cascades) |
| **Live Attach (Hot-Plug)** | **Verified** unplugged boot → Port #1 or Port #2 (`udev` → `STATE=ready`) | Not tested / not recommended (reboot-based cold/warm boot workflow) |
| **Same-Session Port Swap** | **Verified** Port #1 → Port #2 → Port #1 (`0` sibling moves, same GPU UUIDs) | Not tested |
| **Safe Eject** | **Verified** via [`v100-safe-eject.sh`](linux/scripts/v100-safe-eject.sh) (strict `0`-module unload + TB3 `deauthorization=1`) | Not recommended for active graphics sessions (shutdown/reboot preferred) |
| **Host ↔ GPU Cable DMA (TB3)** | **`1.585–1.690 GB/s`** pinned DMA (`0` mismatches; TB3/ASM2464PD cable limit) | **`1.508 / 1.643 GB/s`** HtoD / DtoH pinned DMA (`0` mismatches) |
| **GPU ↔ GPU NVLink (`NV6`)** | **`108.93–112.46 GB/s`** GPU-to-GPU peer copy (not TB3 cable speed; `0` ECC) | **`143.85–145.02 GB/s`** uni / **`289.86–289.94 GB/s`** simultaneous bidir (Dual-TCC) |
| **CUDA & LLM Compute** | **Verified** (`Qwen3.8-27B` up to `143.56 tok/s`, `Inkling-2-Mini` `85.9 tok/s`, `Qwen2.5-7B` `220.3 tok/s`) | **Verified** in **Dual-TCC** mode (CUDA Gates A–F, `sm_70` PTX FMA `max_abs_err=0.0`) |
| **3D Graphics (DX11 / Vulkan)** | Headless compute only (`nvidia_drm` suppressed; `amdgpu` drives display) | **Verified** in **Hybrid / Dual-WDDM**: GravityMark DX11 `73.1 FPS`, Vulkan `71.2 FPS`, 2-way Vulkan SFR `64.6 FPS` / AFR `54.1 FPS` |
| **3D Graphics (DirectX 12)** | N/A | **App-specific** (optional app-local [`dxgi.dll` proxy](windows/dxgi-fence-proxy/README.md)): GravityMark DX12 `45.2 FPS`; *Control* 4K DX12 `9,000+` frames (RT OFF) |

See [`benchmarks/README.md`](benchmarks/README.md) for full benchmark methodology and tables.

---

## Quick Start: Build → Verify → Rollback

> [!WARNING]
> **Provided as-is, source-only.** Review the rollback / recovery path **before** running any privileged kernel, GRUB, or Windows driver command.

### Linux (`Ubuntu 24.04.4 LTS` → `6.8.12-v100either2`)

- **Recovery First:** Keep a stock Ubuntu kernel (`6.8.0-149-generic`) intact in GRUB and test the new kernel via a non-default entry before promoting it. Revert to stock GRUB at any time with [`linux/scripts/restore_stock_grub_default.sh`](linux/scripts/restore_stock_grub_default.sh).
- **Exact Tested Recipe:** Ubuntu `linux-source-6.8.0` (`6.8.0-149.149`, upstream `6.8.12`) + ordered patches `01..04` (`v100_tb_mode=either`) + proprietary NVIDIA `580.178.04` (DKMS) + CUDA `12.8.93`.
- **Build & Install:** Follow [`linux/kernel-patches/README.md`](linux/kernel-patches/README.md) (exact tarball SHA-256, `patch -p1` order, `W=1` check, `17/17` `either_port_harness.c` pass, and side-by-side GRUB install via [`install_either2_candidate.sh`](linux/scripts/install_either2_candidate.sh)). For plug-and-play hot-swap (`v100-headless-nodrm.conf`, `/run/v100-workload.lock`, `udev` readiness), see [`setup_v100_hotswap_ergonomics.sh`](linux/scripts/setup_v100_hotswap_ergonomics.sh) and [`v100-safe-eject.sh`](linux/scripts/v100-safe-eject.sh).
- **Verify Success:** `/sys/kernel/v100_tb/status` reports `state=active mode=either dist_policy=demand active_ports=0000:06:01.0,0000:06:04.0`; `nvidia-smi` shows both `32 GiB` V100s with `NV6` links; [`cuda_v100_verify.c`](linux/scripts/cuda_v100_verify.c) passes with `0` mismatches/ECC. *(Note: [`collect_and_validate_either1.sh`](linux/scripts/collect_and_validate_either1.sh) validates telemetry for both `either1` and `either2` kernels.)*

### Windows 11 Pro (Native Boot Camp — Core Enablement vs. Optional DX12 Workaround)

- **Recovery First:** Read [`windows/V100BridgeRequirements/SAFE_MODE_AND_LINUX_RECOVERY.md`](windows/V100BridgeRequirements/SAFE_MODE_AND_LINUX_RECOVERY.md) and review [`rollback_filter.ps1`](windows/V100BridgeRequirements/scripts/rollback_filter.ps1) + test-signing reversal (`bcdedit /set testsigning off`) **before** installing the filter.
- **Core PCIe Allocation & Compute Recipe (Required):** Build, test-sign, and install bridge-only [`V100BridgeRequirements 0.1.5.4`](windows/V100BridgeRequirements/README.md) (5 bridge HWIDs only) paired with unmodified official WHQL **NVIDIA Data Center `539.41`** (`31.0.15.3941`, `Plx8000_DMA=4`, `PlxSvc=4`). Default to **Dual-TCC** at boot for CUDA / NVLink compute (`289.9 GB/s` bidir).
- **Verify Success:** Both `Tesla PG503-216` GPUs start with `Code 0` (`65,536 MiB` total VRAM, `0` ECC, `0` `Event 1020` rebalance cascades); compare boots with [`capture_v100_boot_compare.ps1`](windows/scripts/capture_v100_boot_compare.ps1).
- **Optional Graphics & DX12 Workaround (Not Required for Compute):** Switch to **Hybrid (`1 WDDM + 1 TCC`)** or **Dual-WDDM** via reboot-based [`switch_v100_mode.ps1`](windows/scripts/switch_v100_mode.ps1) (never live-switch `WDDM → TCC` after graphics sessions). For tested offline Hybrid DX12 apps that hit `0x141` (`nvlddmkm+10ae440`) stalls, optionally place the app-local [`dxgi.dll` pre-present fence proxy](windows/dxgi-fence-proxy/README.md) next to that `.exe` only (never in `System32`; never with anti-cheat).

---

## Problems Solved

- **Linux:** Solves `pci=realloc` `2 × 32 GiB` BAR1 exhaustion, `hp2_invalid` plugged-in cold boot when Apple EFI overlaps `06:01.0` onto `06:04.0`, and Xorg `_nv000739kms` hot-unplug oops.
- **Windows 11:** Solves `pci.sys` `64 GiB` squeeze (`Code 12`), `0.1.5.3` endpoint-filter `Event 1020` / `ID 1011` rebalance cascades, and unfenced Hybrid DX12 `0x141` → `0x101` present stalls.

## Repository Structure

| Path | Description |
| :--- | :--- |
| [`docs/architecture.md`](docs/architecture.md) | Hardware topology, PCIe resource math, Linux & Windows architectures, verified NVLink/LLM results |
| [`docs/troubleshooting.md`](docs/troubleshooting.md) | Symptom-first troubleshooting guide & gotchas across Linux and Windows 11 |
| [`docs/agent-orientation.md`](docs/agent-orientation.md) | Curated map of assets, verified conclusions, and permanent guardrails for engineers & AI agents |
| [`linux/kernel-patches/`](linux/kernel-patches/README.md) | Ordered 4-patch Linux `6.8` stack (`01..04`), `CHECKSUMS.sha256`, and exact Ubuntu `6.8.0-149.149` build guide |
| [`linux/harness/`](linux/harness/either_port_harness.c) | Standalone 17-check C userspace logic simulator for `v100_tb_mode=either` (`-Werror`, complements hardware-verified boots) |
| [`linux/scripts/`](linux/scripts/) | CUDA verification (`cuda_v100_verify.c`), `v100-safe-eject.sh`, desktop eject wrapper (`v100-safe-eject-desktop.sh`), `GPU_B` reservation launcher (`v100-run-on-gpu-b.sh`), hot-swap setup, and GRUB helpers |
| [`linux/llm-reference/`](linux/llm-reference/README.md) | BDF-independent GPU UUID resolver (`resolve_v100_gpus.py`), Open WebUI/OpenCode model switcher (`GPU_B` `HTTP 409` guard), GNOME top-bar indicator (`v100-tray-indicator.py`), and example config |
| [`windows/V100BridgeRequirements/`](windows/V100BridgeRequirements/README.md) | Bridge-only WDM filter driver source + verified `0.1.5.4` INF + build/test-sign/install/rollback scripts |
| [`windows/dxgi-fence-proxy/`](windows/dxgi-fence-proxy/README.md) | Optional app-local DX12 `dxgi.dll` pre-present fence proxy source (`dxgi_fence_proxy.cpp`, MASM thunks, `.def`) |
| [`windows/scripts/`](windows/scripts/) | TCC/WDDM mode switcher, tray helper, locked workload launcher, and PCIe/boot diagnostics |
| [`macos/sushi-indicator/`](macos/sushi-indicator/README.md) | Companion native Swift/AppKit macOS menu bar indicator + control for an optional remote LAN Qwen4 engine (256K/32K profiles; zero third-party deps) |
| [`benchmarks/`](benchmarks/README.md) | Full cross-OS benchmark suite (NVLink P2P, Qwen3.8-27B, Inkling-2-Mini, Qwen2.5-7B vs. M1 Max, GravityMark DX11/Vulkan/SFR/AFR/DX12, *Control* 4K DX12) |

## Deployment Boundaries & Privacy

- **Windows `dxgi.dll` proxy:** Optional, app-local next to an offline DX12 `.exe` only (never in `C:\Windows\System32`; never with anti-cheat titles).
- **Linux `v100-safe-eject.sh`:** Requires explicit enrollment via `V100_UT4G_UUID=<your-enclosure-uuid>` from `/sys/bus/thunderbolt/devices/0-*/unique_id`; fails closed if unset.
- **Sharing logs in Issues:** Redact personal hostnames, usernames, MAC addresses, and disk/enclosure UUIDs before posting diagnostic output.

## Licensing (By Component)

| Component | License | Reference |
| :--- | :--- | :--- |
| Documentation, scripts, `linux/harness/`, `linux/llm-reference/`, `windows/V100BridgeRequirements/`, `windows/dxgi-fence-proxy/`, `windows/scripts/` | **MIT** | [`LICENSE`](LICENSE) |
| `linux/kernel-patches/*.patch` (modifies Linux `drivers/pci/setup-bus.c`) | **GPL-2.0-only** | [`LICENSES/GPL-2.0-only.txt`](LICENSES/GPL-2.0-only.txt) |

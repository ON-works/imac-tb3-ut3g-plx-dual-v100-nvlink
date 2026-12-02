# Dual Tesla V100 SXM2 over Thunderbolt 3 & PLX PEX8749 (Linux + Windows 11)

Verified, source-only Linux and Windows 11 solutions for running **two large-BAR GPUs** (`2 × 32 GiB` 64-bit prefetchable BAR1 — specifically **Dual NVIDIA Tesla V100 SXM2 32GB / `PG503-216`**, PCI `10de:1df2`, linked by **6× NVLink 2.0** lanes) inside a **PLX PEX8749 (`10b5:8749`)** switch enclosure connected via **Thunderbolt 3** (`ADT-Link UT3G V1.4` / `T3G`, ASMedia `ASM2464PD` `1b21:2461` — reports `device_name = UT4G` in Thunderbolt `sysfs`; architecturally compatible with `ADT-Link UT4G` / `T4G` and other `ASM2464PD` docks) to an **Apple `iMac18,3`** (Intel Alpine Ridge `8086:1578` / `8086:15d3`).

## Hardware Topology

```mermaid
flowchart LR
    HOST["Host: iMac18,3<br/>RP 00:1c.4 (8086:a114)"] --> TB_UP["Alpine Ridge TB3<br/>05:00.0 (8086:1578)"]
    TB_UP --> PORT1["TB3 Port #1<br/>06:01.0 (8086:15d3)"]
    TB_UP --> PORT2["TB3 Port #2<br/>06:04.0 (8086:15d3)"]
    PORT1 -. "Hot-swap / Cold-boot<br/>(either port on Linux)" .-> UT3G["ADT-Link UT3G (T3G) / UT4G<br/>ASMedia ASM2464PD (1b21:2461)"]
    PORT2 -. "Hot-swap / Cold-boot" .-> UT3G
    UT3G --> PLX["PLX PEX8749 Switch<br/>10b5:8749"]
    PLX --> GPU0["Tesla V100 SXM2 32GB<br/>10de:1df2 (32 GiB BAR1)"]
    PLX --> GPU1["Tesla V100 SXM2 32GB<br/>10de:1df2 (32 GiB BAR1)"]
    GPU0 <== "6x NVLink 2.0 (NV6)<br/>112 GB/s uni / 289.9 GB/s bidir" ==> GPU1
```

## Problems & Error Symptoms Solved

- **Linux (`Ubuntu 24.04` / `6.8.12-v100either2`):**
  - Stock Linux `pci=realloc` fails to allocate `2 × 32 GiB` 64-bit prefetchable BAR1 windows behind Thunderbolt 3 + PLX (`no space for [mem size 0x800000000 64bit pref]`).
  - Plugged-in cold boot fails when Apple EFI overlaps TB3 Port #1 (`06:01.0`) onto an empty Port #2 (`06:04.0`) (`hp2_invalid`).
  - Live hot-unplug triggers Xorg `_nv000739kms` shutdown kernel oops when `nvidia_drm` holds a stale `/dev/dri/card*` descriptor.
  - **Solution:** Ordered 4-patch kernel stack (`v100_tb_mode=either` pre-carving `2 × 96 GiB PREF64 @ 32 GiB` + `2 × 48 MiB MEM32 @ 16 MiB` with `0` sibling bridge moves), 17-case userspace verification harness, headless `nodrm` modprobe rule, `/run/v100-workload.lock` coordination, `v100-safe-eject.sh` (strict `0`-module unload + TB3 `domain0` `deauthorization=1`), and automatic `udev` bring-up.
- **Windows 11 Pro (Native Boot Camp, Stock WHQL NVIDIA `539.41`):**
  - Windows `pci.sys` squeezes the TB3/PLX hierarchy to `64 GiB`, leaving GPU #2 with **`Code 12`** (`CM_PROB_OUT_OF_MEMORY`) or failing `nvlddmkm` initialization.
  - Attaching a WDM filter to endpoint HWIDs (`10de:1df2` / `8086:a170`) triggers a 27-device `ACPI\PNP0A08\0` `Event 1020` rebalance cascade and `ID 1011` USB/BT/Wi-Fi drops.
  - Unfenced Hybrid DirectX 12 `Present` stalls with **`VIDEO_ENGINE_TIMEOUT_DETECTED (0x141)`** (`nvlddmkm+10ae440`) escalating to **`0x101`** (`amdkmpfd`).
  - **Solution:** Bridge-only WDM lower filter [`V100BridgeRequirements 0.1.5.4`](windows/V100BridgeRequirements/README.md) (5 bridge HWIDs only, zero INF edits to NVIDIA `539.41`, zero ACPI patches) + minimal app-local [`dxgi.dll` pre-present fence proxy](windows/dxgi-fence-proxy/README.md) (drains one `ID3D12Fence` before `Present`/`Present1`/`ResizeBuffers*`).

## Repository Structure

| Path | Description |
| :--- | :--- |
| [`docs/architecture.md`](docs/architecture.md) | Hardware topology, PCIe resource math, Linux & Windows architectures, verified NVLink/LLM results |
| [`docs/troubleshooting.md`](docs/troubleshooting.md) | Symptom-first troubleshooting guide & gotchas across Linux and Windows 11 |
| [`docs/agent-orientation.md`](docs/agent-orientation.md) | Curated map of assets, verified conclusions, and permanent guardrails for engineers & AI agents |
| [`linux/kernel-patches/`](linux/kernel-patches/README.md) | Ordered 4-patch Linux `6.8` stack (`01..04`), `CHECKSUMS.sha256`, and exact Ubuntu `6.8.0-149.149` build guide |
| [`linux/harness/`](linux/harness/either_port_harness.c) | Standalone 17-case C verification harness for `v100_tb_mode=either` (`-Werror`, `17/17` PASS) |
| [`linux/scripts/`](linux/scripts/) | CUDA verification (`cuda_v100_verify.c`), `v100-safe-eject.sh`, hot-swap ergonomics setup, and GRUB helpers |
| [`linux/llm-reference/`](linux/llm-reference/README.md) | BDF-independent GPU UUID resolver (`resolve_v100_gpus.py`), Open WebUI model switcher, and example config |
| [`windows/V100BridgeRequirements/`](windows/V100BridgeRequirements/README.md) | Bridge-only WDM filter driver source + verified `0.1.5.4` INF + build/test-sign/install/rollback scripts |
| [`windows/dxgi-fence-proxy/`](windows/dxgi-fence-proxy/README.md) | App-local DX12 `dxgi.dll` pre-present fence proxy source (`dxgi_fence_proxy.cpp`, MASM thunks, `.def`) |
| [`windows/scripts/`](windows/scripts/) | TCC/WDDM mode switcher, tray helper, locked workload launcher, and PCIe/boot diagnostics |
| [`benchmarks/`](benchmarks/README.md) | Full cross-OS benchmark suite (NVLink P2P, Qwen3.8-27B, Inkling-2-Mini, Qwen2.5-7B vs. M1 Max, GravityMark DX11/Vulkan/SFR/AFR/DX12, *Control* 4K DX12) |

## Safety, Deployment Boundaries & Privacy

> [!WARNING]
> **Provided as-is, source-only.** Installing custom Linux kernels, modifying GRUB, or enabling Windows test-signing (`bcdedit /set testsigning on`) for a WDM kernel filter carries system-stability and security implications. Always keep a stock fallback kernel / Windows recovery path ready before testing.
>
> - **Windows `dxgi.dll` proxy:** Drop **only** next to an offline DX12 application `.exe` (never in `C:\Windows\System32` and never with anti-cheat titles).
> - **Linux `v100-safe-eject.sh`:** Requires explicit enrollment via `V100_UT4G_UUID=<your-enclosure-uuid>` from `/sys/bus/thunderbolt/devices/0-*/unique_id`; it fails closed if unset.
> - **Sharing logs in Issues:** Redact personal hostnames, usernames, MAC addresses, and disk/enclosure UUIDs before posting diagnostic output.

## Licensing (By Component)

| Component | License | Reference |
| :--- | :--- | :--- |
| Documentation, scripts, `linux/harness/`, `linux/llm-reference/`, `windows/V100BridgeRequirements/`, `windows/dxgi-fence-proxy/`, `windows/scripts/` | **MIT** | [`LICENSE`](LICENSE) |
| `linux/kernel-patches/*.patch` (modifies Linux `drivers/pci/setup-bus.c`) | **GPL-2.0-only** | [`LICENSES/GPL-2.0-only.txt`](LICENSES/GPL-2.0-only.txt) |

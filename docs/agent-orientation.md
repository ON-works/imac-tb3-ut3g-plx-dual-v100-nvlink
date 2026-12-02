# Engineer & AI Agent Orientation

This concise reference summarizes the verified project state, asset map, permanent guardrails, and non-obvious gotchas so engineers or AI coding assistants can orient immediately without digging through historical logs.

---

## 1. Verified Baselines (Do Not Regress)

1. **Linux (`6.8.12-v100either2` on Ubuntu 24.04.4 LTS):**
   - Ordered kernel patch stack [`linux/kernel-patches/`](../linux/kernel-patches/README.md) (`01..04`) on `linux-source-6.8.0` (`6.8.0-149.149`, upstream `6.8.12`).
   - Boots cleanly unplugged, plugged-in cold boot on TB3 Port #1 (`06:01.0`) or Port #2 (`06:04.0`), and live Port #1 ↔ Port #2 hot-swap (`108.9–112.5 GB/s` NV6 P2P, `0` sibling window moves).
   - Paired with proprietary NVIDIA `580.178.04` (headless `nodrm`), CUDA `12.8.93`, `/run/v100-workload.lock`, `v100-safe-eject.sh` (strict `0`-module unload + TB3 `deauthorization=1`), and `v100-hotplug-ready.service`.
2. **Windows 11 Pro (Native Boot Camp, Track D):**
   - Bridge-only WDM lower filter [`windows/V100BridgeRequirements/`](../windows/V100BridgeRequirements/README.md) (`0.1.5.4`, 5 bridge HWIDs only) + unmodified WHQL NVIDIA Data Center **`539.41`** (`31.0.15.3941`), `Plx8000_DMA=4`, `PlxSvc=4`.
   - Verified `289.86–289.94 GB/s` simultaneous bidirectional NV6 NVLink P2P, `0` `Event 1020` cascades, `0` `WHEA`/ECC errors.
   - Hybrid DX12 `Present` stabilized via app-local [`windows/dxgi-fence-proxy/`](../windows/dxgi-fence-proxy/README.md) (`depth=0` pre-present `ID3D12Fence` drain).

---

## 2. Asset Map

| Goal | Start Here |
| :--- | :--- |
| Build or audit the Linux `v100_tb_mode=either` kernel | [`linux/kernel-patches/README.md`](../linux/kernel-patches/README.md) + [`linux/harness/either_port_harness.c`](../linux/harness/either_port_harness.c) |
| Set up Linux live hot-swap & safe eject | [`linux/scripts/setup_v100_hotswap_ergonomics.sh`](../linux/scripts/setup_v100_hotswap_ergonomics.sh) + [`linux/scripts/v100-safe-eject.sh`](../linux/scripts/v100-safe-eject.sh) |
| Verify Linux CUDA / NVLink P2P health | [`linux/scripts/cuda_v100_verify.c`](../linux/scripts/cuda_v100_verify.c) |
| Run BDF-independent LLM workloads on Linux | [`linux/llm-reference/README.md`](../linux/llm-reference/README.md) + [`linux/llm-reference/bin/resolve_v100_gpus.py`](../linux/llm-reference/bin/resolve_v100_gpus.py) |
| Build/install Windows bridge-only WDM filter | [`windows/V100BridgeRequirements/README.md`](../windows/V100BridgeRequirements/README.md) + [`windows/V100BridgeRequirements/TEST_RUNBOOK_TRACK_D.md`](../windows/V100BridgeRequirements/TEST_RUNBOOK_TRACK_D.md) |
| Build app-local Windows DX12 fence proxy | [`windows/dxgi-fence-proxy/README.md`](../windows/dxgi-fence-proxy/README.md) |
| Switch Windows TCC/WDDM modes safely | [`windows/scripts/switch_v100_mode.ps1`](../windows/scripts/switch_v100_mode.ps1) + [`windows/scripts/v100_run_locked.ps1`](../windows/scripts/v100_run_locked.ps1) |
| Diagnose an error or symptom | [`docs/troubleshooting.md`](troubleshooting.md) |

---

## 3. Permanent Guardrails & Non-Obvious Gotchas

- **Never re-add endpoint HWIDs (`10de:1df2`, `8086:a170`) to `V100BridgeRequirements.inf`:** Bridge-only (`0.1.5.4`) is required to prevent 27-device `ACPI\PNP0A08\0` `Event 1020` cascades.
- **Never live-switch Windows `WDDM → TCC` after graphics sessions:** Causes `0xC2 BAD_POOL_CALLER` (`nvlddmkm+0x999e2f`). Stage the change and reboot.
- **Never install `dxgi.dll` into `C:\Windows\System32`:** App-local next to offline DX12 `.exe` only.
- **Never hardcode PCI BDFs for V100 GPUs:** Both Linux (`either` TB3 port swaps) and Windows (PLX cold vs. warm boot) shift downstream BDFs; always resolve by GPU UUID or PCI vendor/device + topology ancestry.
- **Never build the Linux kernel on NTFS:** Use `ext4` / `xfs` (kernel source requires POSIX symlinks and case-sensitive netfilter headers).
- **Watch `set -o pipefail` + `grep -q` in Bash scripts:** Piping `dkms status` directly into `grep -q` can trigger `SIGPIPE` exit 141; capture into a variable first (`DKMS_OUT=$(...)` then `grep -q ... <<< "$DKMS_OUT"`).
- **Avoid `pkill -f` self-matches and legacy `vulkaninfo-1-1-0-65-1.exe`:** On Windows, use modern `C:\Windows\System32\vulkaninfo.exe --summary`.
- **Keep stock fallback kernels and Windows recovery paths untouched:** Never overwrite stock GRUB entries, OpenCore/EFI partitions, or Boot Camp `BCD`.

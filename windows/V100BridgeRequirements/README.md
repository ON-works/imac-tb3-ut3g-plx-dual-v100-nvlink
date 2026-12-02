# V100BridgeRequirements (`0.1.5.4` Bridge-Only WDM Lower Filter)

Minimal Windows 11 WDM lower filter driver that injects the missing 64-bit prefetchable (`PREF64`) and `MEM32` bridge window requirements during `IRP_MN_FILTER_RESOURCE_REQUIREMENTS` so Windows `pci.sys` allocates full `2 × 32 GiB` BAR1 apertures for Dual Tesla V100 SXM2 (`10de:1df2`) GPUs behind Thunderbolt 3 + PLX PEX8749—with **zero edits** to the official WHQL NVIDIA Data Center `539.41` driver, **zero ACPI patches**, and **zero registry hacks**.

## Verified Scope (`0.1.5.4` Bridge-Only)

- **Matches ONLY the 5 PCIe bridge HWIDs** in [`V100BridgeRequirements.inf`](V100BridgeRequirements.inf):
  - `PCI\VEN_8086&DEV_A114&SUBSYS_72708086&REV_F1` (Host Root Port `00:1c.4`)
  - `PCI\VEN_8086&DEV_1578&SUBSYS_00008086&REV_02` (Alpine Ridge TB3 Upstream `05:00.0`)
  - `PCI\VEN_8086&DEV_15D3&SUBSYS_00008086&REV_02` (Alpine Ridge TB3 Downstream `06:01.0` / `06:04.0`)
  - `PCI\VEN_1B21&DEV_2461` (ADT-Link UT3G / UT4G ASMedia ASM2464PD PCIe bridges)
  - `PCI\VEN_10B5&DEV_8749&SUBSYS_874910B5&REV_CA` (PLX PEX8749 switch bridges)
- **Permanent Guardrail:** Never add endpoint HWIDs (`PCI\VEN_10DE&DEV_1DF2` or `PCI\VEN_8086&DEV_A170`) to the INF. Endpoint matching triggers a 27-device `ACPI\PNP0A08\0` `Event 1020` rebalance cascade and `ID 1011` surprise removals of USB/Bluetooth/Wi-Fi.
- **Tested Driver Pairing:** Official unmodified WHQL NVIDIA Data Center **`539.41`** (`31.0.15.3941`), with `Plx8000_DMA` and `PlxSvc` disabled (`Start=4`).
- **Default Parameters (`0.1.5.4`):** The shipped INF defaults to verified active production parameters (`Mode=1`, `TargetRoleMask=0x3E`, `AllowIrpPathMask=0x02` for `IRP_MN_FILTER_RESOURCE_REQUIREMENTS`). For `UPSTREAM_TB3`, `V100BridgeRequirements.c` explicitly adjusts the pad spec (`0x100b000000 → 0x200b000000`) to preserve upstream bridge headroom. To run observe-only before mutating, set `Mode=0` in the INF or registry before enabling.

## Security Impact & Deployment Boundaries

> [!CAUTION]
> Installing an unsigned/test-signed kernel-mode WDM filter requires enabling Windows **Test Signing** (`bcdedit /set testsigning on`) and trusting a locally generated test certificate in `LocalMachine\Root` and `LocalMachine\TrustedPublisher`. This weakens kernel driver signature enforcement on the machine and may block kernel anti-cheat software. Keep test-signing, certificate trust, installation, and rollback as separate explicit steps.

## Build, Install & Rollback

1. **Discover WDK/SDK toolchain:** `scripts/discover_toolchain.ps1`
2. **Build & locally test-sign:** `scripts/build_and_sign.ps1` (keep `.pfx`/`.cer` keys private and never commit them)
3. **Trust local test cert (separate explicit step):** `scripts/trust_and_testsign.ps1`
4. **Install filter:** `scripts/install_filter.ps1` (see [`TEST_RUNBOOK_TRACK_D.md`](TEST_RUNBOOK_TRACK_D.md))
5. **Rollback / Recovery:** Run `scripts/rollback_filter.ps1` to remove the filter and revert bridge assignments, then optionally disable test-signing (`bcdedit /set testsigning off`) and remove the local test certificate. See [`SAFE_MODE_AND_LINUX_RECOVERY.md`](SAFE_MODE_AND_LINUX_RECOVERY.md) for offline recovery from Windows Safe Mode or Linux.

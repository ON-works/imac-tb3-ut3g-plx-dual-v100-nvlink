#!/usr/bin/env python3
"""
Read-only fail-safe preflight guard and UUID resolver for the Dual-V100
Thunderbolt 3 / PLX PEX8749 stack on Apple iMac18,3.

Strictly read-only:
- Never opens PCI BAR MMIO files (resource0, resource1, ...).
- Never triggers PCI remove, rescan, reset, driver unbind/bind, or setpci.
- Bounds nvidia-smi execution with a strict timeout.
- Validates canonical GPU UUIDs, vendor/device IDs (10de:1df2), nvidia driver
  binding, direct zero-based sysfs BAR indices (0, 1, 3) and bridge window
  indices (13, 14, 15), natural alignment, non-overlap, full PCI ancestry
  containment (00:1c.4 -> 05:00.0 -> 06:01.0|06:04.0 -> ASMedia -> PLX -> GPU),
  and kernel policy activation evidence.
"""
import argparse
import datetime
import json
import os
import re
import subprocess
import sys

CANONICAL_GPUS = {
    "A": os.environ.get("V100_GPU_A_UUID", "GPU-00000000-0000-0000-0000-00000000000a"),
    "B": os.environ.get("V100_GPU_B_UUID", "GPU-00000000-0000-0000-0000-00000000000b"),
}

# Hardware device identifiers verified from live sysfs
EXPECTED_GPU_VENDOR = 0x10DE
EXPECTED_GPU_DEVICE = 0x1DF2  # Tesla PG503-216 (V100-SXM2-32GB on carrier)
EXPECTED_GPU_CLASS_MASK = 0xFFFF00
EXPECTED_GPU_CLASS_VAL = 0x030200  # 3D controller
EXPECTED_GPU_DRIVER = "nvidia"

EXPECTED_CHAIN_IDS = {
    "rp": ("0000:00:1c.4", 0x8086, 0xA114),
    "up": ("0000:05:00.0", 0x8086, 0x1578),
    "hp_allowed": {
        "0000:06:01.0": (0x8086, 0x15D3),
        "0000:06:04.0": (0x8086, 0x15D3),
    },
    "asm_up": (0x1B21, 0x2461),
    "asm_dn": (0x1B21, 0x2461),
    "plx_up": (0x10B5, 0x8749),
    "plx_dn": (0x10B5, 0x8749),
}

# Zero-based sysfs resource row indices derived from include/linux/pci.h
# on Linux 6.8 with CONFIG_PCI_IOV=y:
#   0..5  : PCI_STD_RESOURCES (6 standard BAR slots)
#   6     : PCI_ROM_RESOURCE
#   7..12 : PCI_IOV_RESOURCES (6 SR-IOV BAR slots)
#   13..16: PCI_BRIDGE_RESOURCES (IO=13, MEM=14, PREF_MEM=15, CB_MEM_1=16)
PCI_STD_BAR0_INDEX = 0
PCI_STD_BAR1_INDEX = 1
PCI_STD_BAR2_INDEX = 2  # Upper 32 bits of 64-bit BAR1; must be 0 0 0 in sysfs
PCI_STD_BAR3_INDEX = 3
PCI_STD_BAR4_INDEX = 4  # Upper 32 bits of 64-bit BAR3; must be 0 0 0 in sysfs
PCI_STD_BAR5_INDEX = 5
PCI_ROM_RESOURCE_INDEX = 6
PCI_BRIDGE_IO_WINDOW_INDEX = 13
PCI_BRIDGE_MEM_WINDOW_INDEX = 14
PCI_BRIDGE_PREF_MEM_WINDOW_INDEX = 15

# Linux include/linux/ioport.h resource flags
IORESOURCE_IO = 0x00000100
IORESOURCE_MEM = 0x00000200
IORESOURCE_PREFETCH = 0x00002000
IORESOURCE_MEM_64 = 0x00100000
IORESOURCE_DISABLED = 0x10000000
IORESOURCE_UNSET = 0x20000000

# Required sizes
GPU_BAR0_SIZE = 16 * 1024 * 1024          # 16 MiB
GPU_BAR1_SIZE = 32 * 1024 * 1024 * 1024   # 32 GiB
GPU_BAR3_SIZE = 32 * 1024 * 1024          # 32 MiB
MIN_ENCLOSURE_PREF_SIZE = 96 * 1024 * 1024 * 1024  # 96 GiB
MIN_ENCLOSURE_MEM_SIZE = 40 * 1024 * 1024          # 40 MiB
MIN_DEMAND1_HP_PREF_SIZE = 128 * 1024 * 1024 * 1024  # 128 GiB on 6.8.12-v100demand1
MIN_EITHER_HP_MEM_SIZE = 48 * 1024 * 1024          # 48 MiB on prepared dual ports

BDF_RE = re.compile(r"^([0-9a-fA-F]{4,8}):([0-9a-fA-F]{2}):([0-9a-fA-F]{2})\.([0-7])$")


class PreflightError(Exception):
    pass


def normalize_pci_bdf(raw_bus_id: str) -> str:
    """
    Normalize PCI BDF string without truncating non-zero upper domain bits.
    NVML / nvidia-smi formats domain as 8 hex digits (e.g. 00000000:0D:00.0).
    If upper 16 bits of a 32-bit domain are zero, canonical Linux sysfs uses
    4 hex digits (0000:0d:00.0); if non-zero, all significant hex digits are kept.
    """
    s = raw_bus_id.strip()
    m = BDF_RE.match(s)
    if not m:
        raise PreflightError(f"Malformed PCI BDF '{raw_bus_id}'")
    dom_str, bus_str, dev_str, fn_str = m.groups()
    dom_val = int(dom_str, 16)
    if dom_val > 0xFFFF:
        dom_norm = f"{dom_val:x}"
    else:
        dom_norm = f"{dom_val:04x}"
    return f"{dom_norm}:{bus_str.lower()}:{dev_str.lower()}.{fn_str}"


def query_live_gpus(smi_csv_file: str | None = None, timeout_s: float = 10.0) -> dict:
    if smi_csv_file:
        try:
            with open(smi_csv_file, "r", encoding="utf-8") as f:
                out = f.read()
        except OSError as exc:
            raise PreflightError(f"Failed to read smi_csv_file '{smi_csv_file}': {exc}") from exc
    else:
        cmd = [
            "nvidia-smi",
            "--query-gpu=index,uuid,pci.bus_id,name",
            "--format=csv,noheader,nounits",
        ]
        try:
            out = subprocess.check_output(
                cmd, text=True, stderr=subprocess.STDOUT, timeout=timeout_s
            )
        except subprocess.TimeoutExpired as exc:
            raise PreflightError(
                f"nvidia-smi timed out after {timeout_s:.1f}s (GPU or PCIe link may be wedged)"
            ) from exc
        except Exception as exc:
            raise PreflightError(f"Failed to query nvidia-smi: {exc}") from exc

    discovered = {}
    for raw in out.strip().splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = [p.strip() for p in line.split(",")]
        if len(parts) < 4:
            raise PreflightError(f"Unexpected nvidia-smi output line: '{line}'")
        idx_str, uuid, bus_id, name = parts[:4]
        try:
            idx = int(idx_str)
        except ValueError as exc:
            raise PreflightError(f"Invalid GPU index '{idx_str}' in nvidia-smi output") from exc
        if uuid in discovered:
            raise PreflightError(f"Duplicate GPU UUID reported by nvidia-smi: {uuid}")
        bdf_norm = normalize_pci_bdf(bus_id)
        discovered[uuid] = {
            "uuid": uuid,
            "pci_bus_id_raw": bus_id,
            "pci_bdf": bdf_norm,
            "host_nvml_index": idx,
            "name": name,
        }
    return discovered


def read_hex_file(path: str) -> int:
    try:
        with open(path, "r", encoding="utf-8") as f:
            return int(f.read().strip(), 16)
    except Exception as exc:
        raise PreflightError(f"Failed reading hex attribute {path}: {exc}") from exc


def parse_sysfs_resource_file(path: str) -> list[dict]:
    """
    Parse /sys/bus/pci/devices/<bdf>/resource without opening any resourceN MMIO file.
    Preserves disabled/unimplemented rows (0 0 0) with enabled=False, size=0.
    Flags residual-value disabled entries explicitly.
    """
    try:
        with open(path, "r", encoding="utf-8") as f:
            lines = [ln.strip() for ln in f.read().splitlines() if ln.strip()]
    except Exception as exc:
        raise PreflightError(f"Failed reading resource file {path}: {exc}") from exc

    rows = []
    for idx, line in enumerate(lines):
        parts = line.split()
        if len(parts) < 3:
            raise PreflightError(f"Malformed resource row {idx} in {path}: '{line}'")
        start = int(parts[0], 16)
        end = int(parts[1], 16)
        flags = int(parts[2], 16)

        if start == 0 and end == 0 and flags == 0:
            rows.append({
                "index": idx,
                "start": 0,
                "end": 0,
                "flags": 0,
                "size": 0,
                "enabled": False,
                "residual_disabled": False,
            })
            continue

        is_disabled = (
            (flags & (IORESOURCE_MEM | IORESOURCE_IO)) == 0
            or bool(flags & (IORESOURCE_DISABLED | IORESOURCE_UNSET))
            or end < start
        )
        if is_disabled:
            rows.append({
                "index": idx,
                "start": start,
                "end": end,
                "flags": flags,
                "size": 0,
                "enabled": False,
                "residual_disabled": (start != 0 or end != 0),
            })
            continue

        size = end - start + 1
        rows.append({
            "index": idx,
            "start": start,
            "end": end,
            "flags": flags,
            "size": size,
            "enabled": True,
            "residual_disabled": False,
        })
    return rows


def check_interval_contained(child: dict, parent: dict, child_desc: str, parent_desc: str):
    if not child["enabled"]:
        raise PreflightError(f"{child_desc} is disabled/unassigned (raw={child})")
    if not parent["enabled"]:
        raise PreflightError(
            f"{parent_desc} is disabled/unassigned while hosting {child_desc}"
        )
    if child["start"] < parent["start"] or child["end"] > parent["end"]:
        raise PreflightError(
            f"{child_desc} [{child['start']:#x}-{child['end']:#x}] is NOT contained inside "
            f"{parent_desc} [{parent['start']:#x}-{parent['end']:#x}]"
        )


def check_intervals_disjoint(a: dict, b: dict, a_desc: str, b_desc: str):
    if not a["enabled"] or not b["enabled"]:
        return
    if not (a["end"] < b["start"] or b["end"] < a["start"]):
        raise PreflightError(
            f"Resource overlap detected between {a_desc} [{a['start']:#x}-{a['end']:#x}] "
            f"and {b_desc} [{b['start']:#x}-{b['end']:#x}]"
        )


def validate_natural_alignment(res: dict, expected_size: int, desc: str):
    if not res["enabled"]:
        if res.get("residual_disabled"):
            raise PreflightError(
                f"{desc} is disabled/unset with residual values "
                f"(start={res['start']:#x} end={res['end']:#x} flags={res['flags']:#x})"
            )
        raise PreflightError(f"{desc} is unassigned/disabled")
    if res["size"] != expected_size:
        raise PreflightError(
            f"{desc} size mismatch: got {res['size']:#x}, expected {expected_size:#x}"
        )
    if res["start"] == 0 or (res["start"] % expected_size) != 0:
        raise PreflightError(
            f"{desc} [{res['start']:#x}-{res['end']:#x}] is not naturally aligned to {expected_size:#x}"
        )


def parse_kernel_cmdline(cmdline_text: str) -> dict:
    """
    Evaluate v100_tb_* parameters using Linux kernel __setup order (last token wins),
    recording any malformed or duplicate tokens for diagnostics.
    """
    tokens = cmdline_text.strip().split()
    pref128_val = False
    pref128_seen = 0
    mode_val = "off"
    mode_seen = 0
    dist_val = "stock"
    dist_seen = 0
    warnings = []

    bool_true = {"1", "y", "yes", "true", "on"}
    bool_false = {"0", "n", "no", "false", "off"}

    for tok in tokens:
        if tok == "v100_tb_pref128":
            pref128_seen += 1
            pref128_val = True
            if mode_seen == 0:
                mode_val = "pref128"
        elif tok.startswith("v100_tb_pref128="):
            pref128_seen += 1
            v = tok.split("=", 1)[1].lower()
            if v in bool_true:
                pref128_val = True
                if mode_seen == 0:
                    mode_val = "pref128"
            elif v in bool_false:
                pref128_val = False
                if mode_seen == 0:
                    mode_val = "off"
            else:
                warnings.append(f"Invalid v100_tb_pref128 value '{v}'")
                pref128_val = False
                if mode_seen == 0:
                    mode_val = "off"
        elif tok == "v100_tb_mode" or tok.startswith("v100_tb_mode="):
            mode_seen += 1
            v = tok.split("=", 1)[1].lower() if "=" in tok else ""
            if v in ("off", "pref128", "either"):
                mode_val = v
            else:
                warnings.append(f"Invalid v100_tb_mode value '{v}', falling back to off")
                mode_val = "off"
        elif tok == "v100_tb_distribution" or tok.startswith("v100_tb_distribution="):
            dist_seen += 1
            v = tok.split("=", 1)[1].lower() if "=" in tok else ""
            if v in ("stock", "demand"):
                dist_val = v
            else:
                warnings.append(
                    f"Invalid v100_tb_distribution value '{v}', falling back to stock"
                )
                dist_val = "stock"

    if pref128_seen > 1:
        warnings.append(f"Duplicate v100_tb_pref128 tokens ({pref128_seen})")
    if mode_seen > 1:
        warnings.append(f"Duplicate v100_tb_mode tokens ({mode_seen})")
    if dist_seen > 1:
        warnings.append(f"Duplicate v100_tb_distribution tokens ({dist_seen})")

    return {
        "pref128_effective": pref128_val,
        "mode_effective": mode_val,
        "distribution_effective": dist_val,
        "warnings": warnings,
    }


def parse_kernel_status_file(path: str) -> dict | None:
    if not path or not os.path.exists(path):
        return None
    data = {}
    try:
        with open(path, "r", encoding="utf-8") as f:
            for line in f.read().splitlines():
                s = line.strip()
                if not s or "=" not in s:
                    continue
                k, v = s.split("=", 1)
                data[k.strip()] = v.strip()
    except Exception as exc:
        raise PreflightError(f"Failed reading kernel status file {path}: {exc}") from exc
    return data


def inspect_bridge(sysfs_root: str, bdf: str, expected_vendor: int, expected_device: int, role: str) -> dict:
    dev_dir = os.path.join(sysfs_root, "bus", "pci", "devices", bdf)
    if not os.path.exists(dev_dir):
        raise PreflightError(f"Bridge {role} ({bdf}) missing from {dev_dir}")
    vendor = read_hex_file(os.path.join(dev_dir, "vendor"))
    device = read_hex_file(os.path.join(dev_dir, "device"))
    if (vendor, device) != (expected_vendor, expected_device):
        raise PreflightError(
            f"Bridge {role} ({bdf}) ID mismatch: got {vendor:#06x}:{device:#06x}, "
            f"expected {expected_vendor:#06x}:{expected_device:#06x}"
        )
    rows = parse_sysfs_resource_file(os.path.join(dev_dir, "resource"))
    if len(rows) <= PCI_BRIDGE_PREF_MEM_WINDOW_INDEX:
        raise PreflightError(
            f"Bridge {role} ({bdf}) resource file has only {len(rows)} rows; "
            f"expected at least {PCI_BRIDGE_PREF_MEM_WINDOW_INDEX + 1}"
        )
    mem_win = rows[PCI_BRIDGE_MEM_WINDOW_INDEX]
    pref_win = rows[PCI_BRIDGE_PREF_MEM_WINDOW_INDEX]
    if mem_win.get("residual_disabled"):
        raise PreflightError(f"Bridge {role} ({bdf}) MEM window (index 14) has residual disabled values")
    if pref_win.get("residual_disabled"):
        raise PreflightError(f"Bridge {role} ({bdf}) PREF window (index 15) has residual disabled values")
    if mem_win["enabled"]:
        if (mem_win["flags"] & IORESOURCE_MEM) == 0 or (mem_win["flags"] & IORESOURCE_PREFETCH) != 0:
            raise PreflightError(
                f"Bridge {role} ({bdf}) index {PCI_BRIDGE_MEM_WINDOW_INDEX} has unexpected MEM flags {mem_win['flags']:#x}"
            )
    if pref_win["enabled"]:
        req_pref = IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64
        if (pref_win["flags"] & req_pref) != req_pref:
            raise PreflightError(
                f"Bridge {role} ({bdf}) index {PCI_BRIDGE_PREF_MEM_WINDOW_INDEX} lacks 64-bit PREF flags ({pref_win['flags']:#x})"
            )
    return {
        "bdf": bdf,
        "role": role,
        "vendor": f"{vendor:#06x}",
        "device": f"{device:#06x}",
        "bar0": rows[PCI_STD_BAR0_INDEX],
        "io_window": rows[PCI_BRIDGE_IO_WINDOW_INDEX],
        "mem_window": mem_win,
        "pref_window": pref_win,
    }


def validate_gpu_and_ancestry(sysfs_root: str, slot: str, gpu_info: dict) -> dict:
    bdf = gpu_info["pci_bdf"]
    dev_link = os.path.join(sysfs_root, "bus", "pci", "devices", bdf)
    if not os.path.exists(dev_link):
        raise PreflightError(f"GPU_{slot} ({bdf}) sysfs node missing at {dev_link}")

    real_path = os.path.realpath(dev_link)
    chain = [
        normalize_pci_bdf(part)
        for part in real_path.split(os.sep)
        if BDF_RE.match(part)
    ]
    if len(chain) != 8 or chain[-1] != bdf:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) unexpected PCI ancestry depth/path: {chain} (from {real_path})"
        )

    rp_bdf, up_bdf, hp_bdf, asm_up_bdf, asm_dn_bdf, plx_up_bdf, plx_dn_bdf, endpoint_bdf = chain

    if rp_bdf != EXPECTED_CHAIN_IDS["rp"][0]:
        raise PreflightError(f"GPU_{slot} root port is {rp_bdf}, expected {EXPECTED_CHAIN_IDS['rp'][0]}")
    if up_bdf != EXPECTED_CHAIN_IDS["up"][0]:
        raise PreflightError(f"GPU_{slot} upstream port is {up_bdf}, expected {EXPECTED_CHAIN_IDS['up'][0]}")
    if hp_bdf not in EXPECTED_CHAIN_IDS["hp_allowed"]:
        raise PreflightError(
            f"GPU_{slot} host hotplug port {hp_bdf} is not an allowed Alpine Ridge external port "
            f"({sorted(EXPECTED_CHAIN_IDS['hp_allowed'].keys())})"
        )

    # Validate GPU vendor, device, class, driver
    vendor = read_hex_file(os.path.join(dev_link, "vendor"))
    device = read_hex_file(os.path.join(dev_link, "device"))
    dev_class = read_hex_file(os.path.join(dev_link, "class"))
    if (vendor, device) != (EXPECTED_GPU_VENDOR, EXPECTED_GPU_DEVICE):
        raise PreflightError(
            f"GPU_{slot} ({bdf}) PCI ID mismatch: got {vendor:#06x}:{device:#06x}, "
            f"expected {EXPECTED_GPU_VENDOR:#06x}:{EXPECTED_GPU_DEVICE:#06x}"
        )
    if (dev_class & EXPECTED_GPU_CLASS_MASK) != EXPECTED_GPU_CLASS_VAL:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) PCI class mismatch: got {dev_class:#08x}, expected {EXPECTED_GPU_CLASS_VAL:#08x}"
        )

    drv_link = os.path.join(dev_link, "driver")
    if not os.path.islink(drv_link):
        raise PreflightError(f"GPU_{slot} ({bdf}) has no bound kernel driver (expected '{EXPECTED_GPU_DRIVER}')")
    drv_name = os.path.basename(os.path.realpath(drv_link))
    if drv_name != EXPECTED_GPU_DRIVER:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) bound to driver '{drv_name}', expected '{EXPECTED_GPU_DRIVER}'"
        )

    # Validate GPU standard BARs at direct indices 0, 1, 3 (and 64-bit upper slots 2, 4)
    rows = parse_sysfs_resource_file(os.path.join(dev_link, "resource"))
    if len(rows) <= PCI_STD_BAR5_INDEX:
        raise PreflightError(f"GPU_{slot} ({bdf}) resource file has only {len(rows)} rows")

    bar0 = rows[PCI_STD_BAR0_INDEX]
    bar1 = rows[PCI_STD_BAR1_INDEX]
    bar2 = rows[PCI_STD_BAR2_INDEX]
    bar3 = rows[PCI_STD_BAR3_INDEX]
    bar4 = rows[PCI_STD_BAR4_INDEX]

    validate_natural_alignment(bar0, GPU_BAR0_SIZE, f"GPU_{slot} ({bdf}) BAR0 (index 0)")
    if (bar0["flags"] & IORESOURCE_MEM) == 0 or (bar0["flags"] & IORESOURCE_PREFETCH) != 0:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) BAR0 (index 0) must be non-prefetchable MEM (flags={bar0['flags']:#x})"
        )

    validate_natural_alignment(bar1, GPU_BAR1_SIZE, f"GPU_{slot} ({bdf}) BAR1 (index 1)")
    req_pref64 = IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64
    if (bar1["flags"] & req_pref64) != req_pref64:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) BAR1 (index 1) must be 64-bit prefetchable MEM (flags={bar1['flags']:#x})"
        )
    if bar2["enabled"] or bar2["start"] != 0 or bar2["end"] != 0 or bar2["flags"] != 0:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) BAR2 slot (index 2, upper half of 64-bit BAR1) must be 0 0 0, got {bar2}"
        )

    validate_natural_alignment(bar3, GPU_BAR3_SIZE, f"GPU_{slot} ({bdf}) BAR3 (index 3)")
    if (bar3["flags"] & req_pref64) != req_pref64:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) BAR3 (index 3) must be 64-bit prefetchable MEM (flags={bar3['flags']:#x})"
        )
    if bar4["enabled"] or bar4["start"] != 0 or bar4["end"] != 0 or bar4["flags"] != 0:
        raise PreflightError(
            f"GPU_{slot} ({bdf}) BAR4 slot (index 4, upper half of 64-bit BAR3) must be 0 0 0, got {bar4}"
        )

    check_intervals_disjoint(
        bar1, bar3, f"GPU_{slot} BAR1", f"GPU_{slot} BAR3"
    )

    # Inspect every ancestor bridge and verify hierarchical containment
    hp_vid, hp_did = EXPECTED_CHAIN_IDS["hp_allowed"][hp_bdf]
    bridges = [
        inspect_bridge(sysfs_root, rp_bdf, EXPECTED_CHAIN_IDS["rp"][1], EXPECTED_CHAIN_IDS["rp"][2], "rp"),
        inspect_bridge(sysfs_root, up_bdf, EXPECTED_CHAIN_IDS["up"][1], EXPECTED_CHAIN_IDS["up"][2], "up"),
        inspect_bridge(sysfs_root, hp_bdf, hp_vid, hp_did, "hp"),
        inspect_bridge(sysfs_root, asm_up_bdf, *EXPECTED_CHAIN_IDS["asm_up"], "asm_up"),
        inspect_bridge(sysfs_root, asm_dn_bdf, *EXPECTED_CHAIN_IDS["asm_dn"], "asm_dn"),
        inspect_bridge(sysfs_root, plx_up_bdf, *EXPECTED_CHAIN_IDS["plx_up"], "plx_up"),
        inspect_bridge(sysfs_root, plx_dn_bdf, *EXPECTED_CHAIN_IDS["plx_dn"], "plx_dn"),
    ]

    for parent_b, child_b in zip(bridges[:-1], bridges[1:]):
        check_interval_contained(
            child_b["mem_window"],
            parent_b["mem_window"],
            f"{child_b['role']} ({child_b['bdf']}) MEM window (index 14)",
            f"{parent_b['role']} ({parent_b['bdf']}) MEM window (index 14)",
        )
        check_interval_contained(
            child_b["pref_window"],
            parent_b["pref_window"],
            f"{child_b['role']} ({child_b['bdf']}) PREF window (index 15)",
            f"{parent_b['role']} ({parent_b['bdf']}) PREF window (index 15)",
        )

    # PLX upstream switch (0b:00.0) also has a 256 KiB BAR0 at index 0:
    # verify it is contained in asm_dn MEM window and disjoint from plx_up MEM window
    plx_up_b = bridges[5]
    asm_dn_b = bridges[4]
    if plx_up_b["bar0"]["enabled"]:
        check_interval_contained(
            plx_up_b["bar0"],
            asm_dn_b["mem_window"],
            f"plx_up ({plx_up_bdf}) BAR0 (index 0)",
            f"asm_dn ({asm_dn_bdf}) MEM window (index 14)",
        )
        check_intervals_disjoint(
            plx_up_b["bar0"],
            plx_up_b["mem_window"],
            f"plx_up ({plx_up_bdf}) BAR0 (index 0)",
            f"plx_up ({plx_up_bdf}) MEM window (index 14)",
        )

    plx_dn_b = bridges[6]
    check_interval_contained(
        bar0,
        plx_dn_b["mem_window"],
        f"GPU_{slot} ({bdf}) BAR0 (index 0)",
        f"plx_dn ({plx_dn_bdf}) MEM window (index 14)",
    )
    check_interval_contained(
        bar1,
        plx_dn_b["pref_window"],
        f"GPU_{slot} ({bdf}) BAR1 (index 1)",
        f"plx_dn ({plx_dn_bdf}) PREF window (index 15)",
    )
    check_interval_contained(
        bar3,
        plx_dn_b["pref_window"],
        f"GPU_{slot} ({bdf}) BAR3 (index 3)",
        f"plx_dn ({plx_dn_bdf}) PREF window (index 15)",
    )

    hp_b = bridges[2]
    if hp_b["pref_window"]["size"] < MIN_ENCLOSURE_PREF_SIZE:
        raise PreflightError(
            f"Host hotplug port {hp_bdf} PREF window size {hp_b['pref_window']['size']:#x} "
            f"< required {MIN_ENCLOSURE_PREF_SIZE:#x}"
        )
    if hp_b["mem_window"]["size"] < MIN_ENCLOSURE_MEM_SIZE:
        raise PreflightError(
            f"Host hotplug port {hp_bdf} MEM window size {hp_b['mem_window']['size']:#x} "
            f"< required {MIN_ENCLOSURE_MEM_SIZE:#x}"
        )

    return {
        "slot": f"GPU_{slot}",
        "uuid": gpu_info["uuid"],
        "pci_bdf": bdf,
        "pci_bus_id_raw": gpu_info["pci_bus_id_raw"],
        "host_nvml_index": gpu_info["host_nvml_index"],
        "name": gpu_info["name"],
        "vendor": f"{vendor:#06x}",
        "device": f"{device:#06x}",
        "driver": drv_name,
        "ancestry": chain,
        "host_hp_port": hp_bdf,
        "plx_dn_port": plx_dn_bdf,
        "bars": {
            "bar0": bar0,
            "bar1": bar1,
            "bar3": bar3,
        },
        "bridges": {b["role"]: b for b in bridges},
    }


def verify_kernel_and_port_policy(
    sysfs_root: str,
    uname_r: str,
    cmdline_info: dict,
    kernel_status: dict | None,
    active_hp_port: str,
) -> dict:
    """
    Verify that the running kernel is a known supported implementation and that
    both kernel activation evidence and actual bridge window assignments back
    the active Thunderbolt host port.
    """
    hp01 = inspect_bridge(sysfs_root, "0000:06:01.0", 0x8086, 0x15D3, "hp_06_01")
    hp04 = inspect_bridge(sysfs_root, "0000:06:04.0", 0x8086, 0x15D3, "hp_06_04")
    up_b = inspect_bridge(sysfs_root, "0000:05:00.0", 0x8086, 0x1578, "up_05_00")

    # Path 1: Kernel exposes runtime /sys/kernel/v100_tb/status
    if kernel_status is not None:
        state = kernel_status.get("state", "")
        mode = kernel_status.get("mode", "")
        dist = kernel_status.get("dist_policy", "")
        active_ports = [
            p.strip() for p in kernel_status.get("active_ports", "").split(",") if p.strip()
        ]
        if state != "active" or dist != "demand":
            raise PreflightError(
                f"Kernel runtime status is not active demand mode: state='{state}', dist_policy='{dist}'"
            )
        if active_hp_port not in active_ports:
            raise PreflightError(
                f"Enclosure is on host port {active_hp_port}, which is not in kernel active_ports={active_ports}"
            )
        if mode == "either":
            for port_b, port_name in ((hp01, "0000:06:01.0"), (hp04, "0000:06:04.0")):
                if port_name not in active_ports:
                    raise PreflightError(
                        f"Kernel mode=either but {port_name} missing from active_ports={active_ports}"
                    )
                if port_b["pref_window"]["size"] < MIN_ENCLOSURE_PREF_SIZE:
                    raise PreflightError(
                        f"Kernel mode=either but {port_name} PREF window is only {port_b['pref_window']['size']:#x}"
                    )
                if port_b["mem_window"]["size"] < MIN_EITHER_HP_MEM_SIZE:
                    raise PreflightError(
                        f"Kernel mode=either but {port_name} MEM window is only {port_b['mem_window']['size']:#x}"
                    )
                check_interval_contained(
                    port_b["pref_window"], up_b["pref_window"],
                    f"{port_name} PREF", "0000:05:00.0 PREF"
                )
                check_interval_contained(
                    port_b["mem_window"], up_b["mem_window"],
                    f"{port_name} MEM", "0000:05:00.0 MEM"
                )
            check_intervals_disjoint(
                hp01["pref_window"], hp04["pref_window"],
                "0000:06:01.0 PREF", "0000:06:04.0 PREF"
            )
            check_intervals_disjoint(
                hp01["mem_window"], hp04["mem_window"],
                "0000:06:01.0 MEM", "0000:06:04.0 MEM"
            )
        elif mode == "pref128":
            if active_hp_port != "0000:06:01.0":
                raise PreflightError(
                    f"Kernel mode=pref128 only supports 0000:06:01.0, but GPUs are behind {active_hp_port}"
                )
        else:
            raise PreflightError(f"Unsupported kernel runtime mode='{mode}'")

        return {
            "policy_source": "sysfs_status",
            "kernel_release": uname_r,
            "mode": mode,
            "state": state,
            "dist_policy": dist,
            "active_ports": active_ports,
        }

    # Path 2: Proven baseline kernel 6.8.12-v100demand1 (single-port 0000:06:01.0 only)
    if uname_r == "6.8.12-v100demand1":
        if not cmdline_info["pref128_effective"] or cmdline_info["distribution_effective"] != "demand":
            raise PreflightError(
                f"Kernel 6.8.12-v100demand1 booted without active demand1 parameters: {cmdline_info}"
            )
        if active_hp_port != "0000:06:01.0":
            raise PreflightError(
                f"Kernel 6.8.12-v100demand1 only supports host port 0000:06:01.0, "
                f"but GPUs are attached to {active_hp_port}"
            )
        if hp01["pref_window"]["size"] < MIN_DEMAND1_HP_PREF_SIZE:
            raise PreflightError(
                f"0000:06:01.0 PREF window size {hp01['pref_window']['size']:#x} "
                f"< expected {MIN_DEMAND1_HP_PREF_SIZE:#x} on 6.8.12-v100demand1"
            )
        if hp01["mem_window"]["size"] < MIN_ENCLOSURE_MEM_SIZE:
            raise PreflightError(
                f"0000:06:01.0 MEM window size {hp01['mem_window']['size']:#x} "
                f"< expected {MIN_ENCLOSURE_MEM_SIZE:#x} on 6.8.12-v100demand1"
            )
        return {
            "policy_source": "verified_demand1_baseline",
            "kernel_release": uname_r,
            "mode": "pref128",
            "state": "active",
            "dist_policy": "demand",
            "active_ports": ["0000:06:01.0"],
        }

    raise PreflightError(
        f"Unsupported kernel '{uname_r}' without /sys/kernel/v100_tb/status activation evidence"
    )


def run_preflight(
    select: str = "AB",
    sysfs_root: str = "/sys",
    proc_cmdline_path: str = "/proc/cmdline",
    uname_r_override: str | None = None,
    smi_csv_file: str | None = None,
    kernel_status_file: str | None = None,
    smi_timeout_s: float = 10.0,
) -> dict:
    uname_r = uname_r_override.strip() if uname_r_override else os.uname().release
    try:
        with open(proc_cmdline_path, "r", encoding="utf-8") as f:
            cmdline_raw = f.read().strip()
    except Exception as exc:
        raise PreflightError(f"Failed to read {proc_cmdline_path}: {exc}") from exc

    cmdline_info = parse_kernel_cmdline(cmdline_raw)
    status_path = (
        kernel_status_file
        if kernel_status_file is not None
        else os.path.join(sysfs_root, "kernel", "v100_tb", "status")
    )
    kernel_status = parse_kernel_status_file(status_path)

    live = query_live_gpus(smi_csv_file=smi_csv_file, timeout_s=smi_timeout_s)
    for label, expected_uuid in CANONICAL_GPUS.items():
        if expected_uuid not in live:
            raise PreflightError(
                f"Canonical GPU_{label} ({expected_uuid}) is MISSING from nvidia-smi! "
                f"Discovered UUIDs: {list(live.keys())}"
            )

    validated = {}
    for label in ("A", "B"):
        u = CANONICAL_GPUS[label]
        validated[label] = validate_gpu_and_ancestry(sysfs_root, label, live[u])

    # Cross-GPU enclosure & non-overlap checks across A and B
    ga = validated["A"]
    gb = validated["B"]
    if ga["pci_bdf"] == gb["pci_bdf"]:
        raise PreflightError(f"GPU_A and GPU_B resolved to identical PCI BDF {ga['pci_bdf']}")
    if ga["ancestry"][:6] != gb["ancestry"][:6]:
        raise PreflightError(
            f"GPU_A and GPU_B do not share the same host/ASMedia/PLX-upstream path: "
            f"A={ga['ancestry'][:6]} vs B={gb['ancestry'][:6]}"
        )
    if ga["plx_dn_port"] == gb["plx_dn_port"]:
        raise PreflightError(
            f"GPU_A and GPU_B share identical PLX downstream port {ga['plx_dn_port']}"
        )

    check_intervals_disjoint(
        ga["bridges"]["plx_dn"]["mem_window"],
        gb["bridges"]["plx_dn"]["mem_window"],
        f"GPU_A plx_dn ({ga['plx_dn_port']}) MEM window",
        f"GPU_B plx_dn ({gb['plx_dn_port']}) MEM window",
    )
    check_intervals_disjoint(
        ga["bridges"]["plx_dn"]["pref_window"],
        gb["bridges"]["plx_dn"]["pref_window"],
        f"GPU_A plx_dn ({ga['plx_dn_port']}) PREF window",
        f"GPU_B plx_dn ({gb['plx_dn_port']}) PREF window",
    )
    for bname in ("bar0", "bar1", "bar3"):
        check_intervals_disjoint(
            ga["bars"][bname],
            gb["bars"][bname],
            f"GPU_A {bname}",
            f"GPU_B {bname}",
        )

    kernel_policy = verify_kernel_and_port_policy(
        sysfs_root=sysfs_root,
        uname_r=uname_r,
        cmdline_info=cmdline_info,
        kernel_status=kernel_status,
        active_hp_port=ga["host_hp_port"],
    )

    selected_slots = list(select)
    mapping = []
    uuid_list = []
    idx_list = []
    for local_ordinal, slot in enumerate(selected_slots):
        v = validated[slot]
        entry = {
            "slot": v["slot"],
            "process_local_cuda_ordinal": local_ordinal,
            "uuid": v["uuid"],
            "pci_bdf": v["pci_bdf"],
            "pci_bus_id_raw": v["pci_bus_id_raw"],
            "host_nvml_index": v["host_nvml_index"],
            "name": v["name"],
            "vendor": v["vendor"],
            "device": v["device"],
            "driver": v["driver"],
            "host_hp_port": v["host_hp_port"],
            "plx_dn_port": v["plx_dn_port"],
            "ancestry": v["ancestry"],
            "bars": v["bars"],
        }
        mapping.append(entry)
        uuid_list.append(v["uuid"])
        idx_list.append(str(v["host_nvml_index"]))

    return {
        "timestamp": datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(),
        "preflight_passed": True,
        "note": "Launch-time topology and BAR preflight passed (does not protect against runtime hot-unplug).",
        "selection": select,
        "CUDA_VISIBLE_DEVICES": ",".join(uuid_list),
        "host_nvml_indices_csv": ",".join(idx_list),
        "kernel_policy": kernel_policy,
        "cmdline": cmdline_info,
        "selected_gpus": mapping,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Validate V100 PCIe/BAR state and resolve UUIDs.")
    ap.add_argument(
        "--select",
        default="AB",
        choices=["A", "B", "AB", "BA"],
        help="Which canonical GPU(s) to select and in what order (default: AB)",
    )
    ap.add_argument(
        "--format",
        default="json",
        choices=["json", "csv", "ids", "env"],
        help="Output format: json, csv (UUIDs for CUDA_VISIBLE_DEVICES), ids (NVML indices), or env",
    )
    ap.add_argument("--check-only", action="store_true", help="Validate and exit 0 with no stdout")
    ap.add_argument(
        "--diagnostic-only",
        action="store_true",
        help="Print structured diagnostic JSON on failure and exit 2 (never used for launching)",
    )
    ap.add_argument("--record-out", default=None, help="Optional path to save full JSON mapping record")
    ap.add_argument("--smi-timeout", type=float, default=10.0)
    # Fixture test overrides
    ap.add_argument("--sysfs-root", default="/sys", help=argparse.SUPPRESS)
    ap.add_argument("--proc-cmdline", default="/proc/cmdline", help=argparse.SUPPRESS)
    ap.add_argument("--uname-r", default=None, help=argparse.SUPPRESS)
    ap.add_argument("--smi-csv-file", default=None, help=argparse.SUPPRESS)
    ap.add_argument("--kernel-status-file", default=None, help=argparse.SUPPRESS)
    args = ap.parse_args()

    try:
        payload = run_preflight(
            select=args.select,
            sysfs_root=args.sysfs_root,
            proc_cmdline_path=args.proc_cmdline,
            uname_r_override=args.uname_r,
            smi_csv_file=args.smi_csv_file,
            kernel_status_file=args.kernel_status_file,
            smi_timeout_s=args.smi_timeout,
        )
    except PreflightError as exc:
        if args.diagnostic_only:
            diag = {
                "preflight_passed": False,
                "error": str(exc),
            }
            print(json.dumps(diag, indent=2))
            return 2
        print(f"ERROR [v100-preflight]: {exc}", file=sys.stderr)
        return 1

    if args.cmdline if hasattr(args, "cmdline") else False:
        pass
    for w in payload["cmdline"]["warnings"]:
        print(f"WARNING [v100-preflight]: {w}", file=sys.stderr)

    if args.record_out:
        with open(args.record_out, "w", encoding="utf-8") as f:
            json.dump(payload, f, indent=2)

    if args.check_only:
        return 0
    if args.format == "csv":
        print(payload["CUDA_VISIBLE_DEVICES"])
    elif args.format == "ids":
        print(payload["host_nvml_indices_csv"])
    elif args.format == "env":
        print(f"export CUDA_VISIBLE_DEVICES='{payload['CUDA_VISIBLE_DEVICES']}'")
        for m in payload["selected_gpus"]:
            print(
                f"# {m['slot']}: ordinal={m['process_local_cuda_ordinal']} "
                f"uuid={m['uuid']} bdf={m['pci_bdf']} hp={m['host_hp_port']}"
            )
    else:
        print(json.dumps(payload, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())

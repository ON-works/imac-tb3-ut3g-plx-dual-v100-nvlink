#!/usr/bin/env bash
# Observational state collector for NVIDIA 580 + V100 validation on 6.8.12-v100demand1.
# NOTE: Querying NVIDIA management interfaces (nvidia-smi) is observational rather than
# strictly side-effect-free, as it can wake or initialize GPU state. Use --no-smi for
# pure sysfs/kernel snapshots, or omit --no-smi to record pre-SMI sysfs state, log the
# exact timestamp of the first nvidia-smi invocation, and re-sample sysfs state after.

set -euo pipefail

LABEL="snapshot"
BASELINE_DIR=""
NO_SMI=0
OUT_DIR=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --label)
            LABEL="$2"
            shift 2
            ;;
        --baseline-dir)
            BASELINE_DIR="$2"
            shift 2
            ;;
        --no-smi)
            NO_SMI=1
            shift
            ;;
        --out-dir)
            OUT_DIR="$2"
            shift 2
            ;;
        *)
            echo "Unknown argument: $1" >&2
            echo "Usage: $0 [--label <name>] [--baseline-dir <dir>] [--no-smi] [--out-dir <dir>]" >&2
            exit 2
            ;;
    esac
done

TS="$(date +%Y%m%d-%H%M%S)"
if [[ -z "$OUT_DIR" ]]; then
    OUT_DIR="$HOME/v100-tests/6.8-v100demand1-nvidia-${LABEL}-${TS}"
fi
mkdir -p "$OUT_DIR"

echo "Collecting observational state into: $OUT_DIR"
date --iso-8601=ns > "$OUT_DIR/collection_start_timestamp.txt"
uname -a > "$OUT_DIR/uname.txt"
cat /proc/cmdline > "$OUT_DIR/cmdline.txt"
cat /proc/sys/kernel/tainted > "$OUT_DIR/kernel_tainted.txt"
lsmod > "$OUT_DIR/lsmod.txt"
dkms status > "$OUT_DIR/dkms_status.txt" 2>&1 || true
dpkg-query -W -f='${Package}\t${Version}\t${Status}\n' '*nvidia*' '*cuda*' 'ocl-icd*' > "$OUT_DIR/nvidia_packages.txt" 2>&1 || true

# Record persistence service state without modifying it
{
    echo "is-active: $(systemctl is-active nvidia-persistenced.service 2>&1 || true)"
    echo "is-enabled: $(systemctl is-enabled nvidia-persistenced.service 2>&1 || true)"
    systemctl status nvidia-persistenced.service --no-pager 2>&1 || true
} > "$OUT_DIR/nvidia_persistenced_status.txt"

# Full timestamped kernel log from boot
journalctl -k -b --no-pager -o short-iso-precise > "$OUT_DIR/kernel-full.txt"

# PCI topology and verbose dump
lspci -Dtv > "$OUT_DIR/lspci_tree.txt"
lspci -Dnnvv > "$OUT_DIR/lspci_verbose.txt" 2>&1 || true
cat /proc/iomem > "$OUT_DIR/iomem.txt" 2>&1 || true

# Display / audio / sibling checks
{
    echo "XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-unset}"
    echo "DISPLAY=${DISPLAY:-unset}"
    xrandr --listproviders 2>&1 || true
    echo "--- /dev/dri and /dev/nvidia* ---"
    ls -la /dev/dri /dev/nvidia* 2>&1 || true
    echo "--- /etc/X11/xorg.conf* ---"
    ls -la /etc/X11/xorg.conf /etc/X11/xorg.conf.d 2>&1 || true
} > "$OUT_DIR/display_and_devnodes.txt"

# Python helper: dynamically discover 10de:1df2 ancestry, capture pre-SMI sysfs/AER/power/resource,
# optionally invoke nvidia-smi with timestamp logging, re-sample post-SMI power state,
# and compute AER deltas against --baseline-dir if provided.
python3 - "$OUT_DIR" "$BASELINE_DIR" "$NO_SMI" <<'PY'
import datetime
import glob
import json
import os
import shutil
import subprocess
import sys

out_dir, baseline_dir, no_smi_str = sys.argv[1], sys.argv[2], sys.argv[3]
no_smi = (no_smi_str == "1")

def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return f.read().strip()
    except OSError:
        return None

def discover_gpus():
    gpus = []
    for dev_dir in sorted(glob.glob("/sys/bus/pci/devices/*")):
        ven = read_text(os.path.join(dev_dir, "vendor"))
        dev = read_text(os.path.join(dev_dir, "device"))
        if ven == "0x10de" and dev == "0x1df2":
            gpus.append(os.path.basename(dev_dir))
    return gpus

def discover_ancestry(gpu_bdfs):
    ordered = []
    seen = set()
    for bdf in gpu_bdfs:
        real = os.path.realpath(os.path.join("/sys/bus/pci/devices", bdf))
        parts = real.split(os.sep)
        chain = [p for p in parts if len(p) == 12 and p[4] == ":" and p[7] == ":" and p[10] == "."]
        for node in chain:
            if node not in seen:
                seen.add(node)
                ordered.append(node)
    return ordered

def parse_aer_file(path):
    txt = read_text(path)
    if txt is None:
        return "unavailable"
    counts = {}
    for line in txt.splitlines():
        parts = line.split()
        if len(parts) == 2:
            try:
                counts[parts[0]] = int(parts[1])
            except ValueError:
                pass
    return counts

def sample_device(bdf):
    base = os.path.join("/sys/bus/pci/devices", bdf)
    drv_link = os.path.join(base, "driver")
    driver = os.path.basename(os.path.realpath(drv_link)) if os.path.islink(drv_link) else "none"
    iommu_link = os.path.join(base, "iommu_group")
    iommu_group = os.path.basename(os.path.realpath(iommu_link)) if os.path.islink(iommu_link) else "none"
    return {
        "bdf": bdf,
        "vendor": read_text(os.path.join(base, "vendor")),
        "device": read_text(os.path.join(base, "device")),
        "class": read_text(os.path.join(base, "class")),
        "driver": driver,
        "iommu_group": iommu_group,
        "power_state": read_text(os.path.join(base, "power_state")),
        "power_control": read_text(os.path.join(base, "power/control")),
        "runtime_status": read_text(os.path.join(base, "power/runtime_status")),
        "runtime_active_time": read_text(os.path.join(base, "power/runtime_active_time")),
        "runtime_suspended_time": read_text(os.path.join(base, "power/runtime_suspended_time")),
        "current_link_speed": read_text(os.path.join(base, "current_link_speed")),
        "current_link_width": read_text(os.path.join(base, "current_link_width")),
        "max_link_speed": read_text(os.path.join(base, "max_link_speed")),
        "max_link_width": read_text(os.path.join(base, "max_link_width")),
        "resource": read_text(os.path.join(base, "resource")),
        "aer": {
            "correctable": parse_aer_file(os.path.join(base, "aer_dev_correctable")),
            "nonfatal": parse_aer_file(os.path.join(base, "aer_dev_nonfatal")),
            "fatal": parse_aer_file(os.path.join(base, "aer_dev_fatal")),
        },
    }

gpu_bdfs = discover_gpus()
ancestry_bdfs = discover_ancestry(gpu_bdfs)
sibling_bdfs = [b for b in ["0000:01:00.0", "0000:01:00.1", "0000:06:02.0", "0000:08:00.0", "0000:3c:00.0"] if os.path.exists(f"/sys/bus/pci/devices/{b}")]

pre_smi_devices = {bdf: sample_device(bdf) for bdf in ancestry_bdfs + sibling_bdfs}

smi_info = {
    "invoked": False,
    "first_query_timestamp": None,
    "nvidia_smi_rc": None,
    "nvidia_smi_q_rc": None,
    "nvidia_smi_topo_rc": None,
}

if not no_smi and shutil.which("nvidia-smi"):
    smi_info["invoked"] = True
    smi_info["first_query_timestamp"] = datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat()
    for cmd, key, fname in [
        (["nvidia-smi"], "nvidia_smi_rc", "nvidia_smi.txt"),
        (["nvidia-smi", "-q"], "nvidia_smi_q_rc", "nvidia_smi_q.txt"),
        (["nvidia-smi", "topo", "-m"], "nvidia_smi_topo_rc", "nvidia_smi_topo.txt"),
    ]:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        smi_info[key] = proc.returncode
        with open(os.path.join(out_dir, fname), "w", encoding="utf-8") as f:
            f.write(proc.stdout)

post_smi_devices = {bdf: sample_device(bdf) for bdf in ancestry_bdfs + sibling_bdfs}

aer_deltas = {}
nonzero_uncorrectable_deltas = []
nonzero_correctable_deltas = []

if baseline_dir:
    base_json_path = os.path.join(baseline_dir, "state_snapshot.json")
    if os.path.exists(base_json_path):
        with open(base_json_path, "r", encoding="utf-8") as f:
            base_data = json.load(f)
        base_devs = base_data.get("post_smi_devices", {})
        for bdf in ancestry_bdfs:
            cur_aer = post_smi_devices[bdf]["aer"]
            old_aer = base_devs.get(bdf, {}).get("aer", {})
            aer_deltas[bdf] = {}
            for cat in ("correctable", "nonfatal", "fatal"):
                c_map = cur_aer.get(cat, "unavailable")
                o_map = old_aer.get(cat, "unavailable")
                if isinstance(c_map, dict) and isinstance(o_map, dict):
                    d_map = {}
                    for k, v in c_map.items():
                        delta = v - o_map.get(k, 0)
                        d_map[k] = delta
                        if k != "TOTAL_ERR_COR" and k != "TOTAL_ERR_NONFATAL" and k != "TOTAL_ERR_FATAL" and delta != 0:
                            if cat in ("nonfatal", "fatal"):
                                nonzero_uncorrectable_deltas.append(f"{bdf} {cat}.{k}: +{delta} ({o_map.get(k,0)} -> {v})")
                            else:
                                nonzero_correctable_deltas.append(f"{bdf} {cat}.{k}: +{delta} ({o_map.get(k,0)} -> {v})")
                    aer_deltas[bdf][cat] = d_map
                else:
                    aer_deltas[bdf][cat] = "unavailable"

snapshot = {
    "gpu_bdfs": gpu_bdfs,
    "ancestry_bdfs": ancestry_bdfs,
    "sibling_bdfs": sibling_bdfs,
    "smi_info": smi_info,
    "pre_smi_devices": pre_smi_devices,
    "post_smi_devices": post_smi_devices,
    "baseline_dir": baseline_dir if baseline_dir else None,
    "aer_deltas": aer_deltas,
    "nonzero_uncorrectable_deltas": nonzero_uncorrectable_deltas,
    "nonzero_correctable_deltas": nonzero_correctable_deltas,
}

with open(os.path.join(out_dir, "state_snapshot.json"), "w", encoding="utf-8") as f:
    json.dump(snapshot, f, indent=2)

lines = []
lines.append(f"=== NVIDIA Validation State Summary ({os.path.basename(out_dir)}) ===")
lines.append(f"Discovered 10de:1df2 GPUs : {gpu_bdfs}")
lines.append(f"Discovered PCI Ancestry   : {ancestry_bdfs}")
lines.append(f"Siblings Checked          : {sibling_bdfs}")
lines.append(f"nvidia-smi Invoked        : {smi_info['invoked']} (first_query={smi_info['first_query_timestamp']}, rc={smi_info['nvidia_smi_rc']})")
lines.append("")
lines.append("--- Per-Device Driver, Link, Runtime-PM & AER Totals (Post-Sample) ---")
for bdf in ancestry_bdfs + sibling_bdfs:
    d_pre = pre_smi_devices[bdf]
    d_post = post_smi_devices[bdf]
    aer = d_post["aer"]
    def fmt_tot(cat, key):
        m = aer.get(cat)
        if not isinstance(m, dict):
            return "unavailable"
        return str(m.get(key, 0))
    cor = fmt_tot("correctable", "TOTAL_ERR_COR")
    nf = fmt_tot("nonfatal", "TOTAL_ERR_NONFATAL")
    fat = fmt_tot("fatal", "TOTAL_ERR_FATAL")
    lines.append(
        f"  {bdf} [{d_post['vendor']}:{d_post['device']}] drv={d_post['driver']} "
        f"link={d_post['current_link_speed']} x{d_post['current_link_width']} "
        f"pwr={d_pre['power_state']}->{d_post['power_state']} "
        f"ctrl={d_post['power_control']} rt={d_pre['runtime_status']}->{d_post['runtime_status']} "
        f"AER(cor={cor}, nonfatal={nf}, fatal={fat})"
    )

if baseline_dir:
    lines.append("")
    lines.append(f"--- AER Deltas vs Baseline ({baseline_dir}) ---")
    lines.append(f"  Uncorrectable (nonfatal/fatal) deltas : {nonzero_uncorrectable_deltas if nonzero_uncorrectable_deltas else 'NONE (0)'}")
    lines.append(f"  Correctable deltas                    : {nonzero_correctable_deltas if nonzero_correctable_deltas else 'NONE (0)'}")

summary_text = "\n".join(lines) + "\n"
with open(os.path.join(out_dir, "summary.txt"), "w", encoding="utf-8") as f:
    f.write(summary_text)
print(summary_text, end="")
PY

date --iso-8601=ns > "$OUT_DIR/collection_end_timestamp.txt"

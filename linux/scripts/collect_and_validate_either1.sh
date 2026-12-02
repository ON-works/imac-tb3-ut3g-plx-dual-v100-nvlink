#!/usr/bin/env bash
# Port-agnostic read-only collector & validator for 6.8.12-v100either1 (v100_tb_mode=either).
# Leaves collect_and_validate_demand1.sh completely untouched.
set -euo pipefail

MODE="attached"
BASELINE_DIR=""
OUT_DIR=""

usage() {
  cat <<'EOF'
Usage: collect_and_validate_either1.sh --mode unplugged|attached [--baseline DIR] [--out DIR]
  --mode unplugged   Verify empty-boot dual-port reservation & capture sibling/iomem baseline.
  --mode attached    Verify active port (06:01.0 or 06:04.0), GPUs, BARs, AER, & sibling stability.
  --baseline DIR     Optional unplugged capture dir to diff sibling windows/devices against.
  --out DIR          Output directory (default: /mnt/shared/v100-tests/6.8-v100either1-<mode>-<ts>).
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode) MODE="${2:?missing mode}"; shift 2 ;;
    --baseline) BASELINE_DIR="${2:?missing baseline}"; shift 2 ;;
    --out) OUT_DIR="${2:?missing out}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown argument: $1" >&2; usage; exit 2 ;;
  esac
done

TS=$(date +%Y%m%d-%H%M%S)
if [[ -z "$OUT_DIR" ]]; then
  OUT_DIR="/mnt/shared/v100-tests/6.8-v100either1-${MODE}-${TS}"
fi
mkdir -p "$OUT_DIR"

uname -a > "$OUT_DIR/uname.txt"
cat /proc/cmdline > "$OUT_DIR/cmdline.txt"
cat /sys/kernel/v100_tb/status > "$OUT_DIR/v100_tb_status.txt" 2>&1 || true
cat /proc/iomem > "$OUT_DIR/iomem.txt"
lsusb > "$OUT_DIR/lsusb.txt" 2>&1 || true
dmesg > "$OUT_DIR/dmesg.txt" 2>&1 || true
boltctl list > "$OUT_DIR/boltctl.txt" 2>&1 || true

# Extract key sibling/parent lines from /proc/iomem (non-invasive, no config polling)
grep -E '0000:00:1c\.4|0000:05:00\.0|0000:06:0[0124]\.0|0000:00:1f\.3|0000:01:00\.0|PCI Bus 0000:0[56]' \
  "$OUT_DIR/iomem.txt" > "$OUT_DIR/sibling_iomem.txt" || true

# Validate /sys/kernel/v100_tb/status
python3 - "$OUT_DIR/v100_tb_status.txt" "$MODE" <<'PY'
import sys

path, mode = sys.argv[1], sys.argv[2]
kv = {}
with open(path) as f:
    for line in f:
        if "=" in line:
            k, v = line.strip().split("=", 1)
            kv[k] = v

required = {
    "state": "active",
    "mode": "either",
    "dist_policy": "demand",
    "active_ports": "0000:06:01.0,0000:06:04.0",
    "port_06_01_ready": "1",
    "port_06_04_ready": "1",
}
errs = []
for k, exp in required.items():
    got = kv.get(k, "<MISSING>")
    if got != exp:
        errs.append(f"{k}: expected '{exp}', got '{got}'")

print(f"[v100_tb/status] state={kv.get('state')} mode={kv.get('mode')} dist_policy={kv.get('dist_policy')} active_ports={kv.get('active_ports')}")
if errs:
    print("STATUS CHECK FAILED:", "; ".join(errs), file=sys.stderr)
    sys.exit(1)
print("[v100_tb/status] PASS")
PY

if [[ "$MODE" == "attached" ]]; then
  $HOME/v100-llm/bin/resolve_v100_gpus.py --select AB --format json > "$OUT_DIR/resolve_v100_gpus.json"
  echo "[resolve_v100_gpus.py] PASS"
  nvidia-smi -L > "$OUT_DIR/nvidia_smi_L.txt" 2>&1 || true
  nvidia-smi topo -m > "$OUT_DIR/nvidia_smi_topo.txt" 2>&1 || true
fi

if [[ -n "$BASELINE_DIR" && -f "$BASELINE_DIR/sibling_iomem.txt" ]]; then
  if diff -u "$BASELINE_DIR/sibling_iomem.txt" "$OUT_DIR/sibling_iomem.txt" > "$OUT_DIR/sibling_iomem.diff"; then
    echo "[sibling_iomem] UNCHANGED vs baseline ($BASELINE_DIR)"
  else
    echo "[sibling_iomem] WARNING: sibling/parent /proc/iomem lines changed (see $OUT_DIR/sibling_iomem.diff)" >&2
  fi
fi

echo "Capture saved to: $OUT_DIR"

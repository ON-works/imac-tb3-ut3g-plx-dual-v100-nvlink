#!/usr/bin/env bash
# Safe, lock-coordinated Thunderbolt Dual-V100 eject helper for Linux (iMac18,3).
# Never unplugs while workloads hold /dev/nvidia* or while nvidia* modules are loaded.
# Prefers kernel-documented Thunderbolt domain deauthorization (deauthorization=1);
# PCI sysfs remove is used ONLY when domain deauthorization is unavailable (never on failure).
set -euo pipefail

LOCK_FILE="/run/v100-workload.lock"
DRY_RUN=0
WAIT_TIMEOUT_SEC=15

usage() {
  cat <<'EOF'
Usage: sudo v100-safe-eject.sh [--dry-run] [--timeout SEC]
  --dry-run      Inventory enclosure, verify locks/clients/TB3 device, make zero changes.
  --timeout SEC  Seconds to wait for descendant PCI devices to disappear (default: 15).
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --timeout) WAIT_TIMEOUT_SEC="${2:?missing timeout}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown argument: $1" >&2; usage; exit 2 ;;
  esac
done

if [[ $DRY_RUN -eq 0 && $EUID -ne 0 ]]; then
  echo "ERROR: must run as root (use sudo), or pass --dry-run." >&2
  exit 1
fi

log() { printf '[v100-safe-eject] %s\n' "$*"; }
die() { printf '[v100-safe-eject] ABORT: %s\n' "$*" >&2; exit 1; }

# 1. Acquire atomic workload admission lock (held for duration of script)
if [[ $DRY_RUN -eq 0 ]]; then
  exec 9>"$LOCK_FILE"
  flock -n 9 || die "Could not acquire $LOCK_FILE (another V100 workload or eject is active)."
  log "Acquired lock $LOCK_FILE"
else
  log "DRY-RUN: skipping exclusive lock write on $LOCK_FILE"
fi

# 2. Check for running managed LLM launchers
MANAGED_PIDS=$(pgrep -f 'model_switcher\.py|llama-server|vllm\.entrypoints' || true)
if [[ -n "$MANAGED_PIDS" ]]; then
  die "Managed LLM process(es) still running (PIDs: $(echo "$MANAGED_PIDS" | tr '\n' ' ')). Stop them first."
fi

# 3. Helper: list processes holding /dev/nvidia* (distinguishing nvidia-persistenced)
check_nvidia_holders() {
  local allow_persistenced="$1"
  local bad=""
  local devs=(/dev/nvidia*)
  [[ -e "${devs[0]}" ]] || return 0
  if ! command -v fuser >/dev/null 2>&1; then
    die "fuser not installed; cannot safely verify /dev/nvidia* handles."
  fi
  local pids
  pids=$(fuser /dev/nvidia* 2>/dev/null || true)
  for pid in $pids; do
    [[ "$pid" =~ ^[0-9]+$ ]] || continue
    local comm
    comm=$(tr -d '\0' < "/proc/$pid/comm" 2>/dev/null || echo "unknown")
    if [[ "$allow_persistenced" == "yes" && "$comm" == "nvidia-persiste" ]]; then
      continue
    fi
    bad+="${pid}(${comm}) "
  done
  if [[ -n "$bad" ]]; then
    die "Active process(es) holding /dev/nvidia*: $bad"
  fi
}

check_nvidia_holders "yes"
log "Verified zero non-persistenced workload clients holding /dev/nvidia*"

# 4. Inventory PCI enclosure & descendants BEFORE any destructive step
INVENTORY_JSON=$(python3 - <<'PY'
import json, os, sys

sys_pci = "/sys/bus/pci/devices"
hp_ports = ("0000:06:01.0", "0000:06:04.0")

def read_txt(p):
    try:
        return open(p).read().strip()
    except OSError:
        return ""

# Find all NVIDIA PCI devices on host
all_nv = []
for bdf in sorted(os.listdir(sys_pci)):
    p = os.path.join(sys_pci, bdf)
    if read_txt(os.path.join(p, "vendor")) == "0x10de":
        all_nv.append((bdf, read_txt(os.path.join(p, "device")), os.path.realpath(p)))

# Locate active UT4G (1b21:2461) under 06:01.0 or 06:04.0
active_hp = None
ut4g_bdf = None
ut4g_real = None
matches = []
for hp in hp_ports:
    hp_real = os.path.realpath(os.path.join(sys_pci, hp))
    if not os.path.isdir(hp_real):
        continue
    for entry in sorted(os.listdir(hp_real)):
        if not entry.startswith("0000:"):
            continue
        ep = os.path.join(hp_real, entry)
        if read_txt(os.path.join(ep, "vendor")) == "0x1b21" and read_txt(os.path.join(ep, "device")) == "0x2461":
            matches.append((hp, entry, os.path.realpath(ep)))

if len(matches) == 0:
    print(json.dumps({"error": "No UT4G (1b21:2461) enclosure found under 06:01.0 or 06:04.0"}))
    sys.exit(0)
if len(matches) > 1:
    print(json.dumps({"error": f"Ambiguous: multiple UT4G bridges found: {matches}"}))
    sys.exit(0)

active_hp, ut4g_bdf, ut4g_real = matches[0]

# Collect all descendant PCI devices (including UT4G itself) and check for storage
descendants = []
storage_devs = []
for bdf in sorted(os.listdir(sys_pci)):
    real = os.path.realpath(os.path.join(sys_pci, bdf))
    if real == ut4g_real or real.startswith(ut4g_real + os.sep):
        cls = read_txt(os.path.join(real, "class"))
        ven = read_txt(os.path.join(real, "vendor"))
        dev = read_txt(os.path.join(real, "device"))
        descendants.append({"bdf": bdf, "ven": ven, "dev": dev, "class": cls})
        if cls.startswith("0x01"):  # Mass storage controller
            storage_devs.append(bdf)

# Ensure every NVIDIA device on the host belongs strictly to this enclosure and is 10de:1df2
non_enclosure_nv = []
enclosure_v100s = []
for bdf, dev, real in all_nv:
    inside = real.startswith(ut4g_real + os.sep)
    if not inside or dev != "0x1df2":
        non_enclosure_nv.append({"bdf": bdf, "dev": dev, "inside_enclosure": inside})
    else:
        enclosure_v100s.append(bdf)

# Inspect Thunderbolt domain0 & UT4G device strictly by enrolled UUID (must be explicitly configured)
ENROLLED_UT4G_UUID = os.environ.get("V100_UT4G_UUID", "").strip()
if not ENROLLED_UT4G_UUID:
    print(json.dumps({"error": "V100_UT4G_UUID is not set. Export your enclosure unique_id from /sys/bus/thunderbolt/devices/0-*/unique_id (e.g., sudo V100_UT4G_UUID=<uuid> v100-safe-eject.sh)."}))
    sys.exit(0)
tb_root = "/sys/bus/thunderbolt/devices"
deauth_supported = read_txt(os.path.join(tb_root, "domain0/deauthorization")) == "1"
tb_matches = []
if os.path.isdir(tb_root):
    for name in sorted(os.listdir(tb_root)):
        dp = os.path.join(tb_root, name)
        if not os.path.isfile(os.path.join(dp, "authorized")):
            continue
        uid = read_txt(os.path.join(dp, "unique_id"))
        if uid == ENROLLED_UT4G_UUID:
            tb_matches.append({
                "name": name,
                "path": dp,
                "vendor": read_txt(os.path.join(dp, "vendor_name")),
                "device": read_txt(os.path.join(dp, "device_name")),
                "uuid": uid,
                "authorized": read_txt(os.path.join(dp, "authorized")),
            })

print(json.dumps({
    "active_hp": active_hp,
    "ut4g_bdf": ut4g_bdf,
    "descendants": descendants,
    "enclosure_v100s": enclosure_v100s,
    "storage_devs": storage_devs,
    "non_enclosure_nv": non_enclosure_nv,
    "deauth_supported": deauth_supported,
    "tb_matches": tb_matches,
}))
PY
)

ERR=$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d.get("error",""))' "$INVENTORY_JSON")
[[ -z "$ERR" ]] || die "$ERR"

NON_ENC=$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(len(d["non_enclosure_nv"]))' "$INVENTORY_JSON")
[[ "$NON_ENC" -eq 0 ]] || die "Non-enclosure NVIDIA GPU(s) detected; refusing global nvidia module unload."

STOR_CNT=$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(len(d["storage_devs"]))' "$INVENTORY_JSON")
[[ "$STOR_CNT" -eq 0 ]] || die "Active storage controller(s) detected beneath UT4G; refusing eject."

ACTIVE_HP=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["active_hp"])' "$INVENTORY_JSON")
UT4G_BDF=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["ut4g_bdf"])' "$INVENTORY_JSON")
DEAUTH_OK=$(python3 -c 'import json,sys; print("1" if json.loads(sys.argv[1])["deauth_supported"] else "0")' "$INVENTORY_JSON")
TB_CNT=$(python3 -c 'import json,sys; print(len(json.loads(sys.argv[1])["tb_matches"]))' "$INVENTORY_JSON")
DESC_BDFS=$(python3 -c 'import json,sys; print(" ".join(x["bdf"] for x in json.loads(sys.argv[1])["descendants"]))' "$INVENTORY_JSON")
DESC_CNT=$(python3 -c 'import json,sys; print(len(json.loads(sys.argv[1])["descendants"]))' "$INVENTORY_JSON")

log "Enclosure inventory: host_port=$ACTIVE_HP ut4g=$UT4G_BDF descendants=$DESC_CNT deauth_supported=$DEAUTH_OK tb_matches=$TB_CNT"

TB_PATH=""
TB_UUID=""
if [[ "$DEAUTH_OK" == "1" ]]; then
  [[ "$TB_CNT" -eq 1 ]] || die "domain0 reports deauthorization=1, but TB3 device match count is $TB_CNT (expected 1); refusing ambiguous eject."
  TB_PATH=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["tb_matches"][0]["path"])' "$INVENTORY_JSON")
  TB_UUID=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["tb_matches"][0]["uuid"])' "$INVENTORY_JSON")
  log "Resolved unambiguous TB3 device: $TB_PATH (uuid=$TB_UUID)"
fi

# 4b. Pre-unbind check for any process holding enclosure /dev/dri/by-path/pci-<gpu>-* DRM nodes
GPU_BDFS=$(python3 -c 'import json,sys; print(" ".join(json.loads(sys.argv[1])["enclosure_v100s"]))' "$INVENTORY_JSON")
for g in $GPU_BDFS; do
  for dri_link in "/dev/dri/by-path/pci-${g}-card" "/dev/dri/by-path/pci-${g}-render"; do
    if [[ -e "$dri_link" ]]; then
      dri_pids=$(fuser "$dri_link" 2>/dev/null || true)
      if [[ -n "$dri_pids" ]]; then
        die "Process(es) holding enclosure DRM node $dri_link (PIDs: $dri_pids). Refusing unbind/eject (ensure /etc/modprobe.d/v100-headless-nodrm.conf is active)."
      fi
    fi
  done
done

if [[ $DRY_RUN -eq 1 ]]; then
  log "DRY-RUN COMPLETE: all pre-checks passed (zero changes made)."
  exit 0
fi

# 5. Stop nvidia-persistenced and perform final zero-client check
if systemctl is-active --quiet nvidia-persistenced 2>/dev/null; then
  log "Stopping nvidia-persistenced.service..."
  systemctl stop nvidia-persistenced
fi
check_nvidia_holders "no"
log "Final /dev/nvidia* handle check: CLEAN (0 clients)"

# 6. Unload nvidia_uvm, unbind enclosure 10de:1df2 GPUs from nvidia PCI driver,
#    then require ALL nvidia* kernel modules to unload cleanly (strict fail-closed).
if lsmod | awk '{print $1}' | grep -qx "nvidia_uvm"; then
  log "Unloading module: nvidia_uvm"
  modprobe -r nvidia_uvm || die "Failed to unload nvidia_uvm cleanly (state: persistenced stopped; refusing eject)."
fi

for g in $GPU_BDFS; do
  if [[ -e "/sys/bus/pci/drivers/nvidia/$g" ]]; then
    log "Unbinding $g from nvidia PCI driver..."
    echo "$g" > /sys/bus/pci/drivers/nvidia/unbind || die "Failed to unbind $g from nvidia PCI driver."
  fi
  if [[ -e "/sys/bus/pci/devices/$g/driver" ]]; then
    die "GPU $g still has a bound PCI driver after unbind; refusing eject."
  fi
done
log "Verified ALL enclosure GPUs are cleanly unbound from the nvidia PCI driver."

for mod in nvidia_drm nvidia_modeset nvidia; do
  if lsmod | awk '{print $1}' | grep -qx "$mod"; then
    log "Unloading module: $mod"
    modprobe -r "$mod" || die "Failed to unload $mod cleanly (state: GPUs unbound, TB3 NOT deauthorized; refusing unsafe eject)."
  fi
done
if lsmod | awk '{print $1}' | grep -q '^nvidia'; then
  die "Remaining nvidia* module(s) still loaded after modprobe -r (TB3 NOT deauthorized)."
fi
log "All nvidia* kernel modules unloaded cleanly (0 modules resident)."

# 7. Tear down PCIe tunnel via TB3 deauthorization (or PCI remove ONLY if deauth unavailable)
if [[ "$DEAUTH_OK" == "1" ]]; then
  log "Deauthorizing Thunderbolt device ($TB_PATH/authorized <- 0)..."
  if ! echo 0 > "$TB_PATH/authorized"; then
    die "Thunderbolt deauthorization failed (refusing fallback to raw PCI remove)."
  fi
else
  log "Domain deauthorization unavailable; using PCI sysfs remove on $UT4G_BDF..."
  echo 1 > "/sys/bus/pci/devices/$UT4G_BDF/remove" || die "PCI sysfs remove failed on $UT4G_BDF."
fi

# 8. Wait for EVERY captured descendant PCI device to vanish
deadline=$((SECONDS + WAIT_TIMEOUT_SEC))
while true; do
  remaining=""
  for bdf in $DESC_BDFS; do
    if [[ -e "/sys/bus/pci/devices/$bdf" ]]; then
      remaining+="$bdf "
    fi
  done
  if [[ -z "$remaining" ]]; then
    break
  fi
  if (( SECONDS >= deadline )); then
    die "Timed out waiting for descendant PCI devices to disappear: $remaining"
  fi
  sleep 0.25
done

log "SUCCESS: All $DESC_CNT descendant PCI devices vanished cleanly."
log "SAFE TO UNPLUG TB3 cable from $ACTIVE_HP."
if [[ -n "$TB_UUID" ]]; then
  log "Reconnect note: boltd has UT4G ($TB_UUID) stored with policy=auto; manual fallback: 'sudo boltctl authorize $TB_UUID'."
fi

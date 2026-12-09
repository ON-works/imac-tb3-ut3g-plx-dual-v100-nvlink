#!/usr/bin/env bash
# Dual Tesla V100 clean pre-shutdown hook for Ubuntu (iMac18,3).
# Delegates workload teardown & telemetry pause to v100-stack-ctl.sh, then
# cleanly stops nvidia-persistenced, unbinds 10de:1df2 GPUs, and unloads all
# nvidia* modules (0 resident) before kernel_power_off().
# Preserves TB3 authorization so `reboot` re-enumerates both V100s automatically.
# Always exits 0 so shutdown/reboot can never be blocked.
set -uo pipefail

DRY_RUN=0
[[ "${1:-}" == "--dry-run" ]] && DRY_RUN=1

STACK_CTL="${HOME}/v100-llm/bin/v100-stack-ctl.sh"
if [[ ! -x "$STACK_CTL" ]]; then
  STACK_CTL="/mnt/shared/v100-tests/linux/scripts/v100-stack-ctl.sh"
fi

log() {
  printf '[v100-pre-shutdown] %s\n' "$*"
  logger -t v100-pre-shutdown -- "$*" 2>/dev/null || true
}

# 1. Pause tray nvidia-smi polling in tmpfs (/run/user/1000) and stop workloads
if [[ -x "$STACK_CTL" ]]; then
  if [[ $DRY_RUN -eq 1 ]]; then
    log "DRY-RUN: would pause telemetry via $STACK_CTL"
    bash "$STACK_CTL" stop-workloads --dry-run || true
  else
    bash "$STACK_CTL" pause-telemetry || true
    bash "$STACK_CTL" stop-workloads || true
  fi
fi

# 2. Discover bound 10de:1df2 GPUs and loaded nvidia* modules
GPU_BDFS=""
for p in /sys/bus/pci/devices/*; do
  [[ -f "$p/vendor" && -f "$p/device" ]] || continue
  ven="$(cat "$p/vendor" 2>/dev/null || true)"
  dev="$(cat "$p/device" 2>/dev/null || true)"
  if [[ "$ven" == "0x10de" && "$dev" == "0x1df2" ]]; then
    GPU_BDFS+="$(basename "$p") "
  fi
done
GPU_BDFS="$(echo "$GPU_BDFS" | xargs || true)"
NV_MODS="$(lsmod | awk '$1 ~ /^nvidia/ {print $1}' | xargs || true)"

if [[ -z "$GPU_BDFS" && -z "$NV_MODS" ]]; then
  log "No V100 GPUs or nvidia* modules present; nothing to unbind."
  exit 0
fi

log "Detected V100 BDFs=[${GPU_BDFS:-none}] modules=[${NV_MODS:-none}]"
if [[ $DRY_RUN -eq 1 ]]; then
  log "DRY-RUN: would stop nvidia-persistenced, unload nvidia_uvm, unbind [$GPU_BDFS], and modprobe -r nvidia*"
  exit 0
fi

# 3. Stop nvidia-persistenced directly via PID (avoid nested `systemctl stop` during shutdown)
NP_PIDS="$(pgrep -x nvidia-persistenced 2>/dev/null || true)"
if [[ -n "$NP_PIDS" ]]; then
  log "Stopping nvidia-persistenced (PIDs: $(echo "$NP_PIDS" | tr '\n' ' '))..."
  for p in $NP_PIDS; do
    kill -TERM "$p" 2>/dev/null || true
  done
  for _ in $(seq 1 12); do
    pgrep -x nvidia-persistenced >/dev/null 2>&1 || break
    sleep 0.25
  done
fi

for _ in $(seq 1 12); do
  pgrep -x nvidia-smi >/dev/null 2>&1 || break
  sleep 0.25
done

# 4. Unload nvidia_uvm, unbind 10de:1df2 GPUs from nvidia PCI driver, unload nvidia*
if lsmod | awk '{print $1}' | grep -qx "nvidia_uvm"; then
  log "Unloading module: nvidia_uvm"
  modprobe -r nvidia_uvm 2>/dev/null || log "Warning: nvidia_uvm unload returned $?"
fi

for g in $GPU_BDFS; do
  if [[ -e "/sys/bus/pci/drivers/nvidia/$g" ]]; then
    log "Unbinding $g from nvidia PCI driver..."
    echo "$g" > /sys/bus/pci/drivers/nvidia/unbind 2>/dev/null || log "Warning: failed to unbind $g"
  fi
done

for mod in nvidia_drm nvidia_modeset nvidia; do
  if lsmod | awk '{print $1}' | grep -qx "$mod"; then
    log "Unloading module: $mod"
    modprobe -r "$mod" 2>/dev/null || log "Warning: $mod unload returned $?"
  fi
done

REM_MODS="$(lsmod | awk '$1 ~ /^nvidia/ {print $1}' | xargs || true)"
if [[ -z "$REM_MODS" ]]; then
  log "Clean pre-shutdown complete: 0 nvidia* modules resident."
else
  log "Pre-shutdown finished with remaining nvidia* modules: $REM_MODS"
fi
exit 0

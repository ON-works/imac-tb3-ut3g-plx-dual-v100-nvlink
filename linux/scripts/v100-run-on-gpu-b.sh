#!/usr/bin/env bash
# Reserves GPU_B for a math/physics simulation while allowing GPU_A-only LLMs
# to continue running via model_switcher.py (:8100).
# - Acquires shared LOCK_SH on /run/v100-workload.lock (blocks unsafe TB3 eject)
# - Acquires exclusive LOCK_EX on /tmp/v100-gpu-b-sim.lock (causes model_switcher.py
#   to reject any 2-GPU / GPU_B model request with HTTP 409 Conflict)
# - Resolves GPU_B strictly by UUID and exports CUDA_VISIBLE_DEVICES
set -euo pipefail

if [[ $# -eq 0 ]]; then
  echo "Usage: $0 <command> [args...]" >&2
  echo "Example: $0 python3 /mnt/shared/v100-sim-lab/my_sim.py" >&2
  exit 2
fi

WORKLOAD_LOCK="/run/v100-workload.lock"
SIM_LOCK="${V100_GPU_B_LOCK_FILE:-${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/v100-gpu-b-sim.lock}"
RESOLVER="${HOME}/v100-llm/bin/resolve_v100_gpus.py"

GPU_B_UUID="$("$RESOLVER" --select B --format csv)"
if [[ -z "$GPU_B_UUID" ]]; then
  echo "ERROR: could not resolve GPU_B UUID via $RESOLVER" >&2
  exit 1
fi

# Verify no compute process is already occupying GPU_B before reserving
ACTIVE_ON_B="$(nvidia-smi --id="$GPU_B_UUID" --query-compute-apps=pid,process_name,used_memory --format=csv,noheader 2>/dev/null | sed '/^$/d' || true)"
if [[ -n "$ACTIVE_ON_B" ]]; then
  echo "ERROR: GPU_B ($GPU_B_UUID) already has active compute processes:" >&2
  echo "$ACTIVE_ON_B" >&2
  echo "Unload any 2-GPU LLM first (or wait for it to exit) before reserving GPU_B." >&2
  exit 1
fi

touch "$SIM_LOCK"
exec 8<>"$SIM_LOCK"
if ! flock -n -x 8; then
  echo "ERROR: GPU_B is already reserved by another simulation ($SIM_LOCK)." >&2
  exit 1
fi

if [[ -e "$WORKLOAD_LOCK" ]]; then
  exec 9<"$WORKLOAD_LOCK"
  if ! flock -n -s 9; then
    echo "ERROR: /run/v100-workload.lock is held exclusively (safe-eject in progress)." >&2
    exit 1
  fi
fi

export CUDA_DEVICE_ORDER=PCI_BUS_ID
export CUDA_VISIBLE_DEVICES="$GPU_B_UUID"
exec "$@"

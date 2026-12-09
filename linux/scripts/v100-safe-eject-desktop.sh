#!/usr/bin/env bash
set -euo pipefail

SCRIPT="/mnt/shared/v100-tests/linux/scripts/v100-safe-eject.sh"
if [[ ! -f "$SCRIPT" ]]; then
  SCRIPT="${HOME}/v100-tests/demand1-boot-prep/v100-safe-eject.sh"
fi

STACK_CTL="${HOME}/v100-llm/bin/v100-stack-ctl.sh"
if [[ ! -x "$STACK_CTL" ]]; then
  STACK_CTL="/mnt/shared/v100-tests/linux/scripts/v100-stack-ctl.sh"
fi

cleanup_pause() {
  bash "$STACK_CTL" resume-telemetry
}
trap cleanup_pause EXIT

# Pause v100-tray-indicator nvidia-smi polling while preflight & eject run
bash "$STACK_CTL" pause-telemetry

echo "============================================================"
echo "  Dual Tesla V100 — Safe Thunderbolt Eject"
echo "============================================================"
echo

MANAGED="$(bash "$STACK_CTL" list-workloads || true)"
if [[ -n "$MANAGED" ]]; then
  echo "[0/2] Managed LLM processes currently running:"
  while IFS=$'\t' read -r pid cmd; do
    echo "      PID $pid : $cmd"
  done <<< "$MANAGED"
  echo
  read -r -p "Stop all managed LLM processes gracefully before ejecting? [Y/n] " stop_ans
  if [[ "${stop_ans:-Y}" =~ ^[Nn]$ ]]; then
    echo "Cancelled (managed LLM stack left running)."
    read -r -p "Press Enter to close..."
    exit 0
  fi
  bash "$STACK_CTL" stop-workloads
  echo "  -> Managed LLM stack stopped cleanly."
  echo
fi

echo "[1/2] Running preflight dry-run..."
echo
if ! bash "$SCRIPT" --dry-run; then
  echo
  echo "Preflight dry-run failed. Resolve the issue above before ejecting."
  read -r -p "Press Enter to close..."
  exit 1
fi

echo
read -r -p "[2/2] Proceed with safe GPU disconnect now? [y/N] " ans
if [[ ! "${ans:-}" =~ ^[Yy]$ ]]; then
  echo "Cancelled."
  read -r -p "Press Enter to close..."
  exit 0
fi

echo
sudo bash "$SCRIPT"
status=$?
echo
if [[ $status -eq 0 ]]; then
  echo "Safe eject complete. You may now unplug the Thunderbolt cable."
else
  echo "Safe eject exited with status $status."
fi
read -r -p "Press Enter to close..."
exit "$status"

#!/usr/bin/env bash
# Shared Dual-V100 stack control helper used by safe-eject, pre-shutdown, and CLI.
# Keeps all ephemeral runtime coordination files under tmpfs (/run/user/1000 and /run).
#
# Usage:
#   v100-stack-ctl.sh pause-telemetry
#   v100-stack-ctl.sh resume-telemetry
#   v100-stack-ctl.sh list-workloads
#   v100-stack-ctl.sh stop-workloads [--dry-run]
#   v100-stack-ctl.sh status
set -uo pipefail

USER_UID="${V100_USER_UID:-1000}"
RUNTIME_DIR="/run/user/${USER_UID}"
EJECT_PAUSE_FILE="${RUNTIME_DIR}/v100-eject-in-progress"
GPU_B_LOCK_FILE="${V100_GPU_B_LOCK_FILE:-${RUNTIME_DIR}/v100-gpu-b-sim.lock}"
API_KEY_FILE="${HOME}/v100-llm/webui/data/.switcher_api_key"
PIN_FILE="${HOME}/v100-llm/webui/data/.switcher_pin_active"

cmd="${1:-status}"
shift || true

find_managed_llm_pids() {
  python3 - <<'PY'
import os
patterns = (
    "run-webui-stack.sh",
    "run-webui-service.sh",
    "model_switcher.py",
    "open-webui",
    "llama-server",
    "run-llamacpp-server.sh",
    "run-1cat-server.sh",
    "run-1cat-inkling2.sh",
    "vllm.entrypoints",
    "VLLM::Worker",
    "VLLM::EngineCore",
)
me = os.getpid()
ppid = os.getppid()
found = []
for entry in os.listdir("/proc"):
    if not entry.isdigit():
        continue
    pid = int(entry)
    if pid in (me, ppid):
        continue
    try:
        raw = open(f"/proc/{pid}/cmdline", "rb").read()
    except OSError:
        continue
    cmd = raw.replace(b"\x00", b" ").decode("utf-8", errors="ignore").strip()
    if not cmd or "v100-safe-eject" in cmd or "v100-pre-shutdown" in cmd or "v100-stack-ctl" in cmd or "v100-tray-indicator" in cmd:
        continue
    if any(p in cmd for p in patterns):
        found.append((pid, cmd[:90]))
for pid, cmd in sorted(found):
    print(f"{pid}\t{cmd}")
PY
}

pause_telemetry() {
  if [[ -d "$RUNTIME_DIR" ]]; then
    touch "$EJECT_PAUSE_FILE" 2>/dev/null || true
  fi
  for _ in $(seq 1 12); do
    pgrep -x nvidia-smi >/dev/null 2>&1 || break
    sleep 0.25
  done
}

resume_telemetry() {
  rm -f "$EJECT_PAUSE_FILE" 2>/dev/null || true
}

stop_workloads() {
  local dry_run=0
  [[ "${1:-}" == "--dry-run" ]] && dry_run=1

  # 1. Politely unload any loaded model via switcher API if :8100 is up
  if ss -tln 2>/dev/null | grep -q ":8100 "; then
    if [[ $dry_run -eq 1 ]]; then
      echo "  [dry-run] switcher :8100 is listening; would POST /models/unload"
    else
      local key=""
      [[ -f "$API_KEY_FILE" ]] && key="$(cat "$API_KEY_FILE" 2>/dev/null || true)"
      echo "  -> Requesting /models/unload on 127.0.0.1:8100..."
      python3 - "$key" <<'PY' || true
import sys, urllib.request
key = sys.argv[1]
headers = {"Content-Type": "application/json"}
if key:
    headers["Authorization"] = f"Bearer {key}"
req = urllib.request.Request(
    "http://127.0.0.1:8100/models/unload",
    data=b"{}",
    headers=headers,
    method="POST",
)
try:
    with urllib.request.urlopen(req, timeout=10) as r:
        r.read()
except Exception:
    pass
PY
    fi
  fi

  # 2. If running as the desktop user (not during root system shutdown), stop user units cleanly
  if [[ $EUID -eq $USER_UID && -n "${DBUS_SESSION_BUS_ADDRESS:-}" ]]; then
    if [[ $dry_run -eq 1 ]]; then
      echo "  [dry-run] would stop v100-open-webui.service and v100-switcher.service"
    else
      systemctl --user stop v100-open-webui.service v100-switcher.service 2>/dev/null || true
    fi
  fi

  # 3. SIGTERM any remaining managed LLM PIDs (handles terminal-launched or root-shutdown cases)
  local pids
  pids="$(find_managed_llm_pids | awk -F'\t' '{print $1}')"
  if [[ -n "$pids" ]]; then
    if [[ $dry_run -eq 1 ]]; then
      echo "  [dry-run] would SIGTERM managed LLM PIDs: $(echo "$pids" | tr '\n' ' ')"
      return 0
    fi
    echo "  -> Sending SIGTERM to managed LLM PIDs: $(echo "$pids" | tr '\n' ' ')"
    for p in $pids; do
      kill -TERM "$p" 2>/dev/null || true
    done
    for _ in $(seq 1 16); do
      pids="$(find_managed_llm_pids | awk -F'\t' '{print $1}')"
      [[ -z "$pids" ]] && return 0
      sleep 0.5
    done
    if [[ -n "$pids" ]]; then
      echo "  -> Escalating to SIGKILL for remaining PIDs: $(echo "$pids" | tr '\n' ' ')"
      for p in $pids; do
        kill -KILL "$p" 2>/dev/null || true
      done
      sleep 0.5
    fi
  fi
}

show_status() {
  echo "=== V100 Stack Control Status ==="
  echo "Runtime dir (tmpfs) : $RUNTIME_DIR"
  echo "Eject pause active  : $([[ -e "$EJECT_PAUSE_FILE" ]] && echo yes || echo no)"
  echo "GPU_B lock file     : $GPU_B_LOCK_FILE ($([[ -e "$GPU_B_LOCK_FILE" ]] && echo exists || echo absent))"
  echo "Pin state file      : $(cat "$PIN_FILE" 2>/dev/null || echo 'default(true)')"
  if [[ $EUID -eq $USER_UID ]]; then
    for u in v100-tray-indicator.service v100-switcher.service v100-open-webui.service; do
      printf "  %-30s : %s\n" "$u" "$(systemctl --user is-active "$u" 2>/dev/null || true)"
    done
  fi
  local managed
  managed="$(find_managed_llm_pids || true)"
  if [[ -n "$managed" ]]; then
    echo "Active managed LLM PIDs:"
    while IFS=$'\t' read -r pid cmdline; do
      echo "  PID $pid : $cmdline"
    done <<< "$managed"
  else
    echo "Active managed LLM PIDs: none"
  fi
}

case "$cmd" in
  pause-telemetry) pause_telemetry ;;
  resume-telemetry) resume_telemetry ;;
  list-workloads) find_managed_llm_pids ;;
  stop-workloads) stop_workloads "$@" ;;
  status) show_status ;;
  *)
    echo "Usage: $0 {pause-telemetry|resume-telemetry|list-workloads|stop-workloads|status}" >&2
    exit 2
    ;;
esac

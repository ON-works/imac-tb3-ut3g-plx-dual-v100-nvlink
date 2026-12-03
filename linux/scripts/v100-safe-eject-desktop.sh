#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SCRIPT="${V100_EJECT_SCRIPT:-$SCRIPT_DIR/v100-safe-eject.sh}"
if [[ ! -f "$SCRIPT" ]]; then
  SCRIPT="/usr/local/sbin/v100-safe-eject.sh"
fi

API_KEY_FILE="${V100_API_KEY_FILE:-$HOME/v100-llm/webui/data/.switcher_api_key}"
EJECT_PAUSE_FILE="/tmp/v100-eject-in-progress"

cleanup_pause() {
  rm -f "$EJECT_PAUSE_FILE"
}
trap cleanup_pause EXIT

# Pause v100-tray-indicator nvidia-smi polling while preflight & eject run
touch "$EJECT_PAUSE_FILE"
for _ in $(seq 1 12); do
  if ! pgrep -x nvidia-smi >/dev/null 2>&1; then
    break
  fi
  sleep 0.25
done

find_managed_llm_pids() {
  python3 - <<'PY'
import os
patterns = (
    "run-webui-stack.sh",
    "model_switcher.py",
    "open-webui",
    "llama-server",
    "run-llamacpp-server.sh",
    "run-1cat-server.sh",
    "run-1cat-inkling2.sh",
    "vllm.entrypoints",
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
    if not cmd or "v100-safe-eject" in cmd or "v100-tray-indicator" in cmd:
        continue
    if any(p in cmd for p in patterns):
        found.append((pid, cmd[:90]))
for pid, cmd in sorted(found):
    print(f"{pid}\t{cmd}")
PY
}

stop_managed_llm_stack() {
  # 1. Politely unload any loaded model via switcher API if :8100 is up
  if ss -tln 2>/dev/null | grep -q ":8100 "; then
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
    with urllib.request.urlopen(req, timeout=15) as r:
        r.read()
except Exception:
    pass
PY
  fi

  # 2. Send SIGTERM to managed LLM processes (triggers run-webui-stack.sh cleanup trap)
  local pids
  pids="$(find_managed_llm_pids | awk -F'\t' '{print $1}')"
  if [[ -n "$pids" ]]; then
    echo "  -> Sending SIGTERM to managed LLM PIDs: $(echo "$pids" | tr '\n' ' ')"
    for p in $pids; do
      kill -TERM "$p" 2>/dev/null || true
    done
  fi

  # 3. Wait up to 12s for clean exit
  for _ in $(seq 1 24); do
    pids="$(find_managed_llm_pids | awk -F'\t' '{print $1}')"
    [[ -z "$pids" ]] && return 0
    sleep 0.5
  done

  # 4. Escalate to SIGKILL only for stubborn managed LLM processes
  pids="$(find_managed_llm_pids | awk -F'\t' '{print $1}')"
  if [[ -n "$pids" ]]; then
    echo "  -> Escalating to SIGKILL for remaining PIDs: $(echo "$pids" | tr '\n' ' ')"
    for p in $pids; do
      kill -KILL "$p" 2>/dev/null || true
    done
    sleep 1
  fi
}

echo "============================================================"
echo "  Dual Tesla V100 — Safe Thunderbolt Eject"
echo "============================================================"
echo

MANAGED="$(find_managed_llm_pids || true)"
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
  stop_managed_llm_stack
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
  echo "============================================================"
  echo "  DONE — Enclosure safely detached."
  echo "============================================================"
else
  echo "Eject exited with code $status."
fi
read -r -p "Press Enter to close..."
exit $status

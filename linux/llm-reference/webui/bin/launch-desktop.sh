#!/usr/bin/env bash
set -euo pipefail

# Desktop shortcut launcher for V100 Local Lab (Open WebUI + Switcher).
# Supervised via systemd --user (v100-open-webui.service -> Requires=v100-switcher.service).
# No lingering terminal window; logs live in `journalctl --user -u v100-switcher -u v100-open-webui`.

PORT="${WEBUI_PORT:-8080}"
URL="http://127.0.0.1:${PORT}"

systemctl --user start v100-open-webui.service

for _ in $(seq 1 40); do
    if curl -sf "${URL}/" >/dev/null 2>&1; then
        break
    fi
    sleep 0.5
done

nohup xdg-open "${URL}" >/dev/null 2>&1 </dev/null &

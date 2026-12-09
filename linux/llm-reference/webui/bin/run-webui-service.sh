#!/usr/bin/env bash
# systemd --user ExecStart wrapper for Open WebUI wired to v100-switcher.service (:8100).
set -euo pipefail

SWITCHER_KEY_FILE="${HOME}/v100-llm/webui/data/.switcher_api_key"
mkdir -p ${HOME}/v100-llm/webui/data
if [[ ! -s "$SWITCHER_KEY_FILE" ]]; then
    (
        umask 077
        ${HOME}/v100-llm/webui/venv/bin/python -c 'import secrets; print(secrets.token_urlsafe(32))' > "$SWITCHER_KEY_FILE"
    )
fi
chmod 600 "$SWITCHER_KEY_FILE"

OPENAI_KEYS="$(tr -d '[:space:]' < "$SWITCHER_KEY_FILE")"
OPENAI_CONFIGS='{"0":{"provider":"llama.cpp","headers":{"X-OpenWebUI-Status-Events":"1","X-OpenWebUI-Task":"{{TASK}}","X-OpenWebUI-Chat-Id":"{{CHAT_ID}}","X-OpenWebUI-Message-Id":"{{MESSAGE_ID}}","X-OpenWebUI-User-Message-Parent-Id":"{{USER_MESSAGE_PARENT_ID}}","X-OpenWebUI-User-Id":"{{USER_ID}}"}}}'

# Wait briefly for v100-switcher (:8100) to finish binding
for _ in $(seq 1 30); do
    if curl -sf -H "Authorization: Bearer ${OPENAI_KEYS}" "http://127.0.0.1:8100/v1/models" >/dev/null 2>&1; then
        break
    fi
    sleep 0.5
done

exec ${HOME}/v100-llm/webui/bin/run-webui.sh \
    --host 0.0.0.0 \
    --port 8080 \
    --auth true \
    --openai-urls "http://127.0.0.1:8100/v1" \
    --openai-keys "$OPENAI_KEYS" \
    --openai-configs "$OPENAI_CONFIGS"

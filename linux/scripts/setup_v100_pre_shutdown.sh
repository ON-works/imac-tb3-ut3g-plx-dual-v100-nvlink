#!/usr/bin/env bash
# Install Dual Tesla V100 clean pre-shutdown systemd hook + 15s stop timeout cap.
# Usage: sudo bash /mnt/shared/v100-tests/linux/scripts/setup_v100_pre_shutdown.sh
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
  echo "ERROR: run with sudo." >&2
  exit 1
fi

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_SCRIPT="$SRC_DIR/v100-pre-shutdown.sh"

if [[ ! -f "$SRC_SCRIPT" ]]; then
  echo "ERROR: missing $SRC_SCRIPT" >&2
  exit 1
fi

install -m 0755 -o root -g root "$SRC_SCRIPT" /usr/local/sbin/v100-pre-shutdown.sh

cat > /etc/systemd/system/v100-pre-shutdown.service <<'EOF'
[Unit]
Description=Dual Tesla V100 Clean Pre-Shutdown Unload & Unbind
After=local-fs.target network.target nvidia-persistenced.service mnt-shared.mount
Wants=local-fs.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/true
ExecStop=/usr/local/sbin/v100-pre-shutdown.sh
TimeoutStopSec=35

[Install]
WantedBy=multi-user.target
EOF

mkdir -p /etc/systemd/system.conf.d
cat > /etc/systemd/system.conf.d/90-v100-fast-shutdown.conf <<'EOF'
[Manager]
DefaultTimeoutStopSec=15s
EOF

systemctl daemon-reload
systemctl enable --now v100-pre-shutdown.service

echo "=== Verification ==="
systemctl is-enabled v100-pre-shutdown.service
systemctl is-active v100-pre-shutdown.service
systemctl show -p DefaultTimeoutStopUSec
echo "Installed cleanly. Test dry-run anytime with: /usr/local/sbin/v100-pre-shutdown.sh --dry-run"

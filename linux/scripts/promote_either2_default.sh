#!/usr/bin/env bash
# Promotes verified 6.8.12-v100either2 (v100either2-test) to the default GRUB entry,
# preserving 6.8.12-v100demand1 (v100demand1-default), 6.8.12-v100either1, and
# 6.8.0-149-generic intact as GRUB menu fallbacks.
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
  echo "ERROR: run with sudo: sudo $0" >&2
  exit 1
fi

AUTO_YES=0
[[ "${1:-}" == "--yes" ]] && AUTO_YES=1

V100_USER="${SUDO_USER:-$USER}"
V100_HOME="$(getent passwd "$V100_USER" | cut -d: -f6)"
CFG="/etc/default/grub.d/99-v100-demand1.cfg"
BAK_DIR="${V100_BAK_DIR:-$V100_HOME/v100-tests/grub-backup-pre-either2-promote-$(date +%Y%m%d-%H%M%S)}"

if ! grep -q "v100either2-test" /boot/grub/grub.cfg; then
  echo "ERROR: v100either2-test not found in /boot/grub/grub.cfg; run install_either2_candidate.sh first." >&2
  exit 1
fi

echo "=== PLANNED GRUB DEFAULT PROMOTION ==="
echo "  Config file      : $CFG"
echo "  New GRUB_DEFAULT : v100either2-test (6.8.12-v100either2)"
echo "  Backup directory : $BAK_DIR"
if [[ $AUTO_YES -ne 1 ]]; then
  read -r -p "Promote v100either2-test to default GRUB entry and run update-grub? [y/N] " ans
  [[ "$ans" =~ ^[Yy]$ ]] || { echo "Aborted."; exit 0; }
fi

mkdir -p "$BAK_DIR"
[[ -f "$CFG" ]] && cp -a "$CFG" "$BAK_DIR/"
cp -a /boot/grub/grub.cfg "$BAK_DIR/grub.cfg.pre"

cat > "$CFG" <<'EOF'
# Default boot target for validated Dual-V100 setup (6.8.12-v100either2,
# either TB3 port 06:01.0 / 06:04.0 + cold-boot + live hot-swap),
# pinned by explicit top-level custom menuentry ID so APT updates to other
# kernels cannot shift GRUB_DEFAULT or inject V100 args into stock entries.
# Fallbacks preserved in GRUB menu: v100demand1-default (6.8.12-v100demand1),
# v100either1-test (6.8.12-v100either1), and 6.8.0-149-generic.
GRUB_DEFAULT="v100either2-test"
GRUB_SAVEDEFAULT=false
GRUB_TIMEOUT_STYLE=menu
GRUB_TIMEOUT=15
EOF

update-grub

echo "=== VERIFYING GENERATED /boot/grub/grub.cfg ==="
grep -E 'set default=|v100either2-test|v100demand1-default|v100either1-test' /boot/grub/grub.cfg | head -n 10
echo ""
echo "=== PROMOTION COMPLETE ==="
echo "Default GRUB entry is now: v100either2-test (6.8.12-v100either2)"
echo "Backup saved to: $BAK_DIR"
echo "Instant rollback to demand1:"
echo "  sudo cp '$BAK_DIR/99-v100-demand1.cfg' /etc/default/grub.d/99-v100-demand1.cfg && sudo update-grub"

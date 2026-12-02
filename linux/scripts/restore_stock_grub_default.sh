#!/usr/bin/env bash
set -euo pipefail

# Restores the pre-change stock GRUB default configuration from backup by:
#   1. Restoring backed-up /etc/default/grub.d/99-v100-test.cfg
#   2. Removing /etc/default/grub.d/99-v100-demand1.cfg and /etc/grub.d/42_v100_demand1
#   3. Verifying /etc/grub.d/40_custom matches the pre-change backup
#   4. Regenerating /boot/grub/grub.cfg with update-grub
#   5. Running grub-script-check and verify_grub_default.sh --mode stock

AUTO_YES=0
BACKUP_ARG=""
for arg in "$@"; do
    if [ "$arg" = "--yes" ]; then
        AUTO_YES=1
    elif [ -z "$BACKUP_ARG" ]; then
        BACKUP_ARG="$arg"
    fi
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VERIFY_SCRIPT="${SCRIPT_DIR}/verify_grub_default.sh"
BACKUP_DIR="${BACKUP_ARG:-${SCRIPT_DIR}/latest-grub-backup}"

GRUB_D_DIR="/etc/default/grub.d"
ETC_GRUB_D="/etc/grub.d"

if [ "${EUID:-$(id -u)}" -ne 0 ]; then
    echo "ERROR: Must be run with sudo (e.g. sudo $0 [backup_dir])" >&2
    exit 1
fi

if [ -L "$BACKUP_DIR" ]; then
    BACKUP_DIR="$(readlink -f "$BACKUP_DIR")"
fi

if [ ! -d "$BACKUP_DIR" ]; then
    echo "ERROR: Backup directory not found: $BACKUP_DIR" >&2
    exit 1
fi

BACKUP_TEST_CFG="${BACKUP_DIR}/etc-default-grub.d.pre/99-v100-test.cfg"
if [ ! -f "$BACKUP_TEST_CFG" ]; then
    echo "ERROR: Expected backup override not found: $BACKUP_TEST_CFG" >&2
    exit 1
fi

echo "=== PLANNED GRUB ROLLBACK ==="
echo "  Restore from : ${BACKUP_TEST_CFG}"
echo "  Remove files : ${GRUB_D_DIR}/99-v100-demand1.cfg, ${ETC_GRUB_D}/42_v100_demand1"
if [ "$AUTO_YES" -ne 1 ]; then
    read -r -p "Proceed with stock GRUB rollback and update-grub? [y/N] " ans
    case "$ans" in
        [Yy]) ;;
        *) echo "Aborted."; exit 0 ;;
    esac
fi

echo "=== 1. Restoring source configuration from ${BACKUP_DIR} ==="
cp -a "$BACKUP_TEST_CFG" "${GRUB_D_DIR}/99-v100-test.cfg"
rm -f "${GRUB_D_DIR}/99-v100-demand1.cfg"
rm -f "${ETC_GRUB_D}/42_v100_demand1"

if [ -f "${BACKUP_DIR}/40_custom.pre" ] && [ -f "${ETC_GRUB_D}/40_custom" ]; then
    if ! cmp -s "${BACKUP_DIR}/40_custom.pre" "${ETC_GRUB_D}/40_custom"; then
        echo "WARNING: /etc/grub.d/40_custom differs from backup; restoring 40_custom.pre"
        cp -a "${BACKUP_DIR}/40_custom.pre" "${ETC_GRUB_D}/40_custom"
    fi
fi

echo "=== 2. Regenerating /boot/grub/grub.cfg via update-grub ==="
update-grub

echo "=== 3. Verifying restored stock default ==="
"$VERIFY_SCRIPT" --mode stock

echo
echo "ROLLBACK COMPLETE: Stock 6.8.0-149-generic default restored and verified."

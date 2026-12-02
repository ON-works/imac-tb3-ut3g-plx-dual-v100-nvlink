#!/usr/bin/env bash
# Installs ONLY the isolated 6.8.12-v100either2 image + headers packages,
# verifies DKMS (nvidia/580.178.04 + snd_hda_macbookpro/0.1), and adds the
# non-default GRUB entry /etc/grub.d/44_v100_either2 (leaving 6.8.12-v100demand1,
# 6.8.12-v100either1, and GRUB_DEFAULT="v100demand1-default" completely untouched).
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
  echo "ERROR: run with sudo: sudo $0" >&2
  exit 1
fi

AUTO_YES=0
[[ "${1:-}" == "--yes" ]] && AUTO_YES=1

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
V100_USER="${SUDO_USER:-$USER}"
V100_HOME="$(getent passwd "$V100_USER" | cut -d: -f6)"
BUILD_DIR="${V100_BUILD_DIR:-$V100_HOME/v100-tests/kernel-build-6.8.0-149-either2}"
ROOT_SRC="$(findmnt -no SOURCE / || true)"
ROOT_FSTYPE="$(findmnt -no FSTYPE / || true)"
ROOT_UUID="${V100_ROOT_UUID:-$(findmnt -no UUID / || true)}"
if [[ -z "$ROOT_UUID" ]]; then
  echo "ERROR: could not detect root filesystem UUID (set V100_ROOT_UUID)." >&2
  exit 1
fi
KREL="6.8.12-v100either2"

echo "=== PLANNED KERNEL & GRUB CHANGES ==="
echo "  Target user home : $V100_HOME (user=$V100_USER)"
echo "  Build directory  : $BUILD_DIR"
echo "  Root filesystem  : ${ROOT_SRC:-unknown} (${ROOT_FSTYPE:-unknown}, UUID=$ROOT_UUID)"
echo "  Kernel release   : $KREL"
echo "  GRUB entry file  : /etc/grub.d/44_v100_either2 (non-default entry 'v100either2-test')"
if [[ $AUTO_YES -ne 1 ]]; then
  read -r -p "Proceed with installation and update-grub? [y/N] " ans
  [[ "$ans" =~ ^[Yy]$ ]] || { echo "Aborted."; exit 0; }
fi
IMG_DEB="$BUILD_DIR/linux-image-6.8.12-v100either2_6.8.0-149.149+v100either2_amd64.deb"
HDR_DEB="$BUILD_DIR/linux-headers-6.8.12-v100either2_6.8.0-149.149+v100either2_amd64.deb"

echo "=== 1. Verifying exact .deb SHA-256 checksums ==="
sha256sum -c - <<EOF
c19cdd4dc0d1bc36d8b5423a46ccc5c54d3ffc43bcd97f4966a66fc227699573  $IMG_DEB
25006f921c94da1020eede8b9c798fa37e2840b55dc68e43a96741e98f3126aa  $HDR_DEB
EOF

echo "=== 2. Installing isolated $KREL image + headers (skipping if already installed) ==="
if dpkg-query -W -f='${Status}\n' "linux-image-$KREL" "linux-headers-$KREL" 2>/dev/null | grep -c '^install ok installed$' | grep -qx '2'; then
  echo "Packages linux-image-$KREL and linux-headers-$KREL already installed; skipping dpkg -i."
else
  dpkg -i "$IMG_DEB" "$HDR_DEB"
fi

echo "=== 3. Verifying DKMS modules for $KREL ==="
dkms autoinstall -k "$KREL" || true
DKMS_OUT=$(dkms status -k "$KREL")
printf '%s\n' "$DKMS_OUT"
if ! grep -q "nvidia/.*installed" <<< "$DKMS_OUT"; then
  echo "ERROR: NVIDIA DKMS module is NOT installed for $KREL!" >&2
  exit 1
fi
if dkms status snd_hda_macbookpro 2>/dev/null | grep -q "snd_hda_macbookpro"; then
  if ! grep -q "snd_hda_macbookpro/.*installed" <<< "$DKMS_OUT"; then
    echo "ERROR: Optional host DKMS module snd_hda_macbookpro is registered but NOT installed for $KREL!" >&2
    exit 1
  fi
  echo "DKMS CHECK: nvidia AND optional snd_hda_macbookpro INSTALLED FOR $KREL"
else
  echo "DKMS CHECK: nvidia INSTALLED FOR $KREL (snd_hda_macbookpro not registered on this host; skipped)"
fi

echo "=== 4. Verifying kernel image & initramfs ==="
ls -lh "/boot/vmlinuz-$KREL" "/boot/initrd.img-$KREL"

echo "=== 5. Creating non-default GRUB entry /etc/grub.d/44_v100_either2 ==="
cat > /etc/grub.d/44_v100_either2 <<GRUBEOF
#!/bin/sh
exec tail -n +3 \$0
# Isolated non-default test entry for 6.8.12-v100either2 (v100_tb_mode=either + cold-boot empty-window fix).
# Leaves 42_v100_demand1 (v100demand1-default), 43_v100_either1, and 99-v100-demand1.cfg untouched.
menuentry 'Ubuntu (Dual V100 TEST either2 cold-boot+hotplug, Linux 6.8.12-v100either2)' --class ubuntu --class gnu-linux --class gnu --class os \$menuentry_id_option 'v100either2-test' {
	recordfail
	load_video
	gfxmode \$linux_gfx_mode
	insmod gzio
	if [ x\$grub_platform = xxen ]; then insmod xzio; insmod lzopio; fi
	insmod part_gpt
	insmod ext2
	search --no-floppy --fs-uuid --set=root ${ROOT_UUID}
	echo	'Loading Linux 6.8.12-v100either2 (v100_tb_mode=either) ...'
	linux	/boot/vmlinuz-6.8.12-v100either2 root=UUID=${ROOT_UUID} ro  quiet splash \$vt_handoff v100_tb_mode=either v100_pci_trace=1 modprobe.blacklist=nouveau module_blacklist=nouveau
	echo	'Loading initial ramdisk ...'
	initrd	/boot/initrd.img-6.8.12-v100either2
}
GRUBEOF
chmod 755 /etc/grub.d/44_v100_either2

echo "=== 6. Running update-grub & verifying default baseline untouched ==="
update-grub
grep -E "v100demand1-default|v100either1-test|v100either2-test" /boot/grub/grub.cfg
"$SCRIPT_DIR/verify_grub_default.sh" --mode demand1

echo ""
echo "=== INSTALL & VERIFICATION COMPLETE ==="
echo "Default boot remains: v100demand1-default (6.8.12-v100demand1)"
echo "Frozen hot-plug baseline remains: v100either1-test (6.8.12-v100either1)"
echo "Optional cleanup (exact packages, no wildcards):"
echo "  sudo rm -f /etc/grub.d/44_v100_either2 && sudo update-grub && sudo apt purge linux-image-6.8.12-v100either2 linux-headers-6.8.12-v100either2"
echo ""
echo "Next test (unplugged boot first, or plugged-in cold boot on Port 1/2):"
echo "  sudo grub-reboot v100either2-test && sudo poweroff"

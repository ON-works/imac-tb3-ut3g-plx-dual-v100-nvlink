#!/usr/bin/env bash
# Priority 2 Linux Hot-Swap Ergonomics Setup (iMac18,3 Dual Tesla V100):
#   1. /etc/modprobe.d/v100-headless-nodrm.conf
#      Disables nvidia_drm & nvidia_modeset for headless V100 compute GPUs,
#      preventing Xorg stale DRM fds (_nv000739kms shutdown oops) and allowing
#      v100-safe-eject.sh to unload nvidia.ko cleanly.
#   2. /etc/tmpfiles.d/v100-workload-lock.conf
#      Ensures /run/v100-workload.lock is 0660 (root:<group>) so both non-root model_switcher.py
#      (LOCK_SH) and root v100-safe-eject.sh (LOCK_EX) coordinate atomically.
#   3. Coalesced udev -> systemd oneshot (v100-hotplug-ready.service)
#      Automatically loads nvidia_uvm and starts nvidia-persistenced when 10de:1df2
#      binds on hot-plug (no manual modprobe needed; never auto-starts workloads).
#
# Rollback:
#   sudo rm -f /etc/modprobe.d/v100-headless-nodrm.conf \
#              /etc/tmpfiles.d/v100-workload-lock.conf \
#              /etc/udev/rules.d/99-v100-hotplug-uvm.rules \
#              /etc/systemd/system/v100-hotplug-ready.service \
#              /usr/local/sbin/v100-hotplug-ready.sh
#   sudo udevadm control --reload-rules && sudo systemctl daemon-reload
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
  echo "ERROR: run with sudo: sudo $0" >&2
  exit 1
fi

echo "=== 1. Installing /etc/modprobe.d/v100-headless-nodrm.conf ==="
cat > /etc/modprobe.d/v100-headless-nodrm.conf <<'EOF'
# Dual Tesla V100 (10de:1df2) are strictly headless compute GPUs (0 display outputs;
# internal Radeon RX 480 amdgpu drives Xorg). Preventing nvidia_drm / nvidia_modeset
# from loading eliminates stale Xorg /dev/dri/card* fds across TB3 hot-swap
# (_nv000739kms NULL+0x40 oops on Xorg exit) and allows clean nvidia.ko unload on eject.
install nvidia_drm /bin/true
install nvidia_modeset /bin/true
EOF
chmod 644 /etc/modprobe.d/v100-headless-nodrm.conf

V100_USER="${SUDO_USER:-$USER}"
V100_GROUP="$(id -gn "$V100_USER")"
V100_HOME="$(getent passwd "$V100_USER" | cut -d: -f6)"
V100_RESOLVER="${V100_RESOLVER:-$V100_HOME/v100-llm/bin/resolve_v100_gpus.py}"

echo "=== 2. Installing /etc/tmpfiles.d/v100-workload-lock.conf (0660 root:${V100_GROUP}) ==="
cat > /etc/tmpfiles.d/v100-workload-lock.conf <<EOF
f /run/v100-workload.lock 0660 root ${V100_GROUP} -
EOF
chmod 644 /etc/tmpfiles.d/v100-workload-lock.conf
systemd-tmpfiles --create /etc/tmpfiles.d/v100-workload-lock.conf
chown "root:${V100_GROUP}" /run/v100-workload.lock
chmod 660 /run/v100-workload.lock

echo "=== 3. Installing coalesced hot-plug bring-up helper + systemd oneshot + udev rule ==="
cat > /usr/local/sbin/v100-hotplug-ready.sh <<'EOF'
#!/usr/bin/env bash
# Coalesced hot-plug helper triggered when 10de:1df2 binds to nvidia.
# Waits for both GPUs under the same carrier, verifies eject lock is clear,
# loads nvidia_uvm, starts nvidia-persistenced, and runs resolve_v100_gpus.py --check-only.
# Never auto-starts LLM workloads.
set -euo pipefail
LOCK_FILE="/run/v100-workload.lock"

# Bounded retry (up to 10s) if exclusive eject lock is currently held
exec 9>"$LOCK_FILE"
locked=0
for _ in 1 2 3 4 5 6 7 8 9 10; do
  if flock -n -s 9; then
    locked=1
    break
  fi
  sleep 1
done
if [[ $locked -eq 0 ]]; then
  logger -t v100-hotplug-ready "STATE=deferred_by_eject: exclusive lock held on $LOCK_FILE after 10s"
  exit 0
fi

# Wait up to 8s for BOTH 10de:1df2 GPUs under the same carrier to bind
found=0
for _ in 1 2 3 4 5 6 7 8; do
  found=0
  for d in /sys/bus/pci/drivers/nvidia/0000:*; do
    [[ -d "$d" ]] || continue
    if [[ "$(cat "$d/vendor" 2>/dev/null || true)" == "0x10de" && \
          "$(cat "$d/device" 2>/dev/null || true)" == "0x1df2" ]]; then
      found=$((found + 1))
    fi
  done
  [[ $found -ge 2 ]] && break
  sleep 1
done

if [[ $found -ne 2 ]]; then
  logger -t v100-hotplug-ready "STATE=partial_gpus_present: found=$found (expected 2 x 10de:1df2); skipping bring-up."
  exit 0
fi

modprobe nvidia_uvm
if command -v nvidia-modprobe >/dev/null 2>&1; then
  nvidia-modprobe -u -c=0 || logger -t v100-hotplug-ready "WARNING: nvidia-modprobe -u -c=0 failed"
fi
if ! systemctl start nvidia-persistenced.service; then
  logger -t v100-hotplug-ready "ERROR: failed to start nvidia-persistenced.service"
  exit 1
fi
if ! "${V100_RESOLVER}" --select AB --check-only >/dev/null 2>&1; then
  logger -t v100-hotplug-ready "STATE=preflight_failed: nvidia_uvm loaded, but resolve_v100_gpus.py --check-only failed."
  exit 1
fi
logger -t v100-hotplug-ready "STATE=ready: 2 x 10de:1df2 bound, nvidia_uvm loaded, nvidia-persistenced active, resolve_v100_gpus PASS."
EOF
sed -i "s|\${V100_RESOLVER}|${V100_RESOLVER}|g" /usr/local/sbin/v100-hotplug-ready.sh
chmod 755 /usr/local/sbin/v100-hotplug-ready.sh

cat > /etc/systemd/system/v100-hotplug-ready.service <<'EOF'
[Unit]
Description=Dual Tesla V100 TB3 Hot-Plug UVM & Persistenced Bring-Up
After=local-fs.target

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/v100-hotplug-ready.sh
EOF
chmod 644 /etc/systemd/system/v100-hotplug-ready.service

cat > /etc/udev/rules.d/99-v100-hotplug-uvm.rules <<'EOF'
# Coalesced hot-plug bring-up for headless Dual Tesla V100 (10de:1df2)
ACTION=="bind", SUBSYSTEM=="pci", DRIVER=="nvidia", ATTR{vendor}=="0x10de", ATTR{device}=="0x1df2", RUN+="/usr/bin/systemctl --no-block start v100-hotplug-ready.service"
EOF
chmod 644 /etc/udev/rules.d/99-v100-hotplug-uvm.rules

echo "=== 4. Reloading systemd & udev rules ==="
systemctl daemon-reload
udevadm control --reload-rules

TARGET_KREL="${V100_KREL:-$(uname -r)}"
echo "=== 5. Updating initramfs for target kernel ${TARGET_KREL} ==="
update-initramfs -u -k "${TARGET_KREL}"

echo ""
echo "=== PRIORITY 2 SETUP COMPLETE ==="
echo "Verify files:"
ls -l /etc/modprobe.d/v100-headless-nodrm.conf \
      /etc/tmpfiles.d/v100-workload-lock.conf \
      /etc/udev/rules.d/99-v100-hotplug-uvm.rules \
      /etc/systemd/system/v100-hotplug-ready.service \
      /usr/local/sbin/v100-hotplug-ready.sh \
      /run/v100-workload.lock

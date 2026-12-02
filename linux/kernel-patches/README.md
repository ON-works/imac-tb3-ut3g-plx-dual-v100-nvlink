# Linux Kernel Patch Stack (`6.8.12-v100either2`)

Ordered PCIe / Thunderbolt 3 hotplug resource-carving patches for dual large-BAR GPUs (e.g., Dual NVIDIA Tesla V100 SXM2 `10de:1df2`, `2 × 32 GiB` 64-bit prefetchable BAR1) behind a PLX PEX8749 (`10b5:8749`) switch on Apple Intel TB3 hardware (`iMac18,3` / Alpine Ridge `05:00.0` → `06:01.0` & `06:04.0`).

## Base Kernel (Exact Tested Source vs. Emitted Release)

- **OS:** Ubuntu 24.04.4 LTS (`noble`, x86_64)
- **Ubuntu source package:** `linux-source-6.8.0` version **`6.8.0-149.149`**
- **Source tarball SHA-256 (`/usr/src/linux-source-6.8.0.tar.bz2`):** `6aae16a368cc24fe1a6132bf4a012c55c4b3f8bd8c77aca4523937da1b1e3ad4`
- **Upstream Makefile version:** `6.8.12` (`VERSION=6`, `PATCHLEVEL=8`, `SUBLEVEL=12`)
- **Emitted `make kernelrelease`:** `6.8.12-v100either2` (`CONFIG_LOCALVERSION="-v100either2"`)
- **License:** Linux kernel patches are **`GPL-2.0-only`** (matching `drivers/pci/setup-bus.c`; see `../../LICENSES/GPL-2.0-only.txt`).

## Patch Order (Exact — Do Not Reorder)

Verify integrity before applying:

```bash
sha256sum -c CHECKSUMS.sha256
```

1. `01-v100-telemetry.patch` — Adds `/sys/kernel/v100_tb/status` telemetry and TB3 root-port discovery (`0000:00:1c.4` → `05:00.0` → `06:01.0` / `06:04.0`).
2. `02-v100-tb-pref128.patch` — Implements the safe 64-bit prefetchable (`PREF64`) + `MEM32` bridge pre-carving mechanism on the TB3 upstream/downstream bridges.
3. `03-v100-demand1-incremental.patch` — Adds demand-based distribution policy (`dist_policy=demand`) and strict sibling-bridge isolation (0 sibling window moves).
4. `04-v100-either2-candidate.patch` — Adds `v100_tb_mode=either` (carves `2 × 96 GiB PREF64 @ 32 GiB` + `2 × 48 MiB MEM32 @ 16 MiB` across both TB3 ports `06:01.0` & `06:04.0`, allocator-derived `208 GiB` on `05:00.0`), fixes plugged-in cold-boot validation when Apple EFI overlaps `06:01.0` onto an empty `06:04.0`, and preserves `resolve_v100_gpus.py` sysfs telemetry compatibility.

## Reproducible Build Steps (Ubuntu 24.04, `ext4` filesystem required)

> **Note:** Build on a case-sensitive Linux filesystem (`ext4` / `xfs`), **not** NTFS (`/mnt/shared`), because the Linux kernel source tree contains POSIX symlinks and case-colliding netfilter headers.

```bash
# 1. Install build prerequisites and Ubuntu 6.8 kernel source
sudo apt-get update
sudo apt-get install -y build-essential bc bison flex libssl-dev libelf-dev \
    dwarves zstd debhelper rsync kmod cpio linux-source-6.8.0

# 2. Extract source into a working directory on ext4
mkdir -p ~/v100-kernel-build && cd ~/v100-kernel-build
tar -xjf /usr/src/linux-source-6.8.0.tar.bz2
cd linux-source-6.8.0

# 3. Apply the 4 patches in exact order
PATCH_DIR=/mnt/shared/v100-tests/linux/kernel-patches
patch -p1 < "$PATCH_DIR/01-v100-telemetry.patch"
patch -p1 < "$PATCH_DIR/02-v100-tb-pref128.patch"
patch -p1 < "$PATCH_DIR/03-v100-demand1-incremental.patch"
patch -p1 < "$PATCH_DIR/04-v100-either2-candidate.patch"

# 4. Configure from running Ubuntu 6.8 config
cp /boot/config-$(uname -r) .config
scripts/config --set-str CONFIG_LOCALVERSION "-v100either2"
scripts/config --disable SYSTEM_TRUSTED_KEYS
scripts/config --disable SYSTEM_REVOCATION_KEYS
make olddefconfig

# 5. Compile-check setup-bus.c with W=1 (expect 0 warnings)
make -j"$(nproc)" W=1 drivers/pci/setup-bus.o

# 6. Run the 17-case userspace logic harness (expect 17/17 PASS)
gcc -Wall -Wextra -Werror -O2 \
    /mnt/shared/v100-tests/linux/harness/either_port_harness.c \
    -o /tmp/either_port_harness && /tmp/either_port_harness

# 7. Build installable Debian packages (linux-image + linux-headers)
make -j"$(nproc)" bindeb-pkg
```

## Installing & Enabling `v100_tb_mode=either`

- Install the resulting `linux-image-6.8.12-v100either2_*.deb` and `linux-headers-6.8.12-v100either2_*.deb` (see `../scripts/install_either2_candidate.sh` for safe side-by-side GRUB entry installation + DKMS rebuild verification).
- Boot with kernel command-line parameter:
  ```text
  v100_tb_mode=either
  ```
- Verify after boot:
  ```bash
  cat /sys/kernel/v100_tb/status
  # Expect: state=active mode=either dist_policy=demand active_ports=0000:06:01.0,0000:06:04.0
  ```
- For plug-and-play live hot-swap ergonomics (headless `nvidia_drm` suppression, `/run/v100-workload.lock`, `v100-safe-eject.sh`, and `udev` auto-ready service), see `../scripts/setup_v100_hotswap_ergonomics.sh`.

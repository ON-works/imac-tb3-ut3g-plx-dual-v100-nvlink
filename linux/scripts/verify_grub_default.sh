#!/usr/bin/env bash
set -euo pipefail

# Verifies GRUB configuration, default resolution (persistent + one-shot),
# entry uniqueness, kernel/initramfs artifacts, policy flags, and fallback
# cleanliness without modifying any system GRUB files.

MODE="demand1"
GRUB_CFG="/boot/grub/grub.cfg"
GRUB_ENV="/boot/grub/grubenv"
GRUB_D_DIR="/etc/default/grub.d"
BOOT_DIR="/boot"
CHECK_ARTIFACTS=1
CHECK_OVERRIDES=1
CUSTOM_ID="v100demand1-default"
EXPECTED_VER="6.8.12-v100demand1"
FALLBACK_VER="6.8.0-149-generic"
REQUIRE_TIMEOUT=15

usage() {
    cat <<'EOF'
Usage: verify_grub_default.sh [options]
  --mode <demand1|stock>   Expected default boot mode (default: demand1)
  --grub-cfg <path>        Path to grub.cfg (default: /boot/grub/grub.cfg)
  --grub-env <path>        Path to grubenv (default: /boot/grub/grubenv)
  --grub-d-dir <path>      Path to /etc/default/grub.d (default: /etc/default/grub.d)
  --boot-dir <path>        Host /boot directory for artifact existence checks (default: /boot)
  --custom-id <id>         Expected Option B custom entry ID (default: v100demand1-default)
  --expect-ver <ver>       Expected default kernel version suffix
  --fallback-ver <ver>     Expected clean fallback kernel version suffix (default: 6.8.0-149-generic)
  --no-artifact-check      Skip checking host /boot files (useful for offline unit tests)
  --no-override-check      Skip checking /etc/default/grub.d files (useful for offline unit tests)
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --mode)
            MODE="${2:?Missing value for --mode}"
            shift 2
            ;;
        --grub-cfg)
            GRUB_CFG="${2:?Missing value for --grub-cfg}"
            shift 2
            ;;
        --grub-env)
            GRUB_ENV="${2:?Missing value for --grub-env}"
            shift 2
            ;;
        --grub-d-dir)
            GRUB_D_DIR="${2:?Missing value for --grub-d-dir}"
            shift 2
            ;;
        --boot-dir)
            BOOT_DIR="${2:?Missing value for --boot-dir}"
            shift 2
            ;;
        --custom-id)
            CUSTOM_ID="${2:?Missing value for --custom-id}"
            shift 2
            ;;
        --expect-ver)
            EXPECTED_VER="${2:?Missing value for --expect-ver}"
            shift 2
            ;;
        --fallback-ver)
            FALLBACK_VER="${2:?Missing value for --fallback-ver}"
            shift 2
            ;;
        --no-artifact-check)
            CHECK_ARTIFACTS=0
            shift
            ;;
        --no-override-check)
            CHECK_OVERRIDES=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ "$MODE" != "demand1" ] && [ "$MODE" != "stock" ]; then
    echo "ERROR: --mode must be 'demand1' or 'stock' (got '$MODE')" >&2
    exit 2
fi

if [ "$MODE" = "stock" ] && [ "$EXPECTED_VER" = "6.8.12-v100demand1" ]; then
    EXPECTED_VER="$FALLBACK_VER"
fi

if [ ! -r "$GRUB_CFG" ]; then
    echo "ERROR: Cannot read $GRUB_CFG (run with sudo)" >&2
    exit 2
fi

if command -v grub-script-check >/dev/null 2>&1; then
    grub-script-check "$GRUB_CFG"
    echo "PASS: grub-script-check passed for $GRUB_CFG"
else
    echo "ERROR: grub-script-check command not found" >&2
    exit 2
fi

python3 - "$MODE" "$GRUB_CFG" "$GRUB_ENV" "$GRUB_D_DIR" "$BOOT_DIR" \
           "$CHECK_ARTIFACTS" "$CHECK_OVERRIDES" "$CUSTOM_ID" \
           "$EXPECTED_VER" "$FALLBACK_VER" "$REQUIRE_TIMEOUT" <<'PY'
import glob
import os
import re
import sys

(
    mode,
    cfg_path,
    env_path,
    grub_d_dir,
    boot_dir,
    check_artifacts_s,
    check_overrides_s,
    custom_id,
    expected_ver,
    fallback_ver,
    require_timeout_s,
) = sys.argv[1:]

check_artifacts = check_artifacts_s == "1"
check_overrides = check_overrides_s == "1"
require_timeout = int(require_timeout_s)

POLICY_TOKENS = [
    ("v100_tb_pref128", "v100_tb_pref128=1"),
    ("v100_tb_distribution", "v100_tb_distribution=demand"),
    ("v100_pci_trace", "v100_pci_trace=1"),
    ("modprobe.blacklist", "modprobe.blacklist=nouveau"),
    ("module_blacklist", "module_blacklist=nouveau"),
]
POLICY_PREFIXES = tuple(k + "=" for k, _ in POLICY_TOKENS)


def fail(msg):
    print(f"FAIL: {msg}", file=sys.stderr)
    sys.exit(1)


def find_block_end(text, open_brace_idx):
    """Return index of matching '}' for block starting at open_brace_idx."""
    n = len(text)
    i = open_brace_idx + 1
    depth = 1
    in_sq = False
    in_dq = False
    in_comment = False
    while i < n:
        ch = text[i]
        if in_comment:
            if ch == "\n":
                in_comment = False
            i += 1
            continue
        if in_sq:
            if ch == "'":
                in_sq = False
            i += 1
            continue
        if in_dq:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == '"':
                in_dq = False
            i += 1
            continue
        if ch == "#":
            # Only starts comment at line start or after whitespace/semicolon
            prev = text[i - 1] if i > 0 else "\n"
            if prev in " \t\n;{":
                in_comment = True
            i += 1
            continue
        if ch == "\\" and i + 1 < n:
            i += 2
            continue
        if ch == "'":
            in_sq = True
            i += 1
            continue
        if ch == '"':
            in_dq = True
            i += 1
            continue
        if ch == "$" and i + 1 < n and text[i + 1] == "{":
            # Skip parameter expansion ${...}
            j = i + 2
            while j < n and text[j] != "}":
                j += 1
            i = j + 1
            continue
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    fail("Unbalanced '{' while parsing grub.cfg")


def parse_entries(cfg_text):
    """Parse all menuentry blocks (including inside submenus) cleanly."""
    # Strip full-line comments when scanning headers, keeping exact offsets
    header_re = re.compile(
        r"""^[ \t]*menuentry[ \t]+(['"])((?:\\.|(?!\1).)*)\1([^\n{]*)\{""",
        flags=re.M,
    )
    entries = []
    pos = 0
    # Also find top-level submenu blocks just to track parent submenu ID
    submenu_re = re.compile(
        r"""^[ \t]*submenu[ \t]+(['"])((?:\\.|(?!\1).)*)\1([^\n{]*)\{""",
        flags=re.M,
    )
    submenus = []
    for sm in submenu_re.finditer(cfg_text):
        s_end = find_block_end(cfg_text, sm.end() - 1)
        sid_m = re.search(
            r"""(?:\$menuentry_id_option|--id)\s+(['"]?)([^\s'"{]+)\1""",
            sm.group(3),
        )
        submenus.append((sm.start(), s_end, sid_m.group(2) if sid_m else None))

    for m in header_re.finditer(cfg_text):
        start = m.start()
        if start < pos:
            continue
        title = m.group(2)
        rest = m.group(3)
        brace_idx = m.end() - 1
        end = find_block_end(cfg_text, brace_idx)
        body = cfg_text[brace_idx + 1 : end]

        id_m = re.search(
            r"""(?:^|\s)(?:\$menuentry_id_option|--id)\s+(['"]?)([^\s'"{]+)\1""",
            rest,
        )
        if r"\$menuentry_id_option" in rest:
            fail(f"Entry '{title}' has escaped \\$menuentry_id_option (GRUB will not recognize '--id')")
        mid = id_m.group(2) if id_m else None

        parent_sub = None
        for s_start, s_end, sid in submenus:
            if s_start < start and end < s_end:
                parent_sub = sid
                break

        linux_lines = re.findall(
            r"^[ \t]*(?:linux|linuxefi|linux16)[ \t]+(\S+)(.*)$",
            body,
            flags=re.M,
        )
        initrd_lines = re.findall(
            r"^[ \t]*(?:initrd|initrdefi|initrd16)[ \t]+(.+)$",
            body,
            flags=re.M,
        )
        entries.append(
            {
                "title": title,
                "id": mid,
                "parent_submenu": parent_sub,
                "full_id": f"{parent_sub}>{mid}" if (parent_sub and mid) else mid,
                "linux_lines": [(img, args.strip()) for img, args in linux_lines],
                "initrd_lines": [line.strip() for line in initrd_lines],
                "body": body,
            }
        )
        pos = end + 1
    return entries


def resolve_host_artifact(grub_path, host_boot_dir):
    """Map GRUB filesystem path (/boot/foo or /foo) to host filesystem path."""
    norm = grub_path.strip()
    candidates = []
    if norm.startswith("/boot/"):
        rel = norm[len("/boot/"):]
        candidates.append(os.path.join(host_boot_dir, rel))
        candidates.append(norm)
    elif norm.startswith("/"):
        rel = norm.lstrip("/")
        candidates.append(os.path.join(host_boot_dir, rel))
        candidates.append(norm)
    for c in candidates:
        if os.path.isfile(c):
            return c
    return None


def verify_entry_artifacts(entry, ver_label):
    if not entry["linux_lines"]:
        fail(f"Entry '{entry['title']}' ({entry['id']}) has no linux line")
    linux_img, linux_args = entry["linux_lines"][0]
    expected_vmlinuz = f"vmlinuz-{ver_label}"
    if os.path.basename(linux_img) != expected_vmlinuz:
        fail(
            f"Entry '{entry['title']}' kernel basename is '{os.path.basename(linux_img)}' "
            f"(path '{linux_img}'), expected '{expected_vmlinuz}'"
        )
    if check_artifacts:
        host_kernel = resolve_host_artifact(linux_img, boot_dir)
        if not host_kernel:
            fail(f"Kernel artifact referenced by GRUB ('{linux_img}') not found under '{boot_dir}'")
    if not any(tok.startswith("root=") for tok in linux_args.split()):
        fail(f"Entry '{entry['title']}' is missing root= argument")

    if not entry["initrd_lines"]:
        fail(f"Entry '{entry['title']}' ({entry['id']}) has no initrd line")
    initrd_tokens = []
    for line in entry["initrd_lines"]:
        initrd_tokens.extend(line.split())
    valid_initrd_names = {
        f"initrd.img-{ver_label}",
        f"initrd-{ver_label}.img",
        f"initramfs-{ver_label}.img",
    }
    matched_initrds = [t for t in initrd_tokens if os.path.basename(t) in valid_initrd_names]
    if not matched_initrds:
        fail(
            f"Entry '{entry['title']}' initrd tokens {initrd_tokens} do not include "
            f"matching initramfs for '{ver_label}'"
        )
    if check_artifacts:
        for tok in initrd_tokens:
            if not resolve_host_artifact(tok, boot_dir):
                fail(f"Initrd artifact referenced by GRUB ('{tok}') not found under '{boot_dir}'")
    return linux_img, linux_args, initrd_tokens


# 1. Check /etc/default/grub.d overrides
if check_overrides:
    if not os.path.isdir(grub_d_dir):
        fail(f"GRUB override directory missing: {grub_d_dir}")
    v100_cfgs = sorted(
        os.path.basename(p)
        for p in glob.glob(os.path.join(grub_d_dir, "*v100*"))
        if os.path.isfile(p)
    )
    if mode == "demand1":
        if os.path.exists(os.path.join(grub_d_dir, "99-v100-test.cfg")):
            fail(f"Conflicting old override 99-v100-test.cfg still exists in {grub_d_dir}")
        if v100_cfgs != ["99-v100-demand1.cfg"]:
            fail(f"Expected exactly ['99-v100-demand1.cfg'] in {grub_d_dir}, found {v100_cfgs}")
    else:
        if "99-v100-demand1.cfg" in v100_cfgs:
            fail(f"99-v100-demand1.cfg still active in {grub_d_dir} during stock check")
        if v100_cfgs != ["99-v100-test.cfg"]:
            fail(f"Expected exactly ['99-v100-test.cfg'] in {grub_d_dir}, found {v100_cfgs}")
    print(f"PASS: /etc/default/grub.d V100 override check ({v100_cfgs})")

# 2. Read grubenv + grub.cfg
env_vars = {}
if os.path.exists(env_path):
    with open(env_path, "r", errors="replace") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                env_vars[k] = v

with open(cfg_path, "r", errors="replace") as f:
    cfg = f.read()

default_matches = re.findall(r'^\s*set default="([^"]+)"', cfg, flags=re.M)
static_defaults = [d for d in default_matches if d != "${next_entry}"]
if len(static_defaults) != 1:
    fail(f"Expected 1 persistent 'set default=' line in {cfg_path}, found {static_defaults}")
static_default = static_defaults[0]

if static_default in ("${saved_entry}", "saved"):
    fail(f"Persistent default must not rely on saved_entry (got {static_default!r})")

next_entry = env_vars.get("next_entry", "")
saved_entry = env_vars.get("saved_entry", "")
effective_target = next_entry or static_default

print(f"grubenv next_entry  : {next_entry!r}")
print(f"grubenv saved_entry : {saved_entry!r}")
print(f"grub.cfg set default: {static_default!r}")
print(f"Effective target ID : {effective_target!r}")

if next_entry:
    fail(f"Pending one-shot grubenv next_entry={next_entry!r} would override persistent default!")

# Check visible menu timeout when configured
ts_matches = re.findall(r"^\s*set timeout_style=(\S+)", cfg, flags=re.M)
if ts_matches and ts_matches[0] != "menu":
    fail(f"Expected GRUB timeout_style=menu, found {ts_matches[0]!r}")
non_rec_timeouts = re.findall(r"^  (?:  )?set timeout=(\d+)", cfg, flags=re.M)
if require_timeout > 0 and non_rec_timeouts:
    if str(require_timeout) not in non_rec_timeouts:
        fail(f"Expected configured menu timeout {require_timeout}s in {cfg_path}, found {non_rec_timeouts}")

# 3. Parse all menuentry blocks
entries = parse_entries(cfg)
entries_by_id = {}
id_counts = {}
for e in entries:
    eid = e["id"]
    if eid:
        id_counts[eid] = id_counts.get(eid, 0) + 1
        entries_by_id[eid] = e

def resolve_target(target):
    if target in entries_by_id and id_counts.get(target, 0) == 1:
        return entries_by_id[target]
    if ">" in target:
        for e in entries:
            if e["full_id"] == target:
                return e
        leaf = target.split(">")[-1]
        if leaf in entries_by_id and id_counts.get(leaf, 0) == 1:
            return entries_by_id[leaf]
    if target.isdigit():
        idx = int(target)
        if 0 <= idx < len(entries):
            return entries[idx]
    return None

resolved = resolve_target(effective_target)
if not resolved:
    fail(f"Target '{effective_target}' could not be resolved uniquely in {cfg_path}")

print(f"Resolved Menu Title : {resolved['title']}")
print(f"Resolved Entry ID   : {resolved['id']}")
print(f"Parent Submenu      : {resolved['parent_submenu']}")

if mode == "demand1":
    if static_default != custom_id:
        fail(f"Persistent default is {static_default!r}, expected {custom_id!r}")
    if id_counts.get(custom_id, 0) != 1:
        fail(f"Expected exactly 1 entry with ID '{custom_id}', found {id_counts.get(custom_id, 0)}")
    if resolved["parent_submenu"] is not None:
        fail(f"Expected '{custom_id}' to be a top-level entry, but found inside submenu {resolved['parent_submenu']!r}")

    linux_img, linux_args, initrd_tokens = verify_entry_artifacts(resolved, expected_ver)
    print(f"Resolved Kernel Img : {linux_img}")
    print(f"Resolved Initrd     : {' '.join(initrd_tokens)}")
    print(f"Resolved Kernel Args: {linux_args}")

    tokens = linux_args.split()
    for key_prefix, exact_tok in POLICY_TOKENS:
        count = sum(1 for t in tokens if t == exact_tok)
        any_key = [t for t in tokens if t == exact_tok or t.startswith(key_prefix + "=")]
        if count != 1 or len(any_key) != 1:
            fail(
                f"Policy token mismatch for '{key_prefix}': expected exact '{exact_tok}' once, "
                f"found {any_key}"
            )
    print("PASS: Default Option B entry ID, uniqueness, kernel, initrd, and single-occurrence policy tokens verified.")

    # Verify fallback stock entry and clean fallback command lines
    fallback_entries = [
        e for e in entries
        if e["id"] and e["id"].startswith(f"gnulinux-{fallback_ver}-advanced-")
    ]
    if len(fallback_entries) != 1:
        fail(f"Expected 1 non-recovery fallback entry for {fallback_ver}, found {len(fallback_entries)}")
    fb = fallback_entries[0]
    fb_img, fb_args, fb_initrd = verify_entry_artifacts(fb, fallback_ver)

    stock_entries = [
        e for e in entries
        if e["id"] and e["id"] != custom_id and e["id"].startswith("gnulinux-")
    ]
    for se in stock_entries:
        for _, sargs in se["linux_lines"]:
            bad = [t for t in sargs.split() if t.startswith(POLICY_PREFIXES)]
            if bad:
                fail(f"Stock entry '{se['id']}' unexpectedly contains experiment flags: {bad}")
    print(
        f"PASS: Fallback entry '{fb['id']}' ({fb_img}, {' '.join(fb_initrd)}) "
        "and required artifacts verified (clean stock command line across all non-custom entries)."
    )
else:
    if id_counts.get(custom_id, 0) != 0:
        fail(f"Custom entry '{custom_id}' still exists in {cfg_path} during stock check")
    linux_img, linux_args, initrd_tokens = verify_entry_artifacts(resolved, expected_ver)
    print(f"Resolved Kernel Img : {linux_img}")
    print(f"Resolved Initrd     : {' '.join(initrd_tokens)}")
    print(f"Resolved Kernel Args: {linux_args}")
    bad = [t for t in linux_args.split() if t.startswith(POLICY_PREFIXES)]
    if bad:
        fail(f"Stock default unexpectedly contains experiment flags: {bad}")
    print(f"PASS: Effective GRUB default resolves cleanly to stock fallback '{expected_ver}' and required artifacts verified.")
PY

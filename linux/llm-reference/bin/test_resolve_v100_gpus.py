#!/usr/bin/env python3
"""
Regression test suite for resolve_v100_gpus.py using the captured live machine
fixture (/home/<user>/v100-llm/bin/fixtures/live-demand1-06_01) and synthetic
fault-injection clones.
"""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

RESOLVER = str(Path(__file__).resolve().parent / "resolve_v100_gpus.py")
LIVE_FIXTURE = os.environ.get(
    "V100_LIVE_FIXTURE",
    os.path.expanduser("~/v100-llm/bin/fixtures/live-demand1-06_01"),
)

spec = importlib.util.spec_from_file_location("resolve_v100_gpus", RESOLVER)
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


class TestResolveV100Gpus(unittest.TestCase):
    def clone_fixture(self) -> str:
        if not os.path.isdir(LIVE_FIXTURE):
            self.skipTest(f"Local live fixture not present: {LIVE_FIXTURE}")
        tmp = tempfile.mkdtemp(prefix="v100-guard-test-")
        dst = os.path.join(tmp, "fix")
        shutil.copytree(LIVE_FIXTURE, dst, symlinks=True)
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        return dst

    def run_guard(self, fix_dir: str, extra_args: list[str] | None = None) -> subprocess.CompletedProcess:
        uname_str = Path(fix_dir, "uname_r.txt").read_text(encoding="utf-8").strip()
        cmd = [
            "python3",
            RESOLVER,
            "--sysfs-root", os.path.join(fix_dir, "sys"),
            "--proc-cmdline", os.path.join(fix_dir, "proc", "cmdline"),
            "--uname-r", uname_str,
            "--smi-csv-file", os.path.join(fix_dir, "nvidia_smi.csv"),
        ]
        if extra_args:
            cmd.extend(extra_args)
        return subprocess.run(cmd, capture_output=True, text=True)

    def test_01_live_fixture_passes_and_preserves_stdout_formats(self):
        if not os.path.isdir(LIVE_FIXTURE):
            self.skipTest(f"Local live fixture not present: {LIVE_FIXTURE}")
        r_csv = self.run_guard(LIVE_FIXTURE, ["--select", "AB", "--format", "csv"])
        self.assertEqual(r_csv.returncode, 0, r_csv.stderr)
        self.assertEqual(
            r_csv.stdout.strip(),
            "GPU-00000000-0000-0000-0000-00000000000a,GPU-00000000-0000-0000-0000-00000000000b",
        )
        self.assertEqual(r_csv.stderr, "")

        r_a = self.run_guard(LIVE_FIXTURE, ["--select", "A", "--format", "csv"])
        self.assertEqual(r_a.returncode, 0)
        self.assertEqual(r_a.stdout.strip(), "GPU-00000000-0000-0000-0000-00000000000a")

        r_ids = self.run_guard(LIVE_FIXTURE, ["--select", "BA", "--format", "ids"])
        self.assertEqual(r_ids.returncode, 0)
        self.assertEqual(r_ids.stdout.strip(), "1,0")

    def test_02_bdf_normalization_preserves_nonzero_domain(self):
        self.assertEqual(mod.normalize_pci_bdf("00000000:0D:00.0"), "0000:0d:00.0")
        self.assertEqual(mod.normalize_pci_bdf("00010000:0D:00.0"), "10000:0d:00.0")
        self.assertEqual(mod.normalize_pci_bdf("0000:14:00.0"), "0000:14:00.0")
        with self.assertRaises(mod.PreflightError):
            mod.normalize_pci_bdf("invalid-bdf")

    def test_03_rejects_wrong_gpu_device_id_0x1db6(self):
        fix = self.clone_fixture()
        dev_file = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:0d:00.0/device")))
        dev_file.write_text("0x1db6\n", encoding="utf-8")
        res = self.run_guard(fix, ["--format", "csv"])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("PCI ID mismatch", res.stderr)
        self.assertEqual(res.stdout, "")

    def test_04_rejects_unbound_or_wrong_driver(self):
        fix = self.clone_fixture()
        drv_link = os.path.join(
            os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:14:00.0")),
            "driver",
        )
        os.unlink(drv_link)
        res = self.run_guard(fix, ["--format", "csv"])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("no bound kernel driver", res.stderr)

    def test_05_rejects_unassigned_bar1_or_nonzero_bar2_upper_slot(self):
        fix = self.clone_fixture()
        res_file = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:0d:00.0/resource")))
        lines = res_file.read_text(encoding="utf-8").splitlines()
        orig_line2 = lines[2]
        lines[2] = "0x0000000000000001 0x0000000000000001 0x0000000000000200"
        res_file.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res = self.run_guard(fix, ["--format", "csv"])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("BAR2 slot (index 2", res.stderr)

        lines[2] = orig_line2
        lines[1] = "0x0000000000000000 0x0000000000000000 0x0000000000000000"
        res_file.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res2 = self.run_guard(fix, ["--format", "csv"])
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("BAR1 (index 1) is unassigned/disabled", res2.stderr)

    def test_06_rejects_bar_outside_parent_bridge_window(self):
        fix = self.clone_fixture()
        res_file = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:0c:08.0/resource")))
        lines = res_file.read_text(encoding="utf-8").splitlines()
        lines[15] = "0x0000004000000000 0x00000047ffffffff 0x0000000000102201"
        res_file.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res = self.run_guard(fix, ["--format", "csv"])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("NOT contained inside plx_dn (0000:0c:08.0) PREF window (index 15)", res.stderr)

    def test_07_rejects_port_06_04_on_demand1_without_either_port_kernel_evidence(self):
        fix = self.clone_fixture()
        old_09 = os.path.join(
            fix, "sys/devices/pci0000:00/0000:00:1c.4/0000:05:00.0/0000:06:01.0/0000:09:00.0"
        )
        new_09 = os.path.join(
            fix, "sys/devices/pci0000:00/0000:00:1c.4/0000:05:00.0/0000:06:04.0/0000:09:00.0"
        )
        shutil.move(old_09, new_09)
        for root, _, _ in os.walk(new_09):
            base = os.path.basename(root)
            if mod.BDF_RE.match(base):
                rel = os.path.relpath(root, os.path.join(fix, "sys/bus/pci/devices"))
                os.unlink(os.path.join(fix, "sys/bus/pci/devices", base))
                os.symlink(rel, os.path.join(fix, "sys/bus/pci/devices", base))
                drv_l = os.path.join(root, "driver")
                if os.path.islink(drv_l):
                    drv_name = "nvidia" if base in ("0000:0d:00.0", "0000:14:00.0") else "pcieport"
                    os.unlink(drv_l)
                    os.symlink(
                        os.path.relpath(os.path.join(fix, "sys/bus/pci/drivers", drv_name), root),
                        drv_l,
                    )
        res_0604 = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:06:04.0/resource")))
        lines = res_0604.read_text(encoding="utf-8").splitlines()
        lines[14] = "0x0000000092a00000 0x0000000099ffffff 0x0000000000000200"
        lines[15] = "0x0000004000000000 0x0000005fffffffff 0x0000000000102201"
        res_0604.write_text("\n".join(lines) + "\n", encoding="utf-8")

        res = self.run_guard(fix, ["--format", "csv"])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("only supports host port 0000:06:01.0", res.stderr)

        res_0500 = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:05:00.0/resource")))
        l05 = res_0500.read_text(encoding="utf-8").splitlines()
        l05[15] = "0x0000004000000000 0x00000073ffffffff 0x0000000000102201"
        res_0500.write_text("\n".join(l05) + "\n", encoding="utf-8")
        res_001c = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:00:1c.4/resource")))
        l00 = res_001c.read_text(encoding="utf-8").splitlines()
        l00[15] = "0x0000004000000000 0x00000073ffffffff 0x0000000000102201"
        res_001c.write_text("\n".join(l00) + "\n", encoding="utf-8")

        res_0601 = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:06:01.0/resource")))
        l01 = res_0601.read_text(encoding="utf-8").splitlines()
        l01[14] = "0x0000000096000000 0x0000000099ffffff 0x0000000000000200"
        l01[15] = "0x0000005800000000 0x0000006fffffffff 0x0000000000102201"
        res_0601.write_text("\n".join(l01) + "\n", encoding="utf-8")

        lines[14] = "0x0000000093000000 0x0000000095ffffff 0x0000000000000200"
        lines[15] = "0x0000004000000000 0x00000057ffffffff 0x0000000000102201"
        res_0604.write_text("\n".join(lines) + "\n", encoding="utf-8")

        status_dir = Path(fix, "sys/kernel/v100_tb")
        status_dir.mkdir(parents=True, exist_ok=True)
        (status_dir / "status").write_text(
            "mode=either\nstate=active\ndist_policy=demand\n"
            "active_ports=0000:06:01.0,0000:06:04.0\n",
            encoding="utf-8",
        )
        Path(fix, "uname_r.txt").write_text("6.8.12-v100either1\n", encoding="utf-8")

        res_either = self.run_guard(fix, ["--format", "csv"])
        self.assertEqual(res_either.returncode, 0, res_either.stderr)

    def test_08_rejects_overlapping_sibling_bars_and_residual_disabled_windows(self):
        fix = self.clone_fixture()
        res_14 = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:14:00.0/resource")))
        lines14 = res_14.read_text(encoding="utf-8").splitlines()
        lines14[0] = "0x0000000093000000 0x0000000093ffffff 0x0000000000040200"
        res_14.write_text("\n".join(lines14) + "\n", encoding="utf-8")
        res_0c13 = Path(os.path.realpath(os.path.join(fix, "sys/bus/pci/devices/0000:0c:13.0/resource")))
        lines0c13 = res_0c13.read_text(encoding="utf-8").splitlines()
        lines0c13[14] = "0x0000000093000000 0x0000000094ffffff 0x0000000000000200"
        res_0c13.write_text("\n".join(lines0c13) + "\n", encoding="utf-8")

        res = self.run_guard(fix, ["--format", "csv"])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Resource overlap detected", res.stderr)

        fix2 = self.clone_fixture()
        res_0604 = Path(os.path.realpath(os.path.join(fix2, "sys/bus/pci/devices/0000:06:04.0/resource")))
        lines0604 = res_0604.read_text(encoding="utf-8").splitlines()
        lines0604[15] = "0x00000000d7300000 0x00000000de2fffff 0x0000000000000000"
        res_0604.write_text("\n".join(lines0604) + "\n", encoding="utf-8")
        res2 = self.run_guard(fix2, ["--format", "csv"])
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("residual disabled values", res2.stderr)

    def test_09_rejects_unknown_kernel_and_supports_diagnostic_only_mode(self):
        fix = self.clone_fixture()
        Path(fix, "uname_r.txt").write_text("6.8.0-149-generic\n", encoding="utf-8")
        res = self.run_guard(fix, ["--format", "csv"])
        self.assertEqual(res.returncode, 1)
        self.assertIn("Unsupported kernel", res.stderr)
        self.assertEqual(res.stdout, "")

        res_diag = self.run_guard(fix, ["--diagnostic-only"])
        self.assertEqual(res_diag.returncode, 2)
        self.assertIn('"preflight_passed": false', res_diag.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)

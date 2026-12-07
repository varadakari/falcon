"""
Automated unit & integration tests for the Multi-Drive Parallel Harness (`run_harness.py` / `MultiDriveHarness`).
Verifies JSON and YAML spec loading, parallel execution across multiple simulated NVMe namespaces,
per-device overrides, and safety filtering of excluded/OS drives (e.g. /dev/nvme2n1 Dell BOSS-N1).
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT_DIR / "python"))

from nvme_stress_suite.harness import MultiDriveHarness, load_spec_file  # noqa: E402


class TestMultiDriveHarness(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp_dir = tempfile.TemporaryDirectory(prefix="falcon_harness_test_")
        self.base = Path(self.tmp_dir.name)
        self.devs = [str(self.base / f"sim_nvme{i}n1.img") for i in [0, 1, 3, 4]]

    def tearDown(self) -> None:
        self.tmp_dir.cleanup()

    def test_parallel_yaml_spec_and_safety_exclusion(self) -> None:
        """Runs Falcon in parallel across 4 simulated drives from YAML while excluding /dev/nvme2n1."""
        yaml_path = self.base / "spec.yaml"
        yaml_content = f"""
name: "unit_test_parallel_falcon_yaml"
tool: "falcon"
parallel: true
sync_resets: true
safety:
  exclude_devices:
    - "/dev/nvme2n1"
devices:
  - "{self.devs[0]}"
  - "/dev/nvme2n1"
  - "{self.devs[1]}"
  - "{self.devs[2]}"
  - "{self.devs[3]}"
parameters:
  duration_sec: 2
  sim_size_mb: 32
  preset: "diagram"
  verify_reads: true
  nvme_resets: 2
device_overrides:
  "{self.devs[0]}":
    qd_max: 32
"""
        yaml_path.write_text(yaml_content, encoding="utf-8")

        spec = load_spec_file(yaml_path)
        harness = MultiDriveHarness(spec, cli_log_dir=self.base / "logs")
        report = harness.execute()

        self.assertTrue(report["passed"], f"Harness failed: {report}")
        self.assertEqual(report["devices_tested"], 4)
        self.assertEqual(len(report["devices_skipped"]), 1)
        self.assertEqual(report["devices_skipped"][0]["device"], "/dev/nvme2n1")
        self.assertGreater(report["aggregate"]["total_iops"], 0.0)
        self.assertEqual(report["aggregate"]["total_miscompares"], 0)
        self.assertEqual(report["aggregate"]["total_io_errors"], 0)
        # Synchronized coordinator fires 2 waves across all 4 drives simultaneously = 8 total resets
        self.assertEqual(len(report["synchronized_reset_waves"]), 2)
        for wave in report["synchronized_reset_waves"]:
            self.assertEqual(len(wave["devices_signaled"]), 4)
        self.assertEqual(report["aggregate"]["total_resets_triggered"], 8)

    def test_cli_json_spec_and_device_override(self) -> None:
        """Invokes ./run_harness.py with a JSON spec and CLI --devices / --duration overrides."""
        json_path = self.base / "spec.json"
        out_json = self.base / "report.json"
        spec_obj = {
            "name": "cli_json_test",
            "tool": "falcon",
            "parallel": True,
            "devices": ["/dev/nvme2n1"],  # Will be overridden by CLI --devices
            "parameters": {
                "duration_sec": 10,
                "sim_size_mb": 32,
                "preset": "diagram",
            },
        }
        json_path.write_text(json.dumps(spec_obj, indent=2), encoding="utf-8")

        cmd = [
            sys.executable,
            str(ROOT_DIR / "run_harness.py"),
            "--config", str(json_path),
            "--devices", self.devs[0], self.devs[1],
            "--duration", "2",
            "--nvme-resets", "2",
            "--log-dir", str(self.base / "logs"),
            "--output", str(out_json),
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, f"CLI failed:\nSTDOUT:{proc.stdout}\nSTDERR:{proc.stderr}")
        self.assertTrue(out_json.exists())

        rep = json.loads(out_json.read_text(encoding="utf-8"))
        self.assertTrue(rep["passed"])
        self.assertEqual(rep["devices_tested"], 2)
        self.assertEqual(rep["aggregate"]["total_miscompares"], 0)
        self.assertEqual(rep["aggregate"]["total_resets_triggered"], 4)

    def test_merlin_customer_repro_profile_sync_resets(self) -> None:
        """Runs the exact Merlin XR7620 customer failure reproduction spec across 4 simulated drives."""
        merlin_spec = load_spec_file(ROOT_DIR / "configs" / "falcon_merlin_xr7620.yaml")
        merlin_spec["parameters"]["sim_size_mb"] = 16
        merlin_spec["parameters"]["num_threads"] = 8

        log_dir = self.base / "logs"
        harness = MultiDriveHarness(
            spec=merlin_spec,
            cli_devices=self.devs,
            cli_duration=2,
            cli_reset_interval_sec=1,
            cli_log_dir=log_dir,
        )
        report = harness.execute()
        self.assertTrue(report["passed"], f"Merlin customer repro failed: {report}")
        self.assertTrue(report["sync_resets"])
        self.assertGreaterEqual(len(report["synchronized_reset_waves"]), 1)
        self.assertEqual(len(report["synchronized_reset_waves"][0]["devices_signaled"]), 4)
        self.assertGreaterEqual(report["aggregate"]["total_resets_triggered"], 4)
        for dev_res in report["device_results"]:
            self.assertGreater(dev_res["cdb_cmds_issued"], 0)
            self.assertTrue(dev_res.get("serial_number"))
            self.assertTrue(dev_res.get("firmware_revision"))

        # Verify detailed log file in logs/ contains serial numbers, Identify data, and CDB commands
        log_path = Path(report["log_file"])
        self.assertTrue(log_path.exists())
        log_text = log_path.read_text(encoding="utf-8")
        self.assertIn("report_characteristics", log_text)
        self.assertIn("controller_identify_data", log_text)
        self.assertIn("serial_number", log_text)
        self.assertIn("[NVME-ID]", log_text)
        self.assertIn("[CDB-CMD]", log_text)
        self.assertIn("[CDB-RESET]", log_text)


if __name__ == "__main__":
    unittest.main(verbosity=2)

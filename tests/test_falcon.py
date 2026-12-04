"""
Integration & Verification Tests for the Falcon NVMe I/O Workload Suite.
Validates:
1. Diagram Preset (16 streams, Blue/Red/Green archetypes, Sync/Async mix, pauses & skips)
2. Head-on Segment Collisions & Read Overlay Verification
3. Bus Reset Injection during active I/O
4. Direct ctypes Shared Library execution
5. Negative Test: Deliberate bit-flip corruption detection
"""

import os
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "python"))

from nvme_stress_suite.falcon import FalconConfig, FalconRunner, FalconCampaign


class TestFalconSuite(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp_dir = tempfile.TemporaryDirectory(prefix="falcon_test_")
        self.sim_file = os.path.join(self.tmp_dir.name, "nvme_sim.bin")
        self.runner = FalconRunner()

    def tearDown(self) -> None:
        self.tmp_dir.cleanup()

    def test_01_diagram_preset_cli(self) -> None:
        """Verifies the 16-stream specification diagram preset executes and passes verification."""
        cfg = FalconConfig(
            device_path=self.sim_file,
            sim_size_mb=32,
            duration_sec=2,
            num_segments=16,
            preset="diagram",
            bus_resets=2,
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=False)
        self.assertTrue(res.passed, f"Falcon diagram preset failed: {res.integrity}")
        self.assertEqual(res.num_segments, 16)
        self.assertEqual(res.num_streams, 16)
        self.assertGreater(res.metrics["blue_ios"], 0)
        self.assertGreater(res.metrics["red_ios"], 0)
        self.assertGreater(res.metrics["green_ios"], 0)
        self.assertGreater(res.metrics["sync_ios"], 0)
        self.assertGreater(res.metrics["async_ios"], 0)
        self.assertGreater(res.metrics["pause_events"], 0)
        self.assertGreater(res.metrics["skip_events"], 0)
        self.assertGreater(res.integrity["blocks_verified"], 0)
        self.assertEqual(res.integrity["miscompare_errors"], 0)
        self.assertEqual(res.integrity["resets_triggered"], 2)
        self.assertGreater(res.total_collisions, 0)

    def test_02_ctypes_shared_lib_execution(self) -> None:
        """Verifies direct Python -> C shared library (libnvmestress.so) invocation."""
        cfg = FalconConfig(
            device_path=self.sim_file,
            sim_size_mb=16,
            duration_sec=1,
            preset="collision",
            num_threads=8,
            pattern=1,  # Checkerboard
            bus_resets=1,
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=True)
        self.assertTrue(res.passed)
        self.assertEqual(res.integrity["miscompare_errors"], 0)
        self.assertGreater(res.metrics["total_iops"], 0)

    def test_03_corruption_detection(self) -> None:
        """Verifies that a single injected bit-flip is caught by Read/Overlay threads."""
        cfg = FalconConfig(
            device_path=self.sim_file,
            sim_size_mb=4,
            duration_sec=2,
            num_segments=4,
            preset="overlay-heavy",
            num_threads=8,
            rw_mix_write_pct=30,
            inject_corrupt_test=True,
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=False)
        self.assertFalse(res.passed, "Expected Falcon to FAIL when a bit-flip is injected")
        self.assertGreater(res.integrity["miscompare_errors"], 0)
        self.assertIn("CRC mismatch", res.integrity["first_error_detail"])

    def test_04_campaign_runner(self) -> None:
        """Verifies multi-stage FalconCampaign orchestration."""
        campaign = FalconCampaign(self.sim_file, sim_size_mb=16)
        report = campaign.run_standard_suite(duration_per_stage_sec=1)
        self.assertTrue(report["passed"])
        self.assertEqual(report["stages_run"], 3)


if __name__ == "__main__":
    unittest.main(verbosity=2)

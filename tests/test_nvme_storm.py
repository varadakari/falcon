"""
Integration & Verification Tests for NVMe Storm v2.0.
Validates:
1. Per-thread Probabilistic Decision Tree (Hot Zone, Erase Boundary, Burst, WAW, Overlay, TRIM, Misalign)
2. 5-Stage Adaptive Latency-Hunting Mode (DELUGE -> TEMPEST -> MAELSTROM -> DERECHO -> HURRICANE + QD ramping)
3. 6-Phase Automated Endurance Suite (Pre-flight, Precon, Adaptive, Seq Walk, NVMe/PCIe Resets, Integrity Sweep)
4. Direct ctypes Shared Library invocation
5. Negative Test: Deliberate bit-flip corruption detection
"""

import os
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "python"))

from nvme_stress_suite.nvme_storm import StormConfig, StormRunner, StormCampaign


class TestNVMeStormSuite(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp_dir = tempfile.TemporaryDirectory(prefix="storm_test_")
        self.sim_file = os.path.join(self.tmp_dir.name, "storm_sim.bin")
        self.runner = StormRunner()

    def tearDown(self) -> None:
        self.tmp_dir.cleanup()

    def test_01_decision_tree_modifiers(self) -> None:
        """Verifies all probabilistic decision-tree branches and block size mixing execute cleanly."""
        cfg = StormConfig(
            device_path=self.sim_file,
            sim_size_mb=32,
            threads=4,
            qd=12,
            duration_sec=2,
            small_pct=40,
            large_pct=20,
            hot_pct=30,
            hot_mb=2,
            erase_pct=25,
            erase_mb=1,
            burst_pct=15,
            burst_len=4,
            waw_pct=25,
            overlay_pct=20,
            trim_pct=10,
            misalign_bytes=4096,
            pattern=1,  # Checker
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=False)
        self.assertTrue(res.passed, f"Decision tree run failed: {res.integrity}")
        self.assertGreater(res.metrics["hot_zone_ios"], 0)
        self.assertGreater(res.metrics["erase_straddle_ios"], 0)
        self.assertGreater(res.metrics["burst_ios"], 0)
        self.assertGreater(res.metrics["waw_ios"], 0)
        self.assertGreater(res.metrics["overlay_ios"], 0)
        self.assertGreater(res.metrics["total_trim_ios"], 0)
        self.assertGreater(res.metrics["small_bs_ios"], 0)
        self.assertGreater(res.metrics["normal_bs_ios"], 0)
        self.assertGreater(res.metrics["large_bs_ios"], 0)
        self.assertEqual(res.integrity["miscompare"], 0)

    def test_02_adaptive_5stage_escalation(self) -> None:
        """Verifies 5-stage monotonic escalation ladder reaches HURRICANE and ramps QD."""
        cfg = StormConfig(
            device_path=self.sim_file,
            sim_size_mb=16,
            threads=4,
            qd=8,
            duration_sec=2,
            adaptive=True,
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=True)
        self.assertTrue(res.passed)
        self.assertEqual(res.highest_stage_reached, "HURRICANE")
        self.assertGreater(res.peak_qd_per_thread, 8)
        self.assertEqual(res.integrity["miscompare"], 0)

    def test_03_endurance_6phase_suite(self) -> None:
        """Verifies the full 6-Phase Automated Endurance Suite executes and passes Phase 6 sweep."""
        cfg = StormConfig(
            device_path=self.sim_file,
            sim_size_mb=16,
            threads=4,
            qd=8,
            endurance=True,
            fast_sim=True,
            stress_soak_sec=1,
            walk_passes=1,
            nvme_resets=1,
            pcie_resets=1,
            sweep_passes=1,
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=False)
        self.assertTrue(res.passed, f"Endurance suite failed: {res.integrity}")
        self.assertEqual(len(res.phases), 6)
        self.assertGreater(res.preflight["fresh_seq_write_mib_s"], 0.0)
        self.assertEqual(res.integrity["nvme_resets_done"], 1)
        self.assertEqual(res.integrity["pcie_resets_done"], 1)
        self.assertGreater(res.integrity["verified"], 0)
        self.assertEqual(res.integrity["miscompare"], 0)

    def test_04_corruption_detection(self) -> None:
        """Verifies that an injected bit-flip is caught by NVMe Storm's integrity verifier."""
        cfg = StormConfig(
            device_path=self.sim_file,
            sim_size_mb=4,
            threads=2,
            qd=4,
            duration_sec=1,
            overlay_pct=50,
            inject_corrupt_test=True,
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=False)
        self.assertFalse(res.passed, "Expected NVMe Storm to FAIL on injected bit-flip")
        self.assertGreater(res.integrity["miscompare"], 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)

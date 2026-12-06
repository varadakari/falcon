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

    def test_05_cdb_passthrough_and_byte_exact_scsi16_translation(self) -> None:
        """
        Verifies:
        1. `nvme_build_scsi_cdb16` constructs the exact 16-byte CDB and 64-byte NVMe SQE
           observed in `falcon-error-xr7620.txt`:
           - READ(16):  "88 00 00 00 00 05 a3 8a 0f a7 00 00 00 79 00 00"
             -> opcode=0x02, cdw10=0xa38a0fa7, cdw11=0x00000005, cdw12=0x00000078
           - WRITE(16): "8a 00 00 00 00 03 1f 56 12 74 00 00 01 00 00 00"
             -> opcode=0x01, cdw10=0x1f561274, cdw11=0x00000003, cdw12=0x000000ff
        2. Falcon executes end-to-end in `--io-mode cdb` (`nvme_scsi_implementer`) with
           512B sector stamps and CDB command telemetry.
        """
        import ctypes

        class _CCdbCmd(ctypes.Structure):
            _fields_ = [
                ("cdb", ctypes.c_uint8 * 16),
                ("cdb_len", ctypes.c_uint8),
                ("cdb_hex", ctypes.c_char * 56),
                ("nvme_opcode", ctypes.c_uint8),
                ("is_admin", ctypes.c_bool),
                ("nsid", ctypes.c_uint32),
                ("slba", ctypes.c_uint64),
                ("nlb", ctypes.c_uint32),
                ("cdw10", ctypes.c_uint32),
                ("cdw11", ctypes.c_uint32),
                ("cdw12", ctypes.c_uint32),
                ("data_len", ctypes.c_uint32),
                ("timeout_ms", ctypes.c_uint32),
                ("status", ctypes.c_int32),
            ]

        lib = ctypes.CDLL(str(self.runner.shared_lib_path))
        lib.nvme_build_scsi_cdb16.argtypes = [
            ctypes.c_uint8,
            ctypes.c_uint64,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.POINTER(_CCdbCmd),
        ]
        lib.nvme_build_scsi_cdb16.restype = None

        # 1. Verify READ(16) from falcon-error-xr7620.txt line 134592
        rd_cmd = _CCdbCmd()
        lib.nvme_build_scsi_cdb16(
            0x88,                  # SCSI_OP_READ_16
            0x00000005A38A0FA7,    # 512B SLBA
            0x00000079,            # 121 blocks (0x79)
            1,                     # nsid = 1
            0x0000F200,            # 61,952 bytes
            ctypes.byref(rd_cmd),
        )
        self.assertEqual(
            rd_cmd.cdb_hex.decode("utf-8"),
            "88 00 00 00 00 05 a3 8a 0f a7 00 00 00 79 00 00",
        )
        self.assertEqual(rd_cmd.nvme_opcode, 0x02)
        self.assertEqual(rd_cmd.cdw10, 0xA38A0FA7)
        self.assertEqual(rd_cmd.cdw11, 0x00000005)
        self.assertEqual(rd_cmd.cdw12, 0x00000078)

        # 2. Verify WRITE(16) from falcon-error-xr7620.txt line 137950
        wr_cmd = _CCdbCmd()
        lib.nvme_build_scsi_cdb16(
            0x8A,                  # SCSI_OP_WRITE_16
            0x000000031F561274,    # 512B SLBA
            0x00000100,            # 256 blocks (0x100)
            1,                     # nsid = 1
            0x00020000,            # 131,072 bytes
            ctypes.byref(wr_cmd),
        )
        self.assertEqual(
            wr_cmd.cdb_hex.decode("utf-8"),
            "8a 00 00 00 00 03 1f 56 12 74 00 00 01 00 00 00",
        )
        self.assertEqual(wr_cmd.nvme_opcode, 0x01)
        self.assertEqual(wr_cmd.cdw10, 0x1F561274)
        self.assertEqual(wr_cmd.cdw11, 0x00000003)
        self.assertEqual(wr_cmd.cdw12, 0x000000FF)

        # 3. Verify CDB Reset / Admin commands (START STOP UNIT 0x1B, LOG SENSE 0x4D, SYNCHRONIZE CACHE 0x91)
        lib.nvme_build_scsi_reset_cdb.argtypes = [
            ctypes.c_uint8,
            ctypes.c_uint32,
            ctypes.POINTER(_CCdbCmd),
        ]
        lib.nvme_build_scsi_reset_cdb.restype = None

        ssu_cmd = _CCdbCmd()
        lib.nvme_build_scsi_reset_cdb(0x1B, 1, ctypes.byref(ssu_cmd))
        self.assertEqual(ssu_cmd.cdb_hex.decode("utf-8"), "1b 00 00 00 01 00")
        self.assertTrue(ssu_cmd.is_admin)
        self.assertEqual(ssu_cmd.nvme_opcode, 0x06)  # Identify Controller
        self.assertEqual(ssu_cmd.cdw10, 0x00000001)
        self.assertEqual(ssu_cmd.timeout_ms, 30000)

        log_cmd = _CCdbCmd()
        lib.nvme_build_scsi_reset_cdb(0x4D, 1, ctypes.byref(log_cmd))
        self.assertEqual(
            log_cmd.cdb_hex.decode("utf-8"),
            "4d 00 4d 00 00 00 00 00 20 00",
        )
        self.assertTrue(log_cmd.is_admin)
        self.assertEqual(log_cmd.nvme_opcode, 0x02)  # Get Log Page
        self.assertEqual(log_cmd.nsid, 0xFFFFFFFF)
        self.assertEqual(log_cmd.cdw10, 0x007F0002)

        # 4. Run Falcon in CDB mode (`io_mode="cdb"`) with bus_resets=1 and verify CDB reset timing statistics
        cfg = FalconConfig(
            device_path=self.sim_file,
            sim_size_mb=16,
            duration_sec=1,
            preset="diagram",
            io_mode="cdb",
            bus_resets=1,
            quiet=True,
        )
        res = self.runner.run(cfg, use_ctypes=False)
        self.assertTrue(res.passed)
        self.assertGreater(res.metrics["cdb_cmds_issued"], 0)
        self.assertEqual(res.integrity["miscompare_errors"], 0)
        self.assertEqual(res.integrity["resets_triggered"], 1)
        self.assertEqual(res.integrity["cdb_resets_triggered"], 1)
        timing = res.integrity["nvme_reset_timing_statistics"]
        self.assertEqual(timing["reset_cdb"], "1b 00 00 00 01 00")
        self.assertGreaterEqual(timing["sync_admin_cmds_sent"], 5)
        self.assertGreater(timing["device_lost_duration_us"], 0)
        self.assertGreater(timing["drive_ready_duration_us"], 0)
        self.assertGreater(timing["queue_ready_duration_us"], 0)



if __name__ == "__main__":
    unittest.main(verbosity=2)

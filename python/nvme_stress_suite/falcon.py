"""
Falcon I/O Workload Suite — Python Automation & C/C++ Binding Module
"""

from __future__ import annotations

import ctypes
import json
import os
import subprocess
import tempfile
from dataclasses import dataclass, field, asdict
from pathlib import Path
from typing import Any, Dict, List, Optional


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_FALCON_BIN = REPO_ROOT / "bin" / "falcon"
DEFAULT_SHARED_LIB = REPO_ROOT / "lib" / "libnvmestress.so"


@dataclass
class FalconConfig:
    """Configuration for a Falcon workload run."""

    device_path: str
    duration_sec: int = 10
    num_segments: int = 16
    preset: str = "diagram"  # 'diagram', 'collision', 'overlay-heavy', 'custom'
    num_threads: int = 16
    blue_pct: int = 45
    red_pct: int = 35
    green_pct: int = 20
    async_pct: int = 60
    qd_min: int = 4
    qd_max: int = 32
    xfer_fixed: int = 65536
    xfer_min: int = 4096
    xfer_max: int = 262144
    dashed_pct: int = 50
    pause_min_us: int = 50
    pause_max_us: int = 1500
    skip_min_lba: int = 1
    skip_max_lba: int = 64
    rw_mix_write_pct: int = 70
    pattern: int = 0  # 0=Random, 1=Checker, 2=Worst-NAND, 3=Compress
    verify: bool = True
    bus_resets: int = 0
    reset_type: str = "nvme"  # 'nvme' or 'pcie'
    io_mode: str = "block"    # 'block' or 'cdb' (nvme_scsi_implementer passthrough)
    sim_size_mb: int = 64
    inject_corrupt_test: bool = False
    quiet: bool = False

    def to_cli_args(self, json_out_path: str) -> List[str]:
        args = [
            "--device", str(self.device_path),
            "--duration", str(self.duration_sec),
            "--segments", str(self.num_segments),
            "--preset", str(self.preset),
            "--threads", str(self.num_threads),
            "--blue-pct", str(self.blue_pct),
            "--red-pct", str(self.red_pct),
            "--green-pct", str(self.green_pct),
            "--async-pct", str(self.async_pct),
            "--qd-range", f"{self.qd_min}:{self.qd_max}",
            "--xfer-fixed", str(self.xfer_fixed),
            "--xfer-range", f"{self.xfer_min}:{self.xfer_max}",
            "--dashed-pct", str(self.dashed_pct),
            "--pause-range", f"{self.pause_min_us}:{self.pause_max_us}",
            "--skip-range", f"{self.skip_min_lba}:{self.skip_max_lba}",
            "--rw-mix", str(self.rw_mix_write_pct),
            "--pattern", str(self.pattern),
            "--bus-resets", str(self.bus_resets),
            "--reset-type", str(self.reset_type),
            "--io-mode", str(self.io_mode),
            "--sim-size", str(self.sim_size_mb),
            "--json-out", str(json_out_path),
        ]
        if self.verify:
            args.append("--verify")
        else:
            args.append("--no-verify")
        if self.inject_corrupt_test:
            args.append("--inject-corrupt-test")
        if self.quiet:
            args.append("--quiet")
        return args


@dataclass
class FalconResult:
    """Structured telemetry and Pass/Fail verdict from a Falcon run."""

    passed: bool
    device: str
    preset: str
    num_segments: int
    num_streams: int
    elapsed_sec: float
    metrics: Dict[str, Any]
    latency_us: Dict[str, Dict[str, float]]
    integrity: Dict[str, Any]
    segments: List[Dict[str, int]]
    streams: List[Dict[str, Any]]
    raw_stdout: str = ""
    return_code: int = 0

    @classmethod
    def from_json_dict(cls, data: Dict[str, Any], stdout: str = "", rc: int = 0) -> "FalconResult":
        return cls(
            passed=bool(data.get("passed", False)),
            device=str(data.get("device", "")),
            preset=str(data.get("preset", "")),
            num_segments=int(data.get("num_segments", 16)),
            num_streams=int(data.get("num_streams", 0)),
            elapsed_sec=float(data.get("elapsed_sec", 0.0)),
            metrics=dict(data.get("metrics", {})),
            latency_us=dict(data.get("latency_us", {})),
            integrity=dict(data.get("integrity", {})),
            segments=list(data.get("segments", [])),
            streams=list(data.get("streams", [])),
            raw_stdout=stdout,
            return_code=rc,
        )

    @property
    def total_collisions(self) -> int:
        return sum(int(s.get("collisions", 0)) for s in self.segments)

    def summary_line(self) -> str:
        verdict = "PASS" if self.passed else "FAIL"
        iops = self.metrics.get("total_iops", 0.0)
        bw = self.metrics.get("total_bw_mib_s", 0.0)
        verified = self.integrity.get("blocks_verified", 0)
        miscomp = self.integrity.get("miscompare_errors", 0)
        return (
            f"[{verdict}] Falcon preset='{self.preset}' | "
            f"{iops:.1f} IOPS ({bw:.2f} MiB/s) | "
            f"Blue={self.metrics.get('blue_ios', 0)} Red={self.metrics.get('red_ios', 0)} "
            f"Green={self.metrics.get('green_ios', 0)} | "
            f"Verified={verified} Miscompares={miscomp} Collisions={self.total_collisions}"
        )


class _CFalconConfig(ctypes.Structure):
    """ctypes mirror of falcon_config_t in include/falcon_engine.h."""

    _fields_ = [
        ("device_path", ctypes.c_char * 512),
        ("sim_size_mb", ctypes.c_uint64),
        ("duration_sec", ctypes.c_uint32),
        ("num_segments", ctypes.c_int),
        ("preset", ctypes.c_char * 32),
        ("num_threads", ctypes.c_int),
        ("blue_pct", ctypes.c_int),
        ("red_pct", ctypes.c_int),
        ("green_pct", ctypes.c_int),
        ("async_pct", ctypes.c_int),
        ("qd_min", ctypes.c_int),
        ("qd_max", ctypes.c_int),
        ("xfer_fixed", ctypes.c_size_t),
        ("xfer_min", ctypes.c_size_t),
        ("xfer_max", ctypes.c_size_t),
        ("dashed_pct", ctypes.c_int),
        ("pause_min_us", ctypes.c_uint64),
        ("pause_max_us", ctypes.c_uint64),
        ("skip_min_lba", ctypes.c_uint64),
        ("skip_max_lba", ctypes.c_uint64),
        ("rw_mix_write_pct", ctypes.c_int),
        ("pattern", ctypes.c_int),
        ("verify", ctypes.c_bool),
        ("bus_resets", ctypes.c_int),
        ("reset_type", ctypes.c_int),
        ("io_mode", ctypes.c_int),
        ("inject_corrupt_test", ctypes.c_bool),
        ("json_out", ctypes.c_char * 512),
        ("quiet", ctypes.c_bool),
    ]


class FalconRunner:
    """Executes Falcon workloads via either the native CLI binary or direct ctypes shared library."""

    def __init__(
        self,
        binary_path: Optional[Path] = None,
        shared_lib_path: Optional[Path] = None,
    ) -> None:
        self.binary_path = Path(binary_path) if binary_path else DEFAULT_FALCON_BIN
        self.shared_lib_path = Path(shared_lib_path) if shared_lib_path else DEFAULT_SHARED_LIB

    def run(self, config: FalconConfig, use_ctypes: bool = False) -> FalconResult:
        with tempfile.NamedTemporaryFile(prefix="falcon_rep_", suffix=".json", delete=False) as tf:
            json_path = tf.name

        try:
            if use_ctypes and self.shared_lib_path.exists():
                return self._run_ctypes(config, json_path)
            return self._run_cli(config, json_path)
        finally:
            if os.path.exists(json_path):
                os.unlink(json_path)

    def _run_cli(self, config: FalconConfig, json_path: str) -> FalconResult:
        if not self.binary_path.exists():
            raise FileNotFoundError(f"Falcon binary not found at {self.binary_path}. Run 'make' first.")

        cmd = [str(self.binary_path)] + config.to_cli_args(json_path)
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)

        if not os.path.exists(json_path) or os.path.getsize(json_path) == 0:
            raise RuntimeError(
                f"Falcon failed to produce JSON report (rc={proc.returncode}):\n"
                f"STDOUT: {proc.stdout}\nSTDERR: {proc.stderr}"
            )

        with open(json_path, "r", encoding="utf-8") as fp:
            data = json.load(fp)

        return FalconResult.from_json_dict(data, stdout=proc.stdout, rc=proc.returncode)

    def _run_ctypes(self, config: FalconConfig, json_path: str) -> FalconResult:
        lib = ctypes.CDLL(str(self.shared_lib_path))
        lib.falcon_default_config.argtypes = [ctypes.POINTER(_CFalconConfig)]
        lib.falcon_default_config.restype = None

        c_cfg = _CFalconConfig()
        lib.falcon_default_config(ctypes.byref(c_cfg))

        c_cfg.device_path = config.device_path.encode("utf-8")
        c_cfg.sim_size_mb = config.sim_size_mb
        c_cfg.duration_sec = config.duration_sec
        c_cfg.num_segments = config.num_segments
        c_cfg.preset = config.preset.encode("utf-8")
        c_cfg.num_threads = config.num_threads
        c_cfg.blue_pct = config.blue_pct
        c_cfg.red_pct = config.red_pct
        c_cfg.green_pct = config.green_pct
        c_cfg.async_pct = config.async_pct
        c_cfg.qd_min = config.qd_min
        c_cfg.qd_max = config.qd_max
        c_cfg.xfer_fixed = config.xfer_fixed
        c_cfg.xfer_min = config.xfer_min
        c_cfg.xfer_max = config.xfer_max
        c_cfg.dashed_pct = config.dashed_pct
        c_cfg.pause_min_us = config.pause_min_us
        c_cfg.pause_max_us = config.pause_max_us
        c_cfg.skip_min_lba = config.skip_min_lba
        c_cfg.skip_max_lba = config.skip_max_lba
        c_cfg.rw_mix_write_pct = config.rw_mix_write_pct
        c_cfg.pattern = config.pattern
        c_cfg.verify = config.verify
        c_cfg.bus_resets = config.bus_resets
        if config.reset_type == "pcie":
            c_cfg.reset_type = 2
        elif config.reset_type == "cdb":
            c_cfg.reset_type = 3
        else:
            c_cfg.reset_type = 1
        c_cfg.io_mode = 1 if str(config.io_mode).lower() in ("cdb", "passthru") else 0
        c_cfg.inject_corrupt_test = config.inject_corrupt_test
        c_cfg.json_out = json_path.encode("utf-8")
        c_cfg.quiet = True

        # Allocate opaque buffer for falcon_results_t (4096 bytes is plenty)
        res_buf = (ctypes.c_uint8 * 8192)()
        lib.falcon_run.argtypes = [ctypes.POINTER(_CFalconConfig), ctypes.c_void_p]
        lib.falcon_run.restype = ctypes.c_int

        rc = lib.falcon_run(ctypes.byref(c_cfg), ctypes.byref(res_buf))
        if rc < 0:
            raise RuntimeError(f"falcon_run ctypes call failed with error {rc}")

        with open(json_path, "r", encoding="utf-8") as fp:
            data = json.load(fp)

        return FalconResult.from_json_dict(data, stdout="", rc=0 if data.get("passed") else 1)


class FalconCampaign:
    """Orchestrates multi-stage Falcon stress campaigns and aggregates reports."""

    def __init__(self, device_path: str, sim_size_mb: int = 64) -> None:
        self.device_path = device_path
        self.sim_size_mb = sim_size_mb
        self.runner = FalconRunner()
        self.results: List[FalconResult] = []

    def run_standard_suite(self, duration_per_stage_sec: int = 2) -> Dict[str, Any]:
        """Runs the 4 core Falcon workload profiles sequentially."""
        stages = [
            FalconConfig(
                device_path=self.device_path,
                sim_size_mb=self.sim_size_mb,
                duration_sec=duration_per_stage_sec,
                preset="diagram",
                pattern=0,
                bus_resets=1,
                quiet=True,
            ),
            FalconConfig(
                device_path=self.device_path,
                sim_size_mb=self.sim_size_mb,
                duration_sec=duration_per_stage_sec,
                preset="collision",
                num_threads=12,
                pattern=1,
                bus_resets=2,
                quiet=True,
            ),
            FalconConfig(
                device_path=self.device_path,
                sim_size_mb=self.sim_size_mb,
                duration_sec=duration_per_stage_sec,
                preset="overlay-heavy",
                num_threads=12,
                pattern=2,
                bus_resets=1,
                quiet=True,
            ),
        ]

        self.results.clear()
        for cfg in stages:
            res = self.runner.run(cfg)
            self.results.append(res)

        all_passed = all(r.passed for r in self.results)
        return {
            "campaign": "falcon_standard_suite",
            "passed": all_passed,
            "stages_run": len(self.results),
            "results": [asdict(r) for r in self.results],
        }

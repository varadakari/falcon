"""
NVMe Storm v2.0 — Python Automation & C/C++ Binding Module
Supports standalone NAND-aware decision-tree stress, 5-stage Adaptive Latency-Hunting,
and 6-Phase Automated Endurance Testing via CLI or direct ctypes bindings.
"""

from __future__ import annotations

import ctypes
import json
import os
import subprocess
import tempfile
from dataclasses import dataclass, asdict
from pathlib import Path
from typing import Any, Dict, List, Optional


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_STORM_BIN = REPO_ROOT / "bin" / "nvme_storm"
DEFAULT_SHARED_LIB = REPO_ROOT / "lib" / "libnvmestress.so"


@dataclass
class StormConfig:
    """Configuration for an NVMe Storm v2.0 run."""

    device_path: str
    threads: int = 4
    qd: int = 8
    duration_sec: int = 10
    normal_bs: int = 131072
    small_bs: int = 4096
    large_bs: int = 1048576
    small_pct: int = 50
    large_pct: int = 10
    hot_pct: int = 0
    hot_mb: int = 8
    erase_pct: int = 0
    erase_mb: int = 4
    burst_pct: int = 0
    burst_len: int = 8
    waw_pct: int = 0
    overlay_pct: int = 0
    seq_walk: bool = False
    trim_pct: int = 0
    misalign_bytes: int = 0
    wait_max_us: int = 0
    read_pct: int = 20
    pattern: int = 0  # 0=Random, 1=Checker, 2=Worst-NAND, 3=Compress
    verify: bool = True
    adaptive: bool = False
    endurance: bool = False
    stress_soak_sec: int = 2
    walk_passes: int = 1
    nvme_resets: int = 2
    pcie_resets: int = 2
    sweep_passes: int = 1
    lat_limit_us: int = 50000
    io_mode: str = "block"    # 'block' or 'cdb'
    no_tune: bool = True
    sim_size_mb: int = 64
    fast_sim: bool = False
    inject_corrupt_test: bool = False
    quiet: bool = False

    def to_cli_args(self, json_out_path: str) -> List[str]:
        args = [
            "-T", str(self.threads),
            "-q", str(self.qd),
            "-d", str(self.duration_sec),
            "-s", str(self.normal_bs),
            "-S", str(self.small_bs),
            "-r", str(self.small_pct),
            "-L", str(self.large_pct),
            "-H", str(self.hot_pct),
            "-z", str(self.hot_mb),
            "-E", str(self.erase_pct),
            "-e", str(self.erase_mb),
            "-B", str(self.burst_pct),
            "-b", str(self.burst_len),
            "-W", str(self.waw_pct),
            "-O", str(self.overlay_pct),
            "-D", str(self.trim_pct),
            "-m", str(self.misalign_bytes),
            "-w", str(self.wait_max_us),
            "-X", str(self.pattern),
            "--stress-soak", str(self.stress_soak_sec),
            "--walk-passes", str(self.walk_passes),
            "--nvme-resets", str(self.nvme_resets),
            "--pcie-resets", str(self.pcie_resets),
            "--sweep-passes", str(self.sweep_passes),
            "--lat-limit-us", str(self.lat_limit_us),
            "--io-mode", str(self.io_mode),
            "--sim-size", str(self.sim_size_mb),
            "--json-out", str(json_out_path),
        ]
        if self.seq_walk:
            args.append("-F")
        if self.verify:
            args.append("-V")
        else:
            args.append("--no-verify")
        if self.adaptive:
            args.append("-A")
        if self.endurance:
            args.append("--endurance")
        if self.no_tune:
            args.append("--no-tune")
        if self.fast_sim:
            args.append("--fast-sim")
        if self.inject_corrupt_test:
            args.append("--inject-corrupt-test")
        if self.quiet:
            args.append("--quiet")
        args.append(str(self.device_path))
        return args


@dataclass
class StormResult:
    """Structured telemetry, phase breakdown, and Pass/Fail verdict from NVMe Storm."""

    passed: bool
    device: str
    mode: str
    threads: int
    initial_qd: int
    peak_qd_per_thread: int
    highest_stage_reached: str
    elapsed_sec: float
    metrics: Dict[str, Any]
    latency_us: Dict[str, Dict[str, float]]
    anomalies: Dict[str, int]
    integrity: Dict[str, Any]
    preflight: Dict[str, float]
    phases: List[Dict[str, Any]]
    raw_stdout: str = ""
    return_code: int = 0

    @classmethod
    def from_json_dict(cls, data: Dict[str, Any], stdout: str = "", rc: int = 0) -> "StormResult":
        return cls(
            passed=bool(data.get("passed", False)),
            device=str(data.get("device", "")),
            mode=str(data.get("mode", "standalone")),
            threads=int(data.get("threads", 4)),
            initial_qd=int(data.get("initial_qd", 8)),
            peak_qd_per_thread=int(data.get("peak_qd_per_thread", 8)),
            highest_stage_reached=str(data.get("highest_stage_reached", "CUSTOM")),
            elapsed_sec=float(data.get("elapsed_sec", 0.0)),
            metrics=dict(data.get("metrics", {})),
            latency_us=dict(data.get("latency_us", {})),
            anomalies=dict(data.get("anomalies", {})),
            integrity=dict(data.get("integrity", {})),
            preflight=dict(data.get("preflight", {})),
            phases=list(data.get("phases", [])),
            raw_stdout=stdout,
            return_code=rc,
        )

    def summary_line(self) -> str:
        verdict = "PASS" if self.passed else "FAIL"
        iops = self.metrics.get("total_iops", 0.0)
        bw = self.metrics.get("total_bw_mib_s", 0.0)
        ver = self.integrity.get("verified", 0)
        misc = self.integrity.get("miscompare", 0)
        return (
            f"[{verdict}] NVMe Storm mode='{self.mode}' stage='{self.highest_stage_reached}' | "
            f"{iops:.1f} IOPS ({bw:.2f} MiB/s) | PeakQD={self.peak_qd_per_thread} | "
            f"Verified={ver} Miscompares={misc}"
        )


class _CStormConfig(ctypes.Structure):
    """ctypes mirror of storm_config_t in include/storm_engine.h."""

    _fields_ = [
        ("device_path", ctypes.c_char * 512),
        ("sim_size_mb", ctypes.c_uint64),
        ("threads", ctypes.c_int),
        ("qd", ctypes.c_int),
        ("duration_sec", ctypes.c_uint32),
        ("normal_bs", ctypes.c_size_t),
        ("small_bs", ctypes.c_size_t),
        ("large_bs", ctypes.c_size_t),
        ("small_pct", ctypes.c_int),
        ("large_pct", ctypes.c_int),
        ("hot_pct", ctypes.c_int),
        ("hot_mb", ctypes.c_uint64),
        ("erase_pct", ctypes.c_int),
        ("erase_mb", ctypes.c_uint64),
        ("burst_pct", ctypes.c_int),
        ("burst_len", ctypes.c_int),
        ("waw_pct", ctypes.c_int),
        ("overlay_pct", ctypes.c_int),
        ("seq_walk", ctypes.c_bool),
        ("trim_pct", ctypes.c_int),
        ("misalign_bytes", ctypes.c_uint64),
        ("wait_max_us", ctypes.c_uint64),
        ("read_pct", ctypes.c_int),
        ("pattern", ctypes.c_int),
        ("verify", ctypes.c_bool),
        ("adaptive", ctypes.c_bool),
        ("endurance", ctypes.c_bool),
        ("stress_soak_sec", ctypes.c_uint32),
        ("walk_passes", ctypes.c_int),
        ("nvme_resets", ctypes.c_int),
        ("pcie_resets", ctypes.c_int),
        ("sweep_passes", ctypes.c_int),
        ("lat_limit_us", ctypes.c_uint64),
        ("io_mode", ctypes.c_int),
        ("no_tune", ctypes.c_bool),
        ("fast_sim", ctypes.c_bool),
        ("inject_corrupt_test", ctypes.c_bool),
        ("json_out", ctypes.c_char * 512),
        ("quiet", ctypes.c_bool),
    ]


class StormRunner:
    """Executes NVMe Storm workloads via CLI or direct ctypes shared library."""

    def __init__(
        self,
        binary_path: Optional[Path] = None,
        shared_lib_path: Optional[Path] = None,
    ) -> None:
        self.binary_path = Path(binary_path) if binary_path else DEFAULT_STORM_BIN
        self.shared_lib_path = Path(shared_lib_path) if shared_lib_path else DEFAULT_SHARED_LIB

    def run(self, config: StormConfig, use_ctypes: bool = False) -> StormResult:
        with tempfile.NamedTemporaryFile(prefix="storm_rep_", suffix=".json", delete=False) as tf:
            json_path = tf.name

        try:
            if use_ctypes and self.shared_lib_path.exists():
                return self._run_ctypes(config, json_path)
            return self._run_cli(config, json_path)
        finally:
            if os.path.exists(json_path):
                os.unlink(json_path)

    def _run_cli(self, config: StormConfig, json_path: str) -> StormResult:
        if not self.binary_path.exists():
            raise FileNotFoundError(f"NVMe Storm binary not found at {self.binary_path}. Run 'make' first.")

        cmd = [str(self.binary_path)] + config.to_cli_args(json_path)
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)

        if not os.path.exists(json_path) or os.path.getsize(json_path) == 0:
            raise RuntimeError(
                f"NVMe Storm failed to produce JSON report (rc={proc.returncode}):\n"
                f"STDOUT: {proc.stdout}\nSTDERR: {proc.stderr}"
            )

        with open(json_path, "r", encoding="utf-8") as fp:
            data = json.load(fp)

        return StormResult.from_json_dict(data, stdout=proc.stdout, rc=proc.returncode)

    def _run_ctypes(self, config: StormConfig, json_path: str) -> StormResult:
        lib = ctypes.CDLL(str(self.shared_lib_path))
        lib.storm_default_config.argtypes = [ctypes.POINTER(_CStormConfig)]
        lib.storm_default_config.restype = None

        c_cfg = _CStormConfig()
        lib.storm_default_config(ctypes.byref(c_cfg))

        c_cfg.device_path = config.device_path.encode("utf-8")
        c_cfg.sim_size_mb = config.sim_size_mb
        c_cfg.threads = config.threads
        c_cfg.qd = config.qd
        c_cfg.duration_sec = config.duration_sec
        c_cfg.normal_bs = config.normal_bs
        c_cfg.small_bs = config.small_bs
        c_cfg.large_bs = config.large_bs
        c_cfg.small_pct = config.small_pct
        c_cfg.large_pct = config.large_pct
        c_cfg.hot_pct = config.hot_pct
        c_cfg.hot_mb = config.hot_mb
        c_cfg.erase_pct = config.erase_pct
        c_cfg.erase_mb = config.erase_mb
        c_cfg.burst_pct = config.burst_pct
        c_cfg.burst_len = config.burst_len
        c_cfg.waw_pct = config.waw_pct
        c_cfg.overlay_pct = config.overlay_pct
        c_cfg.seq_walk = config.seq_walk
        c_cfg.trim_pct = config.trim_pct
        c_cfg.misalign_bytes = config.misalign_bytes
        c_cfg.wait_max_us = config.wait_max_us
        c_cfg.read_pct = config.read_pct
        c_cfg.pattern = config.pattern
        c_cfg.verify = config.verify
        c_cfg.adaptive = config.adaptive
        c_cfg.endurance = config.endurance
        c_cfg.stress_soak_sec = config.stress_soak_sec
        c_cfg.walk_passes = config.walk_passes
        c_cfg.nvme_resets = config.nvme_resets
        c_cfg.pcie_resets = config.pcie_resets
        c_cfg.sweep_passes = config.sweep_passes
        c_cfg.lat_limit_us = config.lat_limit_us
        c_cfg.io_mode = 1 if str(config.io_mode).lower() in ("cdb", "passthru") else 0
        c_cfg.no_tune = config.no_tune
        c_cfg.fast_sim = config.fast_sim
        c_cfg.inject_corrupt_test = config.inject_corrupt_test
        c_cfg.json_out = json_path.encode("utf-8")
        c_cfg.quiet = True

        res_buf = (ctypes.c_uint8 * 16384)()
        lib.storm_run.argtypes = [ctypes.POINTER(_CStormConfig), ctypes.c_void_p]
        lib.storm_run.restype = ctypes.c_int

        rc = lib.storm_run(ctypes.byref(c_cfg), ctypes.byref(res_buf))
        if rc < 0:
            raise RuntimeError(f"storm_run ctypes call failed with error {rc}")

        with open(json_path, "r", encoding="utf-8") as fp:
            data = json.load(fp)

        return StormResult.from_json_dict(data, stdout="", rc=0 if data.get("passed") else 1)


class StormCampaign:
    """Orchestrates multi-stage NVMe Storm stress and endurance campaigns."""

    def __init__(self, device_path: str, sim_size_mb: int = 32) -> None:
        self.device_path = device_path
        self.sim_size_mb = sim_size_mb
        self.runner = StormRunner()
        self.results: List[StormResult] = []

    def run_full_qualification(self, fast_sim: bool = True) -> Dict[str, Any]:
        stages = [
            # 1. Compound Decision Tree Stress (Hot Zone + Erase Boundary + WAW + TRIM + Misalign)
            StormConfig(
                device_path=self.device_path,
                sim_size_mb=self.sim_size_mb,
                threads=4,
                qd=16,
                duration_sec=2,
                hot_pct=30,
                hot_mb=4,
                erase_pct=30,
                erase_mb=2,
                burst_pct=15,
                waw_pct=30,
                overlay_pct=20,
                trim_pct=10,
                misalign_bytes=4096,
                pattern=2,  # Worst-NAND voltage swing
                quiet=True,
            ),
            # 2. 6-Phase Automated Endurance Suite
            StormConfig(
                device_path=self.device_path,
                sim_size_mb=self.sim_size_mb,
                threads=4,
                qd=8,
                endurance=True,
                fast_sim=fast_sim,
                stress_soak_sec=1,
                walk_passes=1,
                nvme_resets=1,
                pcie_resets=1,
                sweep_passes=1,
                quiet=True,
            ),
        ]

        self.results.clear()
        for cfg in stages:
            res = self.runner.run(cfg)
            self.results.append(res)

        all_passed = all(r.passed for r in self.results)
        return {
            "campaign": "nvme_storm_full_qualification",
            "passed": all_passed,
            "stages_run": len(self.results),
            "results": [asdict(r) for r in self.results],
        }

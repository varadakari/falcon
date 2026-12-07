"""
Multi-Device Parallel Execution Harness for Falcon & NVMe Storm v2.0.
Loads test specifications from YAML or JSON files (plus CLI overrides),
performs pre-flight safety checks (blocking mounted OS/boot drives like Dell BOSS-N1),
and runs the requested stress tool in parallel across all specified NVMe devices.
"""

from __future__ import annotations

import json
import os
import signal
import stat
import subprocess
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import asdict
from datetime import datetime
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple, Union

import yaml

from .falcon import DEFAULT_FALCON_BIN, FalconConfig, FalconResult, FalconRunner
from .nvme_storm import DEFAULT_STORM_BIN, StormConfig, StormResult, StormRunner


PROTECTED_MODELS_DEFAULT = ["BOSS", "DELL BOSS", "OS", "BOOT"]


def load_spec_file(path: Union[str, Path]) -> Dict[str, Any]:
    """Loads a harness specification from either a JSON or YAML file."""
    p = Path(path)
    if not p.exists():
        raise FileNotFoundError(f"Spec file not found: {p}")

    raw = p.read_text(encoding="utf-8")
    if p.suffix.lower() in (".yaml", ".yml"):
        data = yaml.safe_load(raw)
    elif p.suffix.lower() == ".json":
        data = json.loads(raw)
    else:
        # Auto-detect JSON vs YAML
        try:
            data = json.loads(raw)
        except json.JSONDecodeError:
            data = yaml.safe_load(raw)

    if not isinstance(data, dict):
        raise ValueError(f"Spec file {p} must contain a top-level YAML/JSON mapping/object.")
    return data


def get_mounted_devices() -> List[str]:
    """Returns a list of mounted device paths from /proc/mounts."""
    mounted: List[str] = []
    try:
        with open("/proc/mounts", "r", encoding="utf-8") as fp:
            for line in fp:
                parts = line.split()
                if parts and parts[0].startswith("/dev/"):
                    mounted.append(parts[0])
    except OSError:
        pass
    return mounted


def get_nvme_model(dev_path: str) -> str:
    """Reads the NVMe model string from sysfs if available (resolving multipath block device symlinks first)."""
    base = os.path.basename(dev_path)
    candidates = [
        Path(f"/sys/class/block/{base}/device/model"),
    ]
    ctrl = ""
    if base.startswith("nvme") and "n" in base:
        ctrl = base.split("n")[0]
    elif base.startswith("ng") and "n" in base:
        ctrl = "nvme" + base[2:].split("n")[0]
    if ctrl:
        candidates.append(Path(f"/sys/class/nvme/{ctrl}/model"))
    for model_file in candidates:
        if model_file.exists():
            try:
                return model_file.read_text(encoding="utf-8").strip()
            except OSError:
                pass
    return ""


def check_device_safety(
    dev_path: str,
    exclude_devices: List[str],
    protected_models: List[str],
    allow_sim_files: bool = True,
) -> Tuple[bool, str]:
    """
    Verifies a target device is safe for destructive stress testing:
    - Not in exclude_devices list
    - Not a mounted partition or parent of a mounted partition
    - Not matching a protected boot/OS drive model (e.g., Dell BOSS-N1)
    """
    if dev_path in exclude_devices:
        return False, f"Device {dev_path} is explicitly excluded in spec"

    mounted = get_mounted_devices()
    for m in mounted:
        if m == dev_path or m.startswith(dev_path + "p") or dev_path.startswith(m):
            return False, f"Device {dev_path} (or partition {m}) is currently mounted"

    model = get_nvme_model(dev_path)
    if model:
        model_upper = model.upper()
        for prot in protected_models:
            if prot.upper() in model_upper:
                return False, f"Device {dev_path} model '{model}' matches protected pattern '{prot}'"

    if os.path.exists(dev_path):
        st = os.stat(dev_path)
        is_dev = stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode)
        if not is_dev and not allow_sim_files:
            return False, f"Device {dev_path} is not a block/char device and allow_sim_files=False"

    return True, model or "simulation/file"


class MultiDriveHarness:
    """
    Runs `falcon` or `nvme_storm` concurrently across multiple NVMe devices
    defined in a JSON/YAML specification or passed via CLI.
    """

    def __init__(
        self,
        spec: Dict[str, Any],
        cli_devices: Optional[List[str]] = None,
        cli_duration: Optional[int] = None,
        cli_tool: Optional[str] = None,
        cli_parallel: Optional[bool] = None,
        cli_nvme_resets: Optional[int] = None,
        cli_reset_interval_sec: Optional[int] = None,
        cli_io_mode: Optional[str] = None,
    ) -> None:
        self.spec = spec
        self.name = str(spec.get("name", "multi_drive_stress_run"))
        self.tool = str(cli_tool or spec.get("tool", "falcon")).lower()
        self.parallel = bool(cli_parallel if cli_parallel is not None else spec.get("parallel", True))
        self.max_workers = int(spec.get("max_workers", 32))
        self.use_ctypes = bool(spec.get("use_ctypes", False))
        self.verbose_reset_logs = bool(spec.get("verbose_reset_logs", True))

        # Merge global parameters & per-device overrides
        self.params: Dict[str, Any] = dict(spec.get("parameters", spec.get("params", {})))
        if cli_duration is not None:
            self.params["duration_sec"] = int(cli_duration)
        elif "duration" in self.params and "duration_sec" not in self.params:
            self.params["duration_sec"] = int(self.params.pop("duration"))

        if cli_nvme_resets is not None:
            self.params["nvme_resets"] = int(cli_nvme_resets)
        if cli_reset_interval_sec is not None:
            self.params["reset_interval_sec"] = int(cli_reset_interval_sec)
        if cli_io_mode is not None:
            self.params["io_mode"] = str(cli_io_mode)

        # Synchronized cross-drive reset coordination (default True when running in parallel)
        self.sync_resets: bool = bool(
            spec.get("sync_resets", self.params.get("sync_resets", True))
        )
        self.reset_events_log: List[Dict[str, Any]] = []
        self._active_procs_lock = threading.Lock()
        self._active_procs: Dict[str, subprocess.Popen] = {}
        self._stop_reset_coord = threading.Event()

        self.per_device_overrides: Dict[str, Dict[str, Any]] = dict(spec.get("device_overrides", {}))

        # Safety settings
        safety = spec.get("safety", {})
        self.exclude_devices: List[str] = list(safety.get("exclude_devices", ["/dev/nvme2n1"]))
        self.protected_models: List[str] = list(safety.get("protected_models", PROTECTED_MODELS_DEFAULT))
        self.allow_sim_files: bool = bool(safety.get("allow_sim_files", True))

        # Target device list (CLI overrides spec 'devices' list)
        raw_devs = cli_devices if cli_devices else spec.get("devices", [])
        self.devices: List[str] = []
        for item in raw_devs:
            if isinstance(item, str):
                self.devices.append(item)
            elif isinstance(item, dict) and "path" in item:
                dev_p = str(item["path"])
                self.devices.append(dev_p)
                overrides = {k: v for k, v in item.items() if k != "path"}
                if overrides:
                    self.per_device_overrides[dev_p] = overrides

        if not self.devices:
            raise ValueError("No target devices specified in spec or CLI.")

    @staticmethod
    def _normalize_common_params(raw: Dict[str, Any]) -> Dict[str, Any]:
        """Normalizes friendly YAML/JSON keys (nvme_resets, reset_interval_sec, pattern strings, etc.)."""
        d = dict(raw)
        dur = int(d.get("duration_sec", d.get("duration", 10)))

        # Compute reset count from reset_interval_sec if provided
        if "reset_interval_sec" in d and int(d["reset_interval_sec"]) > 0:
            interval = int(d.pop("reset_interval_sec"))
            computed_resets = max(1, (dur - 1) // interval) if dur > interval else 1
            d.setdefault("nvme_resets", computed_resets)

        # Normalize pattern string ('random', 'checker', 'worst_nand', 'compress', 'mixed') to int 0..3
        if isinstance(d.get("pattern"), str):
            pat_map = {
                "random": 0,
                "mixed": 0,
                "checker": 1,
                "checkerboard": 1,
                "worst": 2,
                "worst_nand": 2,
                "compress": 3,
                "compressible": 3,
            }
            d["pattern"] = pat_map.get(d["pattern"].lower(), 0)

        if "verify_reads" in d and "verify" not in d:
            d["verify"] = bool(d.pop("verify_reads"))
        if "min_xfer_kb" in d and "xfer_min" not in d:
            d["xfer_min"] = int(d.pop("min_xfer_kb")) * 1024
        if "max_xfer_kb" in d and "xfer_max" not in d:
            d["xfer_max"] = int(d.pop("max_xfer_kb")) * 1024

        return d

    def _compute_sync_reset_schedule(self) -> Tuple[int, float]:
        """
        Determines how many synchronized cross-drive resets to fire and the interval (in seconds)
        between them. When sync_resets is active in parallel mode, the harness coordinator fires
        SIGUSR1 to all drive processes at the exact same instant.
        """
        if not (self.parallel and self.sync_resets and not self.use_ctypes):
            return 0, 0.0

        dur = float(self.params.get("duration_sec", self.params.get("duration", 10)))
        interval = float(self.params.get("reset_interval_sec", 0))
        resets = int(self.params.get("nvme_resets", self.params.get("bus_resets", 0)))

        if interval > 0:
            if resets <= 0:
                resets = max(1, int((dur - 0.5) // interval)) if dur > interval else 1
            if interval >= dur and resets == 1:
                interval = dur / 2.0
            return resets, interval

        if resets > 0:
            interval = dur / float(resets + 1)
            return resets, interval

        return 0, 0.0

    def _build_falcon_config(self, dev_path: str, suppress_internal_resets: bool = False) -> FalconConfig:
        merged = dict(self.params)
        if dev_path in self.per_device_overrides:
            merged.update(self.per_device_overrides[dev_path])
        merged = self._normalize_common_params(merged)

        # Map nvme_resets / pcie_resets / enable_bus_resets -> FalconConfig(bus_resets, reset_type)
        if "nvme_resets" in merged and int(merged["nvme_resets"]) > 0:
            merged["bus_resets"] = int(merged.pop("nvme_resets"))
            merged.setdefault("reset_type", "nvme")
        elif "pcie_resets" in merged and int(merged["pcie_resets"]) > 0:
            merged["bus_resets"] = int(merged.pop("pcie_resets"))
            merged["reset_type"] = "pcie"
        elif merged.get("enable_bus_resets") is True and int(merged.get("bus_resets", 0)) == 0:
            merged["bus_resets"] = 2
            merged.setdefault("reset_type", "nvme")

        if suppress_internal_resets:
            # Synchronized coordinator will trigger resets via SIGUSR1 simultaneously across all drives
            merged["bus_resets"] = 0

        valid_keys = {f.name for f in FalconConfig.__dataclass_fields__.values()}
        filtered = {k: v for k, v in merged.items() if k in valid_keys}
        filtered["device_path"] = dev_path
        filtered.setdefault("quiet", True)
        return FalconConfig(**filtered)

    def _build_storm_config(self, dev_path: str, suppress_internal_resets: bool = False) -> StormConfig:
        merged = dict(self.params)
        if dev_path in self.per_device_overrides:
            merged.update(self.per_device_overrides[dev_path])
        merged = self._normalize_common_params(merged)

        if "bus_resets" in merged and "nvme_resets" not in merged:
            merged["nvme_resets"] = int(merged.pop("bus_resets"))
        if "num_threads" in merged and "threads" not in merged:
            merged["threads"] = int(merged.pop("num_threads"))
        if "qd_max" in merged and "qd" not in merged:
            merged["qd"] = int(merged.pop("qd_max"))

        if suppress_internal_resets:
            merged["nvme_resets"] = 0

        valid_keys = {f.name for f in StormConfig.__dataclass_fields__.values()}
        filtered = {k: v for k, v in merged.items() if k in valid_keys}
        filtered["device_path"] = dev_path
        filtered.setdefault("quiet", True)
        return StormConfig(**filtered)

    def _run_synchronized_reset_coordinator(self, total_resets: int, interval_sec: float) -> None:
        """
        Background coordinator thread that replicates the Merlin/Chameleon periodic reset thread pool:
        waits for `interval_sec`, aligns all active drive processes, and sends SIGUSR1 to every
        drive process at the exact same millisecond so all NVMe controllers reset simultaneously.
        """
        if total_resets <= 0 or interval_sec <= 0:
            return

        if self.verbose_reset_logs:
            ts = datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
            print(f"{ts} INFO  [PeriodicReset] Starting synchronized reset coordinator with interval of {interval_sec:.2f}s ({total_resets} resets planned)")

        for wave in range(1, total_resets + 1):
            if self._stop_reset_coord.wait(timeout=interval_sec):
                break

            with self._active_procs_lock:
                targets = [(dev, proc) for dev, proc in self._active_procs.items() if proc.poll() is None]

            if not targets:
                break

            wave_ts = datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
            t_start_ns = time.monotonic_ns()
            signaled_devs: List[str] = []

            if self.verbose_reset_logs:
                print(f"{wave_ts} INFO  [PeriodicReset] Starting Periodic Reset (wave {wave}/{total_resets}) across {len(targets)} drives simultaneously")

            # Fire SIGUSR1 to all drive processes in a tight loop (< 1ms skew across all 18 drives)
            for dev, proc in targets:
                try:
                    os.kill(proc.pid, signal.SIGUSR1)
                    signaled_devs.append(dev)
                    if self.verbose_reset_logs:
                        now_str = datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
                        print(f"{now_str} INFO  [PeriodicReset] Sending a reset (nvme_reset) to: {dev} (pid={proc.pid})")
                except ProcessLookupError:
                    pass

            skew_us = (time.monotonic_ns() - t_start_ns) / 1000.0
            self.reset_events_log.append({
                "wave": wave,
                "timestamp": wave_ts,
                "devices_signaled": signaled_devs,
                "dispatch_skew_us": round(skew_us, 2),
            })

    def _run_cli_managed(self, cmd: List[str], dev_path: str, json_path: str) -> Tuple[int, str, str]:
        """Launches a CLI binary via Popen, registers it for synchronized SIGUSR1 resets, and streams live reset/error stderr lines."""
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        with self._active_procs_lock:
            self._active_procs[dev_path] = proc

        stderr_lines: List[str] = []

        def _read_stderr() -> None:
            assert proc.stderr is not None
            for line in proc.stderr:
                stderr_lines.append(line)
                if self.verbose_reset_logs and (
                    "[CDB-" in line or "[FALCON-LIVE]" in line or "[ERROR]" in line or "[WARN]" in line
                ):
                    print(line.rstrip(), flush=True)

        err_thread = threading.Thread(target=_read_stderr, daemon=True)
        err_thread.start()
        try:
            stdout_data = proc.stdout.read() if proc.stdout else ""
            proc.wait()
            err_thread.join(timeout=2.0)
            return proc.returncode, stdout_data, "".join(stderr_lines)
        finally:
            if proc.stdout:
                proc.stdout.close()
            if proc.stderr:
                proc.stderr.close()
            with self._active_procs_lock:
                self._active_procs.pop(dev_path, None)

    def _run_single_device(self, dev_path: str, use_sync_coord: bool = False) -> Dict[str, Any]:
        t0 = time.monotonic()
        if self.tool == "falcon":
            cfg = self._build_falcon_config(dev_path, suppress_internal_resets=use_sync_coord)
            if use_sync_coord and not self.use_ctypes:
                with tempfile.NamedTemporaryFile(prefix="falcon_rep_", suffix=".json", delete=False) as tf:
                    json_path = tf.name
                try:
                    cmd = [str(DEFAULT_FALCON_BIN)] + cfg.to_cli_args(json_path)
                    rc, stdout, stderr = self._run_cli_managed(cmd, dev_path, json_path)
                    if not os.path.exists(json_path) or os.path.getsize(json_path) == 0:
                        raise RuntimeError(f"Falcon failed on {dev_path} (rc={rc}): {stderr}")
                    with open(json_path, "r", encoding="utf-8") as fp:
                        data = json.load(fp)
                    res: Union[FalconResult, StormResult] = FalconResult.from_json_dict(data, stdout=stdout, rc=rc)
                finally:
                    if os.path.exists(json_path):
                        os.unlink(json_path)
            else:
                runner = FalconRunner()
                res = runner.run(cfg, use_ctypes=self.use_ctypes)

            return {
                "device": dev_path,
                "model": get_nvme_model(dev_path) or "sim/file",
                "tool": "falcon",
                "passed": res.passed,
                "elapsed_sec": round(time.monotonic() - t0, 3),
                "summary": res.summary_line(),
                "iops": res.metrics.get("total_iops", 0.0),
                "bw_mib_s": res.metrics.get("total_bw_mib_s", 0.0),
                "verified_blocks": res.integrity.get("blocks_verified", 0),
                "miscompares": res.integrity.get("miscompare_errors", 0),
                "io_errors": res.integrity.get("io_errors", 0),
                "cdb_cmds_issued": res.metrics.get("cdb_cmds_issued", 0),
                "resets_triggered": res.integrity.get("resets_triggered", 0),
                "last_reset_recovery_ms": res.integrity.get("last_reset_recovery_ms", 0.0),
                "details": asdict(res),
            }
        elif self.tool in ("nvme_storm", "storm"):
            s_cfg = self._build_storm_config(dev_path, suppress_internal_resets=use_sync_coord)
            if use_sync_coord and not self.use_ctypes:
                with tempfile.NamedTemporaryFile(prefix="storm_rep_", suffix=".json", delete=False) as tf:
                    json_path = tf.name
                try:
                    cmd = [str(DEFAULT_STORM_BIN)] + s_cfg.to_cli_args(json_path)
                    rc, stdout, stderr = self._run_cli_managed(cmd, dev_path, json_path)
                    if not os.path.exists(json_path) or os.path.getsize(json_path) == 0:
                        raise RuntimeError(f"NVMe Storm failed on {dev_path} (rc={rc}): {stderr}")
                    with open(json_path, "r", encoding="utf-8") as fp:
                        data = json.load(fp)
                    s_res = StormResult.from_json_dict(data, stdout=stdout, rc=rc)
                finally:
                    if os.path.exists(json_path):
                        os.unlink(json_path)
            else:
                s_runner = StormRunner()
                s_res = s_runner.run(s_cfg, use_ctypes=self.use_ctypes)

            return {
                "device": dev_path,
                "model": get_nvme_model(dev_path) or "sim/file",
                "tool": "nvme_storm",
                "passed": s_res.passed,
                "elapsed_sec": round(time.monotonic() - t0, 3),
                "summary": s_res.summary_line(),
                "iops": s_res.metrics.get("total_iops", 0.0),
                "bw_mib_s": s_res.metrics.get("total_bw_mib_s", 0.0),
                "verified_blocks": s_res.integrity.get("verified", 0),
                "miscompares": s_res.integrity.get("miscompare", 0),
                "io_errors": s_res.anomalies.get("io_errors", 0),
                "resets_triggered": (
                    s_res.integrity.get("nvme_resets_done", 0)
                    + s_res.integrity.get("pcie_resets_done", 0)
                ),
                "last_reset_recovery_ms": s_res.integrity.get("max_reset_recovery_ms", 0.0),
                "details": asdict(s_res),
            }
        else:
            raise ValueError(f"Unsupported tool '{self.tool}'. Choose 'falcon' or 'nvme_storm'.")

    def execute(self) -> Dict[str, Any]:
        """Validates safety on all devices and runs the suite in parallel (or sequentially)."""
        safe_devices: List[str] = []
        skipped_devices: List[Dict[str, str]] = []

        for dev in self.devices:
            ok, reason = check_device_safety(
                dev,
                exclude_devices=self.exclude_devices,
                protected_models=self.protected_models,
                allow_sim_files=self.allow_sim_files,
            )
            if ok:
                safe_devices.append(dev)
            else:
                skipped_devices.append({"device": dev, "reason": reason})

        if not safe_devices:
            raise RuntimeError(f"All specified devices were rejected by safety checks: {skipped_devices}")

        start_wall = time.monotonic()
        device_results: List[Dict[str, Any]] = []
        sync_resets_cnt, sync_interval_sec = self._compute_sync_reset_schedule()
        use_sync_coord = (sync_resets_cnt > 0 and self.parallel and len(safe_devices) >= 1)

        if self.parallel and len(safe_devices) > 1:
            workers = min(len(safe_devices), self.max_workers)
            self._stop_reset_coord.clear()
            coord_thread: Optional[threading.Thread] = None
            if use_sync_coord:
                coord_thread = threading.Thread(
                    target=self._run_synchronized_reset_coordinator,
                    args=(sync_resets_cnt, sync_interval_sec),
                    daemon=True,
                )
                coord_thread.start()

            try:
                with ThreadPoolExecutor(max_workers=workers) as pool:
                    fut_map = {
                        pool.submit(self._run_single_device, dev, use_sync_coord): dev
                        for dev in safe_devices
                    }
                    for fut in as_completed(fut_map):
                        dev = fut_map[fut]
                        try:
                            device_results.append(fut.result())
                        except Exception as exc:
                            device_results.append({
                                "device": dev,
                                "tool": self.tool,
                                "passed": False,
                                "elapsed_sec": 0.0,
                                "summary": f"[FAIL] {dev}: {exc}",
                                "iops": 0.0,
                                "bw_mib_s": 0.0,
                                "verified_blocks": 0,
                                "miscompares": 0,
                                "io_errors": 1,
                                "resets_triggered": 0,
                                "error": str(exc),
                            })
            finally:
                self._stop_reset_coord.set()
                if coord_thread is not None:
                    coord_thread.join(timeout=2.0)
        else:
            for dev in safe_devices:
                device_results.append(self._run_single_device(dev, use_sync_coord=False))

        # Sort results in original device order
        order_map = {d: i for i, d in enumerate(safe_devices)}
        device_results.sort(key=lambda r: order_map.get(r["device"], 9999))

        wall_sec = round(time.monotonic() - start_wall, 3)
        all_passed = all(r["passed"] for r in device_results)
        agg_iops = round(sum(float(r.get("iops", 0.0)) for r in device_results), 2)
        agg_bw = round(sum(float(r.get("bw_mib_s", 0.0)) for r in device_results), 2)
        agg_verified = sum(int(r.get("verified_blocks", 0)) for r in device_results)
        agg_miscomp = sum(int(r.get("miscompares", 0)) for r in device_results)
        agg_io_err = sum(int(r.get("io_errors", 0)) for r in device_results)
        agg_resets = sum(int(r.get("resets_triggered", 0)) for r in device_results)

        return {
            "harness_run": self.name,
            "tool": self.tool,
            "parallel": self.parallel,
            "sync_resets": self.sync_resets,
            "synchronized_reset_waves": self.reset_events_log,
            "passed": all_passed,
            "wall_time_sec": wall_sec,
            "devices_tested": len(device_results),
            "devices_skipped": skipped_devices,
            "aggregate": {
                "total_iops": agg_iops,
                "total_bw_mib_s": agg_bw,
                "total_verified_blocks": agg_verified,
                "total_miscompares": agg_miscomp,
                "total_io_errors": agg_io_err,
                "total_resets_triggered": agg_resets,
            },
            "device_results": device_results,
        }

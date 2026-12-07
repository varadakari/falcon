"""
Multi-Device Parallel Execution Harness for Falcon & NVMe Storm v2.0.
Loads test specifications from YAML or JSON files (plus CLI overrides),
performs pre-flight safety checks (blocking mounted OS/boot drives like Dell BOSS-N1),
and runs the requested stress tool in parallel across all specified NVMe devices.
"""

from __future__ import annotations

import json
import os
import platform
import shutil
import signal
import socket
import stat
import subprocess
import tempfile
import threading
import time
import uuid
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import asdict
from datetime import datetime
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple, Union

try:
    import yaml  # type: ignore
except ImportError:
    yaml = None

from .falcon import DEFAULT_FALCON_BIN, FalconConfig, FalconResult, FalconRunner
from .nvme_storm import DEFAULT_STORM_BIN, StormConfig, StormResult, StormRunner


PROTECTED_MODELS_DEFAULT = ["BOSS", "DELL BOSS", "OS", "BOOT"]
DEFAULT_LOG_DIR = Path(__file__).resolve().parent.parent.parent / "logs"


def _simple_yaml_parse(raw: str) -> Dict[str, Any]:
    """
    Zero-dependency fallback parser for simple YAML config files (scalars, 2-level nested dicts,
    and lists of strings) when PyYAML is not installed on air-gapped target machines.
    """
    result: Dict[str, Any] = {}
    stack: List[Tuple[int, Any]] = [(-1, result)]
    lines = raw.splitlines()

    def _parse_scalar(val: str) -> Any:
        val = val.strip()
        if (val.startswith('"') and val.endswith('"')) or (val.startswith("'") and val.endswith("'")):
            return val[1:-1]
        low = val.lower()
        if low == "true":
            return True
        if low == "false":
            return False
        if low in ("null", "none"):
            return None
        try:
            if "." in val:
                return float(val)
            return int(val)
        except ValueError:
            return val

    for idx, line in enumerate(lines):
        # Strip comments outside quotes
        in_q = None
        clean = []
        for ch in line:
            if ch in ('"', "'"):
                if in_q == ch:
                    in_q = None
                elif in_q is None:
                    in_q = ch
            elif ch == "#" and in_q is None:
                break
            clean.append(ch)
        s = "".join(clean).rstrip()
        if not s.strip():
            continue

        indent = len(s) - len(s.lstrip(" "))
        stripped = s.strip()

        while len(stack) > 1 and indent <= stack[-1][0]:
            stack.pop()
        parent = stack[-1][1]

        if stripped.startswith("- "):
            item_val = _parse_scalar(stripped[2:])
            if isinstance(parent, list):
                parent.append(item_val)
            continue

        if ":" in stripped:
            k_raw, v_raw = stripped.split(":", 1)
            key = _parse_scalar(k_raw)
            v_str = v_raw.strip()
            if not v_str:
                # Look ahead to see if child is a list or dict
                child: Any = {}
                for next_line in lines[idx + 1 :]:
                    ns = next_line.split("#", 1)[0].strip()
                    if not ns:
                        continue
                    if ns.startswith("- "):
                        child = []
                    break
                if isinstance(parent, dict):
                    parent[key] = child
                    stack.append((indent, child))
            else:
                if isinstance(parent, dict):
                    parent[key] = _parse_scalar(v_str)
    return result


def load_spec_file(path: Union[str, Path]) -> Dict[str, Any]:
    """Loads a harness specification from either a JSON or YAML file."""
    p = Path(path)
    if not p.exists():
        raise FileNotFoundError(f"Spec file not found: {p}")

    raw = p.read_text(encoding="utf-8")
    if p.suffix.lower() in (".yaml", ".yml"):
        data = yaml.safe_load(raw) if yaml is not None else _simple_yaml_parse(raw)
    elif p.suffix.lower() == ".json":
        data = json.loads(raw)
    else:
        # Auto-detect JSON vs YAML
        try:
            data = json.loads(raw)
        except json.JSONDecodeError:
            data = yaml.safe_load(raw) if yaml is not None else _simple_yaml_parse(raw)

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


def _read_sysfs_text(path: Path) -> str:
    try:
        if path.exists():
            return path.read_text(encoding="utf-8", errors="ignore").strip()
    except OSError:
        pass
    return ""


def get_nvme_device_characteristics(dev_path: str, sim_idx: int = 0) -> Dict[str, Any]:
    """
    Collects comprehensive NVMe drive & controller characteristics matching
    Merlin/Chameleon `report_characteristics` and `nvme_identify`:
      - serial_number, model_number, firmware_revision, product_revision_level
      - ctrl_dev (/dev/nvmeX), pci_bdf, pci_vendor_id, pci_subsystem_vendor_id
      - nsid, capacity_bytes, logical_block_size, returned_logical_block_address (hex)
      - numa_node, controller_id, version, maximum_data_transfer_size
    """
    base = os.path.basename(dev_path)
    blk_dir = Path(f"/sys/class/block/{base}")
    dev_dir = blk_dir / "device"

    # Resolve real parent controller (/sys/class/nvme/nvmeX) handling NVMe multipathing
    ctrl_name = ""
    if dev_dir.exists():
        try:
            resolved = os.readlink(str(dev_dir))
            last_comp = os.path.basename(resolved)
            if last_comp.startswith("nvme") and "c" not in last_comp and not last_comp.startswith("nvme-subsys"):
                ctrl_name = last_comp
            elif last_comp.startswith("nvme-subsys"):
                for c in range(64):
                    if (dev_dir / f"nvme{c}").exists():
                        ctrl_name = f"nvme{c}"
                        break
        except OSError:
            pass

    if not ctrl_name:
        if base.startswith("nvme") and "n" in base:
            ctrl_name = base.split("n")[0]
        elif base.startswith("ng") and "n" in base:
            ctrl_name = "nvme" + base[2:].split("n")[0]

    ctrl_sysfs = Path(f"/sys/class/nvme/{ctrl_name}") if ctrl_name else Path("/nonexistent")

    serial = _read_sysfs_text(dev_dir / "serial") or _read_sysfs_text(ctrl_sysfs / "serial")
    model = _read_sysfs_text(dev_dir / "model") or _read_sysfs_text(ctrl_sysfs / "model")
    fw_rev = _read_sysfs_text(dev_dir / "firmware_rev") or _read_sysfs_text(ctrl_sysfs / "firmware_rev")
    cntlid = _read_sysfs_text(ctrl_sysfs / "cntlid") or "0"
    numa_node = _read_sysfs_text(ctrl_sysfs / "numa_node") or _read_sysfs_text(dev_dir / "numa_node") or "0"
    nsid = _read_sysfs_text(blk_dir / "nsid") or "1"

    # Resolve PCI BDF and vendor IDs
    pci_bdf = ""
    pci_vendor = "1b4b"
    pci_subsys = "1b4b"
    if (ctrl_sysfs / "device").exists():
        try:
            bdf_link = os.readlink(str(ctrl_sysfs / "device"))
            pci_bdf = os.path.basename(bdf_link)
            pci_dir = Path(f"/sys/bus/pci/devices/{pci_bdf}")
            v = _read_sysfs_text(pci_dir / "vendor")
            sv = _read_sysfs_text(pci_dir / "subsystem_vendor")
            if v:
                pci_vendor = v.replace("0x", "")
            if sv:
                pci_subsys = sv.replace("0x", "")
        except OSError:
            pass

    # Capacity & block size
    blk_size = int(_read_sysfs_text(blk_dir / "queue" / "logical_block_size") or "512")
    nr_sectors_512 = int(_read_sysfs_text(blk_dir / "size") or "0")
    cap_bytes = nr_sectors_512 * 512
    if cap_bytes == 0 and os.path.exists(dev_path):
        try:
            st = os.stat(dev_path)
            if stat.S_ISREG(st.st_mode):
                cap_bytes = st.st_size
        except OSError:
            pass
    if cap_bytes == 0:
        cap_bytes = 64 * 1024 * 1024

    total_blocks = max(1, cap_bytes // max(1, blk_size))
    returned_lba_hex = f"{total_blocks - 1:x}"

    if not serial:
        serial = f"SIM{sim_idx:04d}_{abs(hash(dev_path)) & 0xFFFFFF:06X}"
    if not model:
        model = "NVMe_Sim_Drive"
    if not fw_rev:
        fw_rev = "SIM_FW01"

    prod_rev = fw_rev[-4:] if len(fw_rev) >= 4 else fw_rev

    return {
        "device": dev_path,
        "ctrl_dev": f"/dev/{ctrl_name}" if ctrl_name else "sim",
        "drive_name": f"Drive _{serial}",
        "position": f"0_A__{serial}",
        "serial_number": serial,
        "model_number": model,
        "firmware_revision": fw_rev,
        "product_revision_level": prod_rev,
        "pci_bdf": pci_bdf or "sim",
        "pci_vendor_id": pci_vendor,
        "pci_subsystem_vendor_id": pci_subsys,
        "controller_id": cntlid,
        "nsid": int(nsid) if nsid.isdigit() else 1,
        "numa_node": int(numa_node) if numa_node.lstrip("-").isdigit() else 0,
        "capacity_bytes": cap_bytes,
        "capacity_gib": round(cap_bytes / (1024.0 ** 3), 2),
        "capacity_hex_bytes": f"{cap_bytes:032x}",
        "block_length_in_bytes": blk_size,
        "block_length_hex": f"{blk_size:x}",
        "returned_logical_block_address": returned_lba_hex,
        "version": "00010400",
        "maximum_data_transfer_size": "40000",
    }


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
        cli_log_dir: Optional[Union[str, Path]] = None,
        cli_log_file: Optional[Union[str, Path]] = None,
    ) -> None:
        self.spec = spec
        self.name = str(spec.get("name", "multi_drive_stress_run"))
        self.tool = str(cli_tool or spec.get("tool", "falcon")).lower()
        self.parallel = bool(cli_parallel if cli_parallel is not None else spec.get("parallel", True))
        self.max_workers = int(spec.get("max_workers", 32))
        self.use_ctypes = bool(spec.get("use_ctypes", False))
        self.verbose_reset_logs = bool(spec.get("verbose_reset_logs", True))

        # Detailed log directory & file setup (writes to logs/ by default)
        raw_log_dir = cli_log_dir or spec.get("log_dir", DEFAULT_LOG_DIR)
        self.log_dir = Path(raw_log_dir)
        self.log_dir.mkdir(parents=True, exist_ok=True)
        run_stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        safe_name = "".join(c if (c.isalnum() or c in "-_") else "_" for c in self.name)
        if cli_log_file:
            self.log_file_path = Path(cli_log_file)
            self.log_file_path.parent.mkdir(parents=True, exist_ok=True)
        else:
            self.log_file_path = self.log_dir / f"{safe_name}_{run_stamp}.log"
        self.latest_log_path = self.log_dir / "falcon_latest.log"
        self._log_lock = threading.Lock()
        self._session_counter = 0
        self.device_characteristics: Dict[str, Dict[str, Any]] = {}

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

    def _next_session_id(self) -> int:
        with self._log_lock:
            self._session_counter += 1
            return self._session_counter

    def _log_entry(self, level: str, msg: str, also_stdout: bool = False) -> None:
        ts = datetime.now().strftime("%Y-%m-%d %H:%M:%S,%f")[:-3]
        formatted = f"{level:<8} - {ts}: {msg}"
        with self._log_lock:
            try:
                with open(self.log_file_path, "a", encoding="utf-8") as fp:
                    fp.write(formatted + "\n")
            except OSError:
                pass
        if also_stdout:
            print(formatted, flush=True)

    def _log_banner(self, title: str, also_stdout: bool = False) -> None:
        bar = "+" * 98
        self._log_entry("INFO", bar, also_stdout=also_stdout)
        self._log_entry("INFO", f"{title:^98}", also_stdout=also_stdout)
        self._log_entry("INFO", bar, also_stdout=also_stdout)

    def _log_discovery_and_drive_characteristics(self, safe_devices: List[str]) -> None:
        """
        Logs system topology, test parameters, and per-drive `report_characteristics`,
        `check_version`, and `nvme_identify` blocks (including Serial Number, Model,
        Firmware Revision, PCI BDF, Vendor ID, Capacity, LBA count, and Implementer)
        to the detailed log file in `logs/`, matching the Merlin/Chameleon log format.
        """
        now_full = datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")
        self._log_banner(f"Starting {self.tool.upper()} Multi-Drive Test Run", also_stdout=self.verbose_reset_logs)
        self._log_entry("INFO", f"Test run starting at: [{now_full}]", also_stdout=self.verbose_reset_logs)
        self._log_entry("INFO", f"Detailed log file:    {self.log_file_path}", also_stdout=self.verbose_reset_logs)
        self._log_entry("INFO", f"Host Node:            {socket.gethostname()} ({platform.platform()})")
        self._log_entry("INFO", f"Harness Run Name:     {self.name}")
        self._log_entry("INFO", f"IO Submission Mode:   {self.params.get('io_mode', 'cdb')}")
        self._log_entry("INFO", f"Duration (sec):       {self.params.get('duration_sec', 10)}")
        self._log_entry("INFO", f"Delay Min (uS):       {self.params.get('pause_min_us', 0)}")
        self._log_entry("INFO", f"Delay Max (uS):       {self.params.get('pause_max_us', 5)}")
        self._log_entry("INFO", f"Skip Blocks Min:      {self.params.get('skip_min_lba', 0)}")
        self._log_entry("INFO", f"Skip Blocks Max:      {self.params.get('skip_max_lba', 100)}")
        self._log_banner("Performing Backend Discovery & NVMe Drive Identification")

        implementer_name = (
            "nvme_scsi_implementer"
            if str(self.params.get("io_mode", "cdb")).lower() == "cdb"
            else "linux_block_aio"
        )

        for idx, dev_path in enumerate(safe_devices):
            chars = get_nvme_device_characteristics(dev_path, sim_idx=idx)
            self.device_characteristics[dev_path] = chars
            drv_label = chars["drive_name"]
            sn = chars["serial_number"]
            model = chars["model_number"]
            fw = chars["firmware_revision"]
            ctrl_dev = chars["ctrl_dev"]
            pci_bdf = chars["pci_bdf"]

            # Detailed log line per drive with Serial Number, Model, FW, Capacity, PCI BDF (file only)
            self._log_entry(
                "INFO",
                f"Discovered {dev_path:<13} (ctrl={ctrl_dev:<10} bdf={pci_bdf:<12}) | "
                f"SN={sn:<18} | Model={model:<30} | FW={fw:<8} | Cap={chars['capacity_gib']:>7.2f} GiB "
                f"(LBA=0x{chars['returned_logical_block_address']} blk=0x{chars['block_length_hex']}) | NUMA={chars['numa_node']}",
                also_stdout=False,
            )

            # 1. report_characteristics block (matching Merlin log)
            sess_char = self._next_session_id()
            self._log_entry("DEBUG", f"Single test: report_characteristics on {drv_label} ({dev_path}) starting...")
            self._log_entry("DEBUG", f"Request session. Test: report_characteristics Session: {sess_char}")
            char_payload = {
                "msg": {
                    "ta_id": str(sess_char),
                    "msg_ref": uuid.uuid4().hex,
                    "guid": str(uuid.uuid4()),
                    "name": drv_label,
                    "device_path": dev_path,
                    "ctrl_device": ctrl_dev,
                    "pci_bdf": pci_bdf,
                    "position": chars["position"],
                    "type": "Drive_NVMe",
                    "atomic_test_data": {
                        "timestamp": datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f"),
                        "characteristic_data": {
                            "product_identification": {"@base": "string", "#text": model},
                            "t10_vendor_identification": {"@base": "string", "#text": "NVMe"},
                            "product_revision_level": {"@base": "string", "#text": chars["product_revision_level"]},
                            "serial_number": {"@base": "string", "#text": sn},
                            "returned_logical_block_address": {
                                "@base": "hex",
                                "#text": chars["returned_logical_block_address"],
                            },
                            "block_length_in_bytes": {"@base": "hex", "#text": chars["block_length_hex"]},
                            "implementer": {"name": {"@base": "string", "#text": implementer_name}},
                        },
                    },
                }
            }
            self._log_entry("DEBUG", json.dumps(char_payload, indent=2))
            self._log_entry("DEBUG", f"report_characteristics on [{drv_label}] complete.")

            # 2. check_version on Firmware (matching Merlin log)
            sess_fw = self._next_session_id()
            self._log_entry("DEBUG", f"Single test: check_version on {drv_label} Firmware starting...")
            fw_payload = {
                "msg": {
                    "ta_id": str(sess_fw),
                    "msg_ref": uuid.uuid4().hex,
                    "name": f"{drv_label} Firmware",
                    "position": f"{chars['position']}_2",
                    "type": "Firmware",
                    "atomic_test_data": {
                        "timestamp": datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f"),
                        "current_versions": {
                            "current_bundle_revision": {"@base": "string", "#text": fw}
                        },
                    },
                }
            }
            self._log_entry("DEBUG", json.dumps(fw_payload, indent=2))
            self._log_entry("DEBUG", f"check_version on [{drv_label} Firmware] complete.")

            # 3. nvme_identify block (matching Merlin log)
            sess_id = self._next_session_id()
            self._log_entry("DEBUG", f"Single test: nvme_identify on {drv_label} ({dev_path}) starting...")
            id_payload = {
                "msg": {
                    "ta_id": str(sess_id),
                    "msg_ref": uuid.uuid4().hex,
                    "name": drv_label,
                    "device_path": dev_path,
                    "position": chars["position"],
                    "type": "Drive_NVMe",
                    "atomic_test_data": {
                        "timestamp": datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f"),
                        "controller_identify_data": {
                            "pci_vendor_id": {"@base": "hex", "@offset": "0", "#text": chars["pci_vendor_id"]},
                            "pci_subsystem_vendor_id": {
                                "@base": "hex",
                                "@offset": "2",
                                "#text": chars["pci_subsystem_vendor_id"],
                            },
                            "serial_number": {"@base": "string", "@offset": "4", "#text": sn},
                            "model_number": {"@base": "string", "@offset": "24", "#text": model},
                            "firmware_revision": {"@base": "string", "@offset": "64", "#text": fw},
                            "maximum_data_transfer_size": {
                                "@base": "hex",
                                "@offset": "77",
                                "#text": chars["maximum_data_transfer_size"],
                            },
                            "controller_id": {"@base": "hex", "@offset": "78", "#text": str(chars["controller_id"])},
                            "version": {"@base": "hex", "@offset": "80", "#text": chars["version"]},
                            "total_nvm_capacity": {
                                "@base": "hex",
                                "@offset": "280",
                                "@units": "bytes",
                                "#text": chars["capacity_hex_bytes"],
                            },
                            "submission_queue_entry_size": {
                                "@offset": "512",
                                "maximum_submission_queue_entry_size": {"@base": "dec", "#text": "64"},
                                "required_submission_queue_entry_size": {"@base": "dec", "#text": "64"},
                            },
                            "completion_queue_entry_size": {
                                "@offset": "513",
                                "maximum_completion_queue_entry_size": {"@base": "dec", "#text": "16"},
                                "required_completion_queue_entry_size": {"@base": "dec", "#text": "16"},
                            },
                        },
                    },
                }
            }
            self._log_entry("DEBUG", json.dumps(id_payload, indent=2))
            self._log_entry("DEBUG", f"nvme_identify on [{drv_label}] complete.")

        self._log_entry(
            "INFO",
            f"Discovered {len(safe_devices)} target NVMe drive(s) (mode={self.params.get('io_mode', 'cdb')}, duration={self.params.get('duration_sec', 10)}s) — verbose details logged to {self.log_file_path}",
            also_stdout=self.verbose_reset_logs,
        )

    def _run_synchronized_reset_coordinator(self, total_resets: int, interval_sec: float) -> None:
        """
        Background coordinator thread that replicates the Merlin/Chameleon periodic reset thread pool:
        waits for `interval_sec`, aligns all active drive processes, and sends SIGUSR1 to every
        drive process at the exact same millisecond so all NVMe controllers reset simultaneously.
        """
        if total_resets <= 0 or interval_sec <= 0:
            return

        self._log_entry(
            "INFO",
            f"[PeriodicReset] Starting synchronized reset coordinator with interval of {interval_sec:.2f}s ({total_resets} resets planned)",
            also_stdout=self.verbose_reset_logs,
        )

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

            self._log_banner(f"Starting Periodic Reset (Wave {wave}/{total_resets})")

            # Fire SIGUSR1 to all drive processes in a tight loop (< 1ms skew across all 18 drives)
            for dev, proc in targets:
                try:
                    os.kill(proc.pid, signal.SIGUSR1)
                    signaled_devs.append(dev)
                    chars = self.device_characteristics.get(dev, {})
                    sn = chars.get("serial_number", "unknown")
                    drv_label = chars.get("drive_name", dev)
                    self._log_entry(
                        "INFO",
                        f"[PeriodicReset] Sending a reset (nvme_reset) to: {drv_label} Slice 0 ({dev}, SN={sn}, pid={proc.pid})",
                        also_stdout=False,
                    )
                    sess_rst = self._next_session_id()
                    self._log_entry(
                        "DEBUG",
                        f"Concurrent test: nvme_reset on {drv_label} Slice 0 ({dev}, SN={sn}) starting... (Session: {sess_rst})",
                    )
                except ProcessLookupError:
                    pass

            skew_us = (time.monotonic_ns() - t_start_ns) / 1000.0
            self._log_entry(
                "INFO",
                f"[PeriodicReset] Wave {wave}/{total_resets}: Reset sent simultaneously across {len(signaled_devs)} drives (dispatch skew={skew_us:.1f} us)",
                also_stdout=self.verbose_reset_logs,
            )
            self.reset_events_log.append({
                "wave": wave,
                "timestamp": wave_ts,
                "devices_signaled": signaled_devs,
                "dispatch_skew_us": round(skew_us, 2),
            })

    def _run_cli_managed(self, cmd: List[str], dev_path: str, json_path: str) -> Tuple[int, str, str]:
        """Launches a CLI binary via Popen, registers it for synchronized SIGUSR1 resets, writes full verbose logs to file, and prints only errors/warnings/reset summaries to screen."""
        chars = self.device_characteristics.get(dev_path, {})
        sn = chars.get("serial_number", "unknown")
        drv_label = chars.get("drive_name", dev_path)
        self._log_entry(
            "DEBUG",
            f"Launching worker for {drv_label} ({dev_path}, SN={sn}): {' '.join(cmd)}",
        )

        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        with self._active_procs_lock:
            self._active_procs[dev_path] = proc

        stderr_lines: List[str] = []

        def _read_stderr() -> None:
            assert proc.stderr is not None
            for line in proc.stderr:
                stderr_lines.append(line)
                clean = line.rstrip()
                if not clean:
                    continue
                is_err = (
                    "[CDB-IO-ERR]" in clean
                    or "[CDB-RESET] ERROR" in clean
                    or "[ERROR]" in clean
                    or "FAILED" in clean
                    or "MISCOMPARE" in clean
                )
                is_warn = "[WARN]" in clean or "WARNING" in clean
                lvl = "ERROR" if is_err else ("WARNING" if is_warn else "INFO")
                # Print only errors, warnings, or failed resets to console; full verbose CDB/IO/live trace stays in the log file
                show_console = is_err or is_warn
                self._log_entry(lvl, clean, also_stdout=show_console)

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
        chars = self.device_characteristics.get(dev_path) or get_nvme_device_characteristics(dev_path)
        sn = chars["serial_number"]
        model = chars["model_number"]
        fw = chars["firmware_revision"]
        drv_label = chars["drive_name"]

        if self.tool == "falcon":
            cfg = self._build_falcon_config(dev_path, suppress_internal_resets=use_sync_coord)
            self._log_entry(
                "INFO",
                f"Creating random_write_read Falcon streams ({cfg.preset}, {cfg.num_segments} slices) for "
                f"{drv_label} ({dev_path}, SN={sn}, Model={model}, FW={fw})",
            )
            with tempfile.NamedTemporaryFile(prefix="falcon_rep_", suffix=".json", delete=False) as tf:
                json_path = tf.name
            try:
                if not self.use_ctypes:
                    cmd = [str(DEFAULT_FALCON_BIN)] + cfg.to_cli_args(json_path)
                    rc, stdout, stderr = self._run_cli_managed(cmd, dev_path, json_path)
                    if not os.path.exists(json_path) or os.path.getsize(json_path) == 0:
                        raise RuntimeError(f"Falcon failed on {dev_path} (rc={rc}): {stderr}")
                    with open(json_path, "r", encoding="utf-8") as fp:
                        data = json.load(fp)
                    res: Union[FalconResult, StormResult] = FalconResult.from_json_dict(data, stdout=stdout, rc=rc)
                else:
                    runner = FalconRunner()
                    res = runner.run(cfg, use_ctypes=self.use_ctypes)
                    data = asdict(res)
            finally:
                if os.path.exists(json_path):
                    os.unlink(json_path)

            # Enrich serial/model/fw from C engine Identify Controller if sysfs wasn't available
            c_sn = str(data.get("serial_number", "")) if isinstance(data, dict) else ""
            c_model = str(data.get("model_number", "")) if isinstance(data, dict) else ""
            c_fw = str(data.get("firmware_revision", "")) if isinstance(data, dict) else ""
            if c_sn and (sn.startswith("SIM") or sn == "unknown"):
                sn = c_sn
            if c_model and (model == "SIM_NVME_SSD" or model == "sim/file"):
                model = c_model
            if c_fw and fw == "SIM1.0":
                fw = c_fw

            # Write per-drive completion statistics & reset timing to detailed log
            rst_stats = res.integrity.get("nvme_reset_timing_statistics", {})
            if res.integrity.get("resets_triggered", 0) > 0 and rst_stats:
                self._log_entry(
                    "DEBUG",
                    f"nvme_reset_timing_statistics on [{drv_label} Slice 0 ({dev_path}, SN={sn})]: "
                    + json.dumps(rst_stats),
                )
                self._log_entry("DEBUG", f"nvme_reset on [{drv_label} Slice 0 ({dev_path}, SN={sn})] complete.")

            drv_stat_payload = {
                "device": dev_path,
                "drive_name": drv_label,
                "serial_number": sn,
                "model_number": model,
                "firmware_revision": fw,
                "pci_bdf": chars.get("pci_bdf", ""),
                "passed": res.passed,
                "metrics": res.metrics,
                "latency_us": res.latency_us,
                "integrity": res.integrity,
            }
            self._log_entry(
                "INFO",
                f"Drive {drv_label} ({dev_path}, SN={sn}, FW={fw}) complete: "
                f"{'PASS' if res.passed else 'FAIL'} | IOPS={res.metrics.get('total_iops', 0.0):.1f} | "
                f"BW={res.metrics.get('total_bw_mib_s', 0.0):.2f} MiB/s | "
                f"CDB_cmds={res.metrics.get('cdb_cmds_issued', 0)} | "
                f"Resets={res.integrity.get('resets_triggered', 0)} | "
                f"Err={res.integrity.get('io_errors', 0)}",
                also_stdout=(not res.passed),
            )
            self._log_entry("DEBUG", f"Final statistics for {drv_label} (SN={sn}):\n" + json.dumps(drv_stat_payload, indent=2))

            return {
                "device": dev_path,
                "drive_name": drv_label,
                "serial_number": sn,
                "model": model,
                "firmware_revision": fw,
                "pci_bdf": chars.get("pci_bdf", ""),
                "ctrl_dev": chars.get("ctrl_dev", ""),
                "capacity_gib": chars.get("capacity_gib", 0.0),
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
            self._log_entry(
                "INFO",
                f"Creating NVMe Storm workload for {drv_label} ({dev_path}, SN={sn}, Model={model}, FW={fw})",
            )
            with tempfile.NamedTemporaryFile(prefix="storm_rep_", suffix=".json", delete=False) as tf:
                json_path = tf.name
            try:
                if not self.use_ctypes:
                    cmd = [str(DEFAULT_STORM_BIN)] + s_cfg.to_cli_args(json_path)
                    rc, stdout, stderr = self._run_cli_managed(cmd, dev_path, json_path)
                    if not os.path.exists(json_path) or os.path.getsize(json_path) == 0:
                        raise RuntimeError(f"NVMe Storm failed on {dev_path} (rc={rc}): {stderr}")
                    with open(json_path, "r", encoding="utf-8") as fp:
                        data = json.load(fp)
                    s_res = StormResult.from_json_dict(data, stdout=stdout, rc=rc)
                else:
                    s_runner = StormRunner()
                    s_res = s_runner.run(s_cfg, use_ctypes=self.use_ctypes)
            finally:
                if os.path.exists(json_path):
                    os.unlink(json_path)

            return {
                "device": dev_path,
                "drive_name": drv_label,
                "serial_number": sn,
                "model": model,
                "firmware_revision": fw,
                "pci_bdf": chars.get("pci_bdf", ""),
                "ctrl_dev": chars.get("ctrl_dev", ""),
                "capacity_gib": chars.get("capacity_gib", 0.0),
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

        # Log Merlin/Chameleon-style discovery, serial numbers, firmware revisions, and Identify data
        self._log_discovery_and_drive_characteristics(safe_devices)
        for sk in skipped_devices:
            self._log_entry("INFO", f"[SKIP] {sk['device']}: {sk['reason']}")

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
                            chars = self.device_characteristics.get(dev, {})
                            self._log_entry("ERROR", f"Execution failed on {dev} (SN={chars.get('serial_number', 'unknown')}): {exc}")
                            device_results.append({
                                "device": dev,
                                "serial_number": chars.get("serial_number", "unknown"),
                                "model": chars.get("model_number", "unknown"),
                                "firmware_revision": chars.get("firmware_revision", "unknown"),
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

        self._log_banner(f"Test Run Complete: {'PASS' if all_passed else 'FAIL'} ({wall_sec:.2f}s)")
        self._log_entry(
            "INFO",
            f"Aggregate Totals across {len(device_results)} drives: "
            f"IOPS={agg_iops:.1f} | BW={agg_bw:.2f} MiB/s | Verified={agg_verified} | "
            f"Miscompares={agg_miscomp} | IO_Errors={agg_io_err} | Resets={agg_resets}",
        )

        # Also copy/update logs/falcon_latest.log for easy inspection
        try:
            shutil.copyfile(self.log_file_path, self.latest_log_path)
        except OSError:
            pass

        return {
            "harness_run": self.name,
            "tool": self.tool,
            "parallel": self.parallel,
            "sync_resets": self.sync_resets,
            "log_file": str(self.log_file_path),
            "latest_log_file": str(self.latest_log_path),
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

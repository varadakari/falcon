#!/usr/bin/env python3
"""
Unified Automation CLI for Falcon and NVMe Storm v2.0 Stress Suites.
Can run individual suites or a combined qualification campaign and export JSON reports.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from .falcon import FalconCampaign, FalconConfig, FalconRunner
from .nvme_storm import StormCampaign, StormConfig, StormRunner


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Automated NVMe Stress & Qualification Runner (Falcon + NVMe Storm v2.0)"
    )
    parser.add_argument(
        "target",
        help="Target NVMe block device (/dev/nvmeXnY) or simulation file path",
    )
    parser.add_argument(
        "--suite",
        choices=["all", "falcon", "storm", "endurance"],
        default="all",
        help="Which test suite or campaign to execute (default: all)",
    )
    parser.add_argument(
        "--duration",
        type=int,
        default=2,
        help="Stage duration in seconds (default: 2)",
    )
    parser.add_argument(
        "--sim-size",
        type=int,
        default=32,
        help="Simulation file size in MiB when target is not a block device (default: 32)",
    )
    parser.add_argument(
        "--ctypes",
        action="store_true",
        help="Invoke C engines directly via ctypes (libnvmestress.so) instead of CLI subprocess",
    )
    parser.add_argument(
        "--json-out",
        type=str,
        default="",
        help="Optional path to write combined JSON campaign report",
    )

    args = parser.parse_args()
    combined_report = {"target": args.target, "suite": args.suite, "runs": [], "passed": True}

    if args.suite in ("all", "falcon"):
        f_runner = FalconRunner()
        f_cfg = FalconConfig(
            device_path=args.target,
            sim_size_mb=args.sim_size,
            duration_sec=args.duration,
            preset="diagram",
            bus_resets=2,
            quiet=True,
        )
        f_res = f_runner.run(f_cfg, use_ctypes=args.ctypes)
        print(f_res.summary_line())
        combined_report["runs"].append({"suite": "falcon", "passed": f_res.passed, "metrics": f_res.metrics})
        if not f_res.passed:
            combined_report["passed"] = False

    if args.suite in ("all", "storm"):
        s_runner = StormRunner()
        s_cfg = StormConfig(
            device_path=args.target,
            sim_size_mb=args.sim_size,
            duration_sec=args.duration,
            adaptive=True,
            nvme_resets=1,
            quiet=True,
        )
        s_res = s_runner.run(s_cfg, use_ctypes=args.ctypes)
        print(s_res.summary_line())
        combined_report["runs"].append({"suite": "nvme_storm_adaptive", "passed": s_res.passed, "metrics": s_res.metrics})
        if not s_res.passed:
            combined_report["passed"] = False

    if args.suite in ("all", "endurance"):
        s_runner = StormRunner()
        e_cfg = StormConfig(
            device_path=args.target,
            sim_size_mb=args.sim_size,
            endurance=True,
            fast_sim=True,
            stress_soak_sec=max(1, args.duration // 2),
            nvme_resets=1,
            pcie_resets=1,
            quiet=True,
        )
        e_res = s_runner.run(e_cfg, use_ctypes=args.ctypes)
        print(e_res.summary_line())
        combined_report["runs"].append({"suite": "nvme_storm_endurance", "passed": e_res.passed, "phases": e_res.phases})
        if not e_res.passed:
            combined_report["passed"] = False

    if args.json_out:
        Path(args.json_out).write_text(json.dumps(combined_report, indent=2), encoding="utf-8")

    return 0 if combined_report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())

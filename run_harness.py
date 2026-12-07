#!/usr/bin/env python3
"""
CLI Entry Point for Running Falcon / NVMe Storm v2.0 in Parallel Across Multiple NVMe Drives.
Accepts a JSON or YAML specification file and/or CLI device/parameter overrides.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any, Dict

# Ensure python/ package directory is importable when invoked directly
ROOT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT_DIR / "python"))

from nvme_stress_suite.harness import MultiDriveHarness, load_spec_file  # noqa: E402


def print_report(report: Dict[str, Any]) -> None:
    status_str = "PASS" if report["passed"] else "FAIL"
    sync_str = "SYNC_RESETS=ON" if report.get("sync_resets", True) else "SYNC_RESETS=OFF"
    print("=" * 124)
    print(
        f"[{status_str}] Multi-Drive Harness: '{report['harness_run']}' | "
        f"Tool: {report['tool']} | Mode: {'PARALLEL' if report['parallel'] else 'SEQUENTIAL'} | "
        f"{sync_str} | Wall Time: {report['wall_time_sec']:.2f}s"
    )
    if report.get("log_file"):
        print(f"Detailed Log File: {report['log_file']} (also: {report.get('latest_log_file', '')})")
    print("=" * 124)

    if report.get("synchronized_reset_waves"):
        print("Synchronized Cross-Drive Reset Waves:")
        for w in report["synchronized_reset_waves"]:
            print(
                f"  Wave {w['wave']} @ {w['timestamp']} | "
                f"Signaled {len(w['devices_signaled'])} drives simultaneously "
                f"(dispatch skew: {w['dispatch_skew_us']:.1f} us)"
            )
        print("-" * 124)

    if report.get("devices_skipped"):
        print("Skipped Drives (Safety Filter):")
        for sk in report["devices_skipped"]:
            print(f"  [SKIP] {sk['device']}: {sk['reason']}")
        print("-" * 124)

    print(
        f"{'DEVICE':<16} {'SERIAL_NUMBER':<18} {'FW_REV':<10} {'STATUS':<6} {'IOPS':>10} {'BW (MiB/s)':>11} "
        f"{'VERIFIED':>10} {'MISCMP':>7} {'IO_ERR':>7} {'RESETS':>7} {'REC_MS':>9}"
    )
    print("-" * 124)
    for r in report["device_results"]:
        st = "PASS" if r["passed"] else "FAIL"
        sn = str(r.get("serial_number", "-"))[:17]
        fw = str(r.get("firmware_revision", "-"))[:9]
        rec_ms = float(r.get("last_reset_recovery_ms", 0.0))
        print(
            f"{r['device']:<16} {sn:<18} {fw:<10} {st:<6} {r['iops']:>10.1f} {r['bw_mib_s']:>11.2f} "
            f"{r['verified_blocks']:>10} {r['miscompares']:>7} {r['io_errors']:>7} "
            f"{r['resets_triggered']:>7} {rec_ms:>9.2f}"
        )
    print("-" * 124)
    agg = report["aggregate"]
    print(
        f"{'AGGREGATE TOTALS':<16} {'-':<18} {'-':<10} {status_str:<6} {agg['total_iops']:>10.1f} "
        f"{agg['total_bw_mib_s']:>11.2f} {agg['total_verified_blocks']:>10} "
        f"{agg['total_miscompares']:>7} {agg['total_io_errors']:>7} "
        f"{agg.get('total_resets_triggered', 0):>7}"
    )
    print("=" * 124)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="run_harness.py",
        description="Run Falcon or NVMe Storm in parallel across multiple NVMe drives using JSON/YAML spec",
    )
    parser.add_argument(
        "-c", "--config",
        help="Path to JSON or YAML specification file (e.g., configs/falcon_xr7620.yaml)",
    )
    parser.add_argument(
        "-d", "--devices",
        nargs="+",
        help="Override or specify target NVMe device paths (e.g. /dev/nvme0n1 /dev/nvme1n1)",
    )
    parser.add_argument(
        "-t", "--duration",
        type=int,
        help="Override test duration in seconds",
    )
    parser.add_argument(
        "-r", "--nvme-resets",
        type=int,
        help="Number of in-band NVMe controller resets to inject per drive during the run",
    )
    parser.add_argument(
        "--reset-interval",
        type=int,
        help="Trigger an NVMe controller reset every N seconds during the run",
    )
    parser.add_argument(
        "--tool",
        choices=["falcon", "nvme_storm"],
        help="Override stress tool ('falcon' or 'nvme_storm')",
    )
    parser.add_argument(
        "--io-mode",
        choices=["block", "cdb"],
        help="I/O submission path: 'block' (Linux AIO/pread/pwrite) or 'cdb' (Direct 16B SCSI CDB -> NVME_IOCTL_IO_CMD passthrough)",
    )
    parser.add_argument(
        "--sequential",
        action="store_true",
        help="Run across devices sequentially instead of in parallel",
    )
    parser.add_argument(
        "--log-dir",
        help="Directory to write detailed Merlin/Falcon execution logs (default: ./logs)",
    )
    parser.add_argument(
        "--log-file",
        help="Explicit file path for the detailed execution log",
    )
    parser.add_argument(
        "-o", "--output",
        help="Write full consolidated JSON report to file",
    )

    args = parser.parse_args(argv)

    if args.config:
        spec = load_spec_file(args.config)
    else:
        spec = {"name": "cli_ad_hoc_run", "tool": args.tool or "falcon", "parameters": {}}

    harness = MultiDriveHarness(
        spec=spec,
        cli_devices=args.devices,
        cli_duration=args.duration,
        cli_tool=args.tool,
        cli_parallel=False if args.sequential else None,
        cli_nvme_resets=args.nvme_resets,
        cli_reset_interval_sec=args.reset_interval,
        cli_io_mode=args.io_mode,
        cli_log_dir=args.log_dir,
        cli_log_file=args.log_file,
    )

    report = harness.execute()
    print_report(report)

    if args.output:
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(f"Consolidated JSON report saved to: {out_path}")

    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())

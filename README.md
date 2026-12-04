# Falcon & NVMe Storm v2.0 — NVMe Stress & Data Integrity Suite

High-concurrency C11 + Python NVMe stress-testing and data integrity verification suites (**Falcon** and **NVMe Storm v2.0**) with a multi-drive parallel execution harness (`run_harness.py`) and synchronized cross-drive NVMe controller reset injection.

---

## Architecture & Key Features

1. **Falcon Workload Suite (`bin/falcon`)**:
   - **16-Segment LBA Partitioning** with simultaneous **Blue** (Sequential Up/Down), **Red** (Random R/W), and **Green** (Overlay Read) archetypes.
   - **Direct CDB / NVMe Passthrough (`--io-mode cdb`) & Linux Kernel AIO (`--io-mode block`)**:
     - `cdb` mode (`nvme_scsi_implementer`): Constructs 16-byte SCSI CDBs (`READ(16) = 0x88`, `WRITE(16) = 0x8A`, `UNMAP = 0x42`), translates them into 64-byte NVMe Submission Queue Entries (`opcode 0x02`/`0x01`/`0x09`, `cdw10` lower SLBA, `cdw11` upper SLBA, `cdw12 = NLB - 1`), and submits them directly to `/dev/nvmeXnY` or `/dev/ngXnY` via `ioctl(fd, NVME_IOCTL_IO_CMD)` and `ioctl(ctrl_fd, NVME_IOCTL_RESET)`.
     - `block` mode: Uses Linux Kernel AIO (`io_submit`/`io_getevents`) + `pread`/`pwrite` with `O_DIRECT`.
   - **64-Byte Cryptographic Sector Stamp, 512B Sub-Sector Stamps (`0x10`/`0x30`/`0x40`), & Atomic LBA Generation Table**: Detects silent data corruption, stale reads, torn writes, and misdirected writes on the fly.
   - **In-Band & Synchronized NVMe Controller Resets**: Issues `NVME_IOCTL_RESET` / `/sys/class/nvme/nvmeX/reset_controller`, enforces a 20-second `"live"` queue readiness check, and transparently re-establishes descriptors under active I/O.

2. **NVMe Storm v2.0 (`bin/nvme_storm`)**:
   - **Probabilistic Per-I/O Decision Tree**: Mixes 4K/64K/128K/1M block sizes, Sync/Async paths, inter-command micro-pauses, LBA skips, and TRIM/Deallocate (`BLKDISCARD`).
   - **Adaptive 5-Stage Escalation Ladder**: Automatically ramps from `CALM` -> `BREEZE` -> `GALE` -> `STORM` -> `HURRICANE` (up to 64 threads, QD 256).
   - **6-Phase Endurance Suite**: Baseline -> Ramp -> Sustained Saturation -> Reset Storm -> Recovery -> Full Post-Run Verification Sweep.

3. **Multi-Drive Parallel Harness (`run_harness.py`)**:
   - Accepts **YAML** or **JSON** drive/workload specifications plus CLI overrides.
   - **Built-in Safety Guards**: Automatically blocks mounted filesystems and OS boot drives (e.g., `/dev/nvme2n1` `Dell BOSS-N1`).
   - **Synchronized Cross-Drive Reset Coordinator (`sync_resets: true`)**: Fires `SIGUSR1` to all active drive processes within `< 1 ms` skew so every NVMe controller resets at the exact same wall-clock instant.

---

## Quick Start

### 1. Build & Run Unit Tests
```bash
make
make test
```

### 2. Run Parallel Multi-Drive Stress on PowerEdge XR7620
```bash
# Run Falcon across all 18 Tsecond drives using YAML or JSON spec
sudo ./run_harness.py -c configs/falcon_xr7620.yaml -o xr7620_report.json

# Reproduce the Merlin XR7620 simultaneous periodic reset storm using direct CDB passthrough (reset all drives every 30s for 5 mins)
sudo ./run_harness.py -c configs/falcon_merlin_xr7620.yaml --io-mode cdb -t 300 --reset-interval 30 -o xr7620_repro.json

# Run on specific drives with custom duration and reset count
sudo ./run_harness.py -c configs/falcon_xr7620.yaml -d /dev/nvme0n1 /dev/nvme1n1 -t 120 -r 4
```

---

## Repository Layout

- `docs/` — Requirements & architecture specifications (`overview.md`, `falcon_spec.md`, `nvme_storm_spec.md`) and reference diagrams.
- `include/` & `src/` — Shared C11 engine (`nvmestress_core.c`), Falcon (`src/falcon/`), and NVMe Storm (`src/storm/`).
- `python/nvme_stress_suite/` — Python bindings, campaign runners, and `MultiDriveHarness`.
- `configs/` — Ready-to-run YAML/JSON specifications for PowerEdge XR7620 (`falcon_xr7620.yaml`, `falcon_merlin_xr7620.yaml`, `storm_xr7620.yaml`).
- `tests/` — Automated verification and multi-drive harness test suites.

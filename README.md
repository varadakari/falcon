# Falcon & NVMe Storm v2.0 — NVMe Stress & Data Integrity Suite

High-concurrency C11 + Python NVMe stress-testing and data integrity verification suites (**Falcon** and **NVMe Storm v2.0**) with a multi-drive parallel execution harness (`run_harness.py`) and synchronized cross-drive NVMe controller reset injection.

---

## Architecture & Key Features

1. **Falcon Workload Suite (`bin/falcon`)**:
   - **16-Segment LBA Partitioning** with simultaneous **Blue** (Sequential Up/Down), **Red** (Random R/W), and **Green** (Overlay Read) archetypes.
   - **Direct CDB / NVMe Passthrough (`--io-mode cdb`) & Linux Kernel AIO (`--io-mode block`)**:
     - `cdb` mode (`nvme_scsi_implementer`): Constructs 16-byte SCSI CDBs (`READ(16) = 0x88`, `WRITE(16) = 0x8A`, `UNMAP = 0x42`, `SYNCHRONIZE_CACHE(16) = 0x91`), translates them into 64-byte NVMe Submission Queue Entries (`opcode 0x02`/`0x01`/`0x09`/`0x00`, `cdw10` lower SLBA, `cdw11` upper SLBA, `cdw12 = NLB - 1`), and submits them directly to `/dev/nvmeXnY` or `/dev/ngXnY` via `ioctl(fd, NVME_IOCTL_IO_CMD)` while sustaining high Queue Depth (`QD=5..94`) via `O_DIRECT` Kernel AIO.
     - `block` mode: Uses Linux Kernel AIO (`io_submit`/`io_getevents`) + `pread`/`pwrite` with `O_DIRECT`.
   - **Direct CDB Passthrough Reset (`nvme_cdb_passthru_reset`)**:
     - In `cdb` mode (`--reset-type cdb` or `--io-mode cdb`), resets bypass the kernel's `NVME_IOCTL_RESET` / `reset_controller` driver path and instead execute a 6-step `_do_sync_command` CDB/Admin sequence (`0x00` Flush, `0x06` Identify Controller `CNS=1`, `0x06` Identify Namespace `CNS=0`, `0x02` Get Log Page Error Info, `0x02` Get Log Page SMART/Health, and `0x0A` Get Features Number of Queues `FID=0x07`) via `NVME_IOCTL_IO_CMD` / `NVME_IOCTL_ADMIN_CMD`, capturing `nvme_reset_timing_statistics` (`device_lost_duration_us`, `device_on_bus_duration_us`, `drive_not_ready_duration_us`, `drive_ready_duration_us`, `queue_ready_duration_us`).
   - **64-Byte Cryptographic Sector Stamp, 512B Sub-Sector Stamps (`0x10`/`0x30`/`0x40`), & Atomic LBA Generation Table**: Detects silent data corruption, stale reads, torn writes, and misdirected writes on the fly.

2. **NVMe Storm v2.0 (`bin/nvme_storm`)**:
   - **Probabilistic Per-I/O Decision Tree**: Mixes 4K/64K/128K/1M block sizes, Sync/Async paths, inter-command micro-pauses, LBA skips, and TRIM/Deallocate (`BLKDISCARD`).
   - **Adaptive 5-Stage Escalation Ladder**: Automatically ramps from `CALM` -> `BREEZE` -> `GALE` -> `STORM` -> `HURRICANE` (up to 64 threads, QD 256).
   - **6-Phase Endurance Suite**: Baseline -> Ramp -> Sustained Saturation -> Reset Storm -> Recovery -> Full Post-Run Verification Sweep.

3. **Multi-Drive Parallel Harness (`run_harness.py`) & Detailed File Logging**:
   - Accepts **YAML** or **JSON** drive/workload specifications plus CLI overrides (includes a built-in zero-dependency YAML parser for air-gapped servers without `PyYAML`).
   - **Built-in Safety Guards**: Automatically blocks mounted filesystems and OS boot drives (e.g., `/dev/nvme1n1` or `/dev/nvme2n1` `Dell BOSS-N1`).
   - **Synchronized Cross-Drive Reset Coordinator (`sync_resets: true`)**: Fires `SIGUSR1` to all active drive processes within `< 1 ms` skew so every NVMe controller resets at the exact same wall-clock instant.
   - **Concise Console Output + Verbose Merlin-Style File Logs (`logs/`)**:
     - Automatically queries NVMe Identify Controller (`opcode 0x06, CNS=1`) and sysfs on every drive (`serial_number`, `model_number`, `firmware_revision`, `pci_vendor_id`, `pci_bdf`, `maximum_data_transfer_size`, `total_nvm_capacity`).
     - Writes verbose `report_characteristics`, `check_version`, `nvme_identify`, `[NVME-ID]`, `[CDB-CMD]`, `[CDB-IO]`, `[CDB-RESET]`, `[FALCON-LIVE]`, and `nvme_reset_timing_statistics` entries to `logs/<run_name>_<YYYYMMDD_HHMMSS>.log` and `logs/falcon_latest.log`, while keeping screen output concise (startup banner, reset waves, errors/warnings, and final summary table with `SERIAL_NUMBER` and `FW_REV`).

4. **Standalone Packaging (`package.sh` / `make package`) & Tsecond VDA Debug Collection (`collect_tsecond_debug.sh`)**:
   - `make package` (or `./package.sh`) builds a self-contained `falcon_nvme_stress_suite.tar.gz` bundle ready to extract and run on any target machine.
   - `collect_tsecond_debug.sh` discovers all `Tsecond*` NVMe drives from `nvme list` / sysfs, runs `Tsecond_FAE_Tool <dev> gc-status` and `Tsecond_FAE_Tool <dev> analyze` on each drive, collects every `<SN>.vda` debug dump + SMART/dmesg logs, and packages them into `.tar.gz` and `.zip` archives.

---

## Quick Start

### 1. Build, Test, & Create Standalone Package
```bash
make
make test
make package
# Or build & SCP directly to a target server:
./package.sh --scp bryck@192.168.6.209
```

### 2. Run Parallel Multi-Drive Stress on PowerEdge XR7620
```bash
# Reproduce the Merlin XR7620 simultaneous periodic reset storm using direct CDB passthrough (reset all drives every 30s for 5 mins)
sudo ./run_harness.py -c configs/falcon_merlin_xr7620.yaml --io-mode cdb -t 300 --reset-interval 30 -o xr7620_repro.json

# Follow verbose CDB commands, serial numbers, and return values in real time:
tail -f logs/falcon_latest.log

# Run on specific drives with custom log directory, duration, and reset count
sudo ./run_harness.py -c configs/falcon_xr7620.yaml -d /dev/nvme0n1 /dev/nvme1n1 -t 120 -r 4 --log-dir ./logs
```

### 3. Collect Tsecond FAE `.vda` Debug Dumps Across All Tsecond Drives
```bash
sudo ./collect_tsecond_debug.sh --fae-dir /home/bryck/Tsecond_Linux_FAE_Tool --out-dir ./tsecond_debug_bundles
```

---

## Repository Layout

- `docs/` — Requirements & architecture specifications (`overview.md`, `falcon_spec.md`, `nvme_storm_spec.md`) and reference diagrams.
- `include/` & `src/` — Shared C11 engine (`nvmestress_core.c`), Falcon (`src/falcon/`), and NVMe Storm (`src/storm/`).
- `python/nvme_stress_suite/` — Python bindings, campaign runners, and `MultiDriveHarness`.
- `configs/` — Ready-to-run YAML/JSON specifications for PowerEdge XR7620 (`falcon_xr7620.yaml`, `falcon_merlin_xr7620.yaml`, `storm_xr7620.yaml`).
- `package.sh` — Builds standalone `falcon_nvme_stress_suite.tar.gz` deployment archive.
- `collect_tsecond_debug.sh` — Collects `Tsecond_FAE_Tool` `gc-status`, `analyze`, and `<SN>.vda` files across all `Tsecond` drives into `.tar.gz` / `.zip` bundles.
- `tests/` — Automated verification and multi-drive harness test suites.

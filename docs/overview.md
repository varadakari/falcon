# NVMe Stress Testing Suite — Overview & Architecture Specification

**Document Version:** 1.0  
**Target Environment:** Linux (x86_64 / ARM64)  
**Implementation Stack:** C/C++ Core I/O Engine (`libaio`, POSIX `pthreads`, `O_DIRECT`) + Python 3 Orchestration & Automation Framework  

---

## 1. Executive Summary

This project provides two complementary, high-performance NVMe storage stress and endurance testing suites derived from the **Falcon** (`falcon_overview.png`) and **NVMe Storm v2.0** (`nvme_storm_overview.svg`) specifications:

1. **Falcon (`falcon`)** — A multi-threaded, overlapping LBA-region workload generator designed to stress controller cache coherency, command arbitration, DMA boundary handling, and bus recovery through colliding forward/backward sequential streams, random transfers, read overlays, random pauses/LBA skips, and concurrent bus resets.
2. **NVMe Storm (`nvme_storm`)** — A NAND-aware, partitioned-LBA, Linux AIO stress and endurance architecture designed to expose FTL (Flash Translation Layer) bugs, Garbage Collection (GC) latency cliffs, write amplification, and firmware recovery defects through probabilistic I/O decision trees, a 5-stage monotonic latency-hunting engine, and an automated 6-phase endurance suite.

To support both bare-metal wire-speed I/O saturation (hundreds of thousands to millions of IOPS with sub-microsecond submission overhead) and rich test automation/CI integration, the suite uses a **Hybrid C/C++ + Python Architecture**:
- **Two Standalone Native Binaries (`falcon` and `nvme_storm`)** built on top of a **Shared C/C++ Core Library (`libnvmestress`)**.
- **Python 3 Automation & Orchestration Package (`nvme_stress_suite`)** that wraps the native engine via CLI/JSON-IPC and `ctypes`/`pybind11` bindings for programmatic test composition, sysfs/reset management, telemetry collection, and reporting.

---

## 2. Problem Statement

Modern NVMe SSDs employ complex multi-core controllers, deep DRAM/SLC caches, intricate Flash Translation Layers (FTL), autonomous Garbage Collection (GC), and hardware compression/encryption engines. Standard synthetic benchmarks (such as basic `fio` profiles) often fail to uncover corner-case firmware and hardware defects because:

1. **Lack of Coordinated Stream Collisions & Overlays (Falcon Domain):**
   - Standard tools rarely run multiple threads with *intentionally colliding* forward/backward sequential walks, variable transfer/buffer sizes, random LBA skips/wait states, and read-overlay threads sweeping across active write zones while keeping deterministic per-LBA data comparison valid.
2. **Lack of NAND-Aware Probabilistic Stress & Monotonic Latency Hunting (NVMe Storm Domain):**
   - Firmware bugs frequently hide behind compound stress conditions: straddling NAND erase-block and page boundaries, hot-zone concentration, write-after-write (WAW) invalidation, `BLKDISCARD` (TRIM) churn, and worst-case voltage-swing data patterns.
   - Static workloads do not dynamically hunt for P99/P99.9 tail-latency cliffs by monotonically compounding stressors and queue depth when latency plateaus.
3. **In-Flight Fault Injection & Endurance Lifecycle:**
   - Validating controller resets (`/sys/class/nvme/nvmeX/reset_controller`) and PCIe hot-plug/surprise-removal cycles while deep asynchronous queues are actively in-flight—and separating expected reset-window errors from true firmware/data-integrity failures—requires tightly integrated orchestration and deterministic LBA stamping.

---

## 3. Suite Comparison: Falcon vs. NVMe Storm

| Feature / Dimension | Falcon (`falcon`) | NVMe Storm (`nvme_storm`) |
| :--- | :--- | :--- |
| **Primary Design Goal** | Overlapping stream collisions, variable buffer/transfer geometry, read overlays, pause/skip timing jitter | NAND/FTL internal churn, tail-latency hunting (P99/P99.9), 6-phase capacity-aware endurance validation |
| **LBA Space Topology** | **Shared / Segmented Grid (e.g., 0..15 zones)** where multiple threads intentionally overlap, cross, and collide | **Partitioned Exclusive LBA Ranges** per worker thread (`[Start_i, End_i)`), eliminating cross-thread lock overhead |
| **Thread Execution Modes** | Mix of **Synchronous** (`pread`/`pwrite`) and **Asynchronous** (`libaio`) threads with random per-thread Queue Depths | Pure high-concurrency **Linux AIO** (`io_submit`/`io_getevents`) with fixed or adaptive Queue Depth (up to 256/thread) |
| **Access Patterns** | Random or Sequential (walking **up** or **down** LBAs); **Solid** (continuous) vs. **Dashed** (random pauses & LBA skips) | Probabilistic Decision Tree: Random, Hot Zone (`-H%`), Erase Boundary (`-E%`), Seq Burst (`-B%`), WAW (`-W%`), Overlay (`-O%`), Seq Walk (`-F`) |
| **Transfer & Buffer Sizes** | **Blue**: Uniform transfer & buffer size<br>**Red**: Randomly selected transfer & buffer sizes | **Bimodal / Trimodal Mixing**: Small (`-S` 4 KiB, `-r%`), Normal (`-s` 128 KiB), Large (`-L%` 1 MiB) + Misalignment (`-m`) |
| **Read Overlays** | **Green**: Dedicated Read Overlay threads sweeping across active write zones (continuous or dashed) | Probabilistic Read-back Overlay (`-O%`) + Auto read-back verification queued after sequential burst writes |
| **Data Verification** | Shared lock-free/fine-grained LBA generation table & deterministic payload stamps for write/read threads | Per-LBA 64-byte/sector deterministic stamp (`drive + thread + seq + LBA + io_size + XOR payload`) + Phase 6 full sweep |
| **Fault Injection** | Concurrent NVMe/PCIe bus resets during active I/O | Phase 4 NVMe Controller Resets (`--nvme-resets N`) & Phase 5 PCIe Resets (`--pcie-resets N`) with recovery time tracking |

---

## 4. Shared Architecture (`libnvmestress` + Python Framework)

```
+-----------------------------------------------------------------------------------+
|                   Python 3 Automation & Orchestration Layer                       |
|  - Test Runner & Campaign Manager (YAML/JSON test suites, pytest integration)     |
|  - Sysfs / Kernel Tuner & Reset Manager (NVMe reset, PCIe rescan, SMART logs)     |
|  - Telemetry & Report Generator (JSON, CSV, HTML/SVG dashboards, Pass/Fail)       |
+-----------------------------------------+-----------------------------------------+
                                          | CLI / JSON-IPC / ctypes API
+-----------------------------------------v-----------------------------------------+
|                            Native Binaries (C/C++)                                |
|    +------------------------------------+------------------------------------+    |
|    |           falcon CLI               |          nvme_storm CLI            |    |
|    |  - Multi-zone collision scheduler  |  - Per-thread decision tree        |    |
|    |  - Sync + Async worker threads     |  - 5-Stage Adaptive Engine (-A)    |    |
|    |  - Read overlay & skip/pause gen   |  - 6-Phase Endurance (--endurance) |    |
|    +------------------------------------+------------------------------------+    |
|                                         |                                         |
|    +------------------------------------v------------------------------------+    |
|    |                  Shared Core Library (libnvmestress)                    |    |
|    |  - Device Abstraction (Real /dev/nvmeXnY, Loopback, Regular File Sim)   |    |
|    |  - Linux AIO Engine (io_setup, io_submit, io_getevents) & Sync I/O      |    |
|    |  - Aligned DMA Buffer Pool (posix_memalign, 4K/page-aligned)            |    |
|    |  - Pattern & Stamp Engine (Random, Checker, Worst-NAND, Compress, CRC)  |    |
|    |  - Lock-Free HDR Latency Histogram (min/avg/max/P99/P99.9) & Telemetry  |    |
|    |  - NUMA Topology Discovery, CPU Pinning & Kernel Sysfs Tuning           |    |
|    +-------------------------------------------------------------------------+    |
+-----------------------------------------------------------------------------------+
```

### 4.1 Device Target Modes (Real Hardware vs. Safe Simulation)
To enable safe development, CI testing, and dry-run verification without requiring dedicated scratch NVMe hardware or root privileges on every run, `libnvmestress` supports three target backends:
1. **Raw NVMe Block Device (`/dev/nvmeXnY`)**: Full `O_DIRECT`, hardware `BLKDISCARD` ioctl, sysfs queue discovery, NUMA pinning, and hardware NVMe/PCIe resets. Includes mandatory **mounted-filesystem safety guard** (refuses to write to mounted partitions or OS boot drives unless explicitly overridden in non-system namespaces).
2. **Loopback Block Device (`/dev/loopX`)**: `O_DIRECT` + `BLKDISCARD` (punches holes via `fallocate`), simulated sysfs reset hooks.
3. **Regular File Simulation Mode (`--sim-file <path> --sim-size <MB>`)**: Uses a preallocated sparse/dense backing file, aligns buffers, emulates `BLKDISCARD` via `fallocate(FALLOC_FL_PUNCH_HOLE)`, and emulates NVMe/PCIe/CDB resets via injectable fault hooks.
4. **Direct SCSI CDB -> NVMe Passthrough Mode (`--io-mode cdb`)**: Replicates `nvme_scsi_implementer` (`_do_sync_command` / `_do_async_command`) by constructing 16-byte SCSI CDBs (`READ(16) = 0x88`, `WRITE(16) = 0x8A`, `UNMAP = 0x42`, `SYNCHRONIZE_CACHE(16) = 0x91`), translating them into 64-byte NVMe Submission Queue Entries, and submitting I/O and 6-step Admin/I/O CDB controller resets (`0x00` Flush, `0x06` Identify Controller/Namespace, `0x02` Get Log Page Error/SMART, `0x0A` Get Features Number of Queues) directly via `NVME_IOCTL_IO_CMD` and `NVME_IOCTL_ADMIN_CMD`.

### 4.2 Multi-Drive Parallel Orchestration, Detailed Logging & Debug Collection
- **Multi-Drive Harness (`run_harness.py` / `MultiDriveHarness`)**: Executes Falcon or NVMe Storm concurrently across all target NVMe drives from YAML/JSON specs (with a zero-dependency YAML fallback parser), enforces OS/mounted-drive safety checks, and coordinates simultaneous cross-drive resets (`SIGUSR1` within `< 1 ms` skew).
- **Detailed File Logging (`logs/`)**: Queries NVMe Identify Controller (`opcode 0x06, CNS=1`) and sysfs for every drive (`serial_number`, `model_number`, `firmware_revision`, `pci_vendor_id`, `pci_bdf`, `maximum_data_transfer_size`, `total_nvm_capacity`) and writes Merlin/Chameleon-compatible `report_characteristics`, `check_version`, `nvme_identify`, `[NVME-ID]`, `[CDB-CMD]`, `[CDB-IO]`, `[CDB-RESET]`, `[FALCON-LIVE]`, and `nvme_reset_timing_statistics` logs to `logs/<run_name>_<timestamp>.log` and `logs/falcon_latest.log`, while keeping console output concise.
- **Standalone Packaging & Hardware VDA Debug Collection**:
  - `package.sh` / `make package` builds a portable `falcon_nvme_stress_suite.tar.gz` archive.
  - `collect_tsecond_debug.sh` automates post-test hardware debug collection across all `Tsecond` drives using `Tsecond_FAE_Tool` (`gc-status` and `analyze`), bundling all `<SN>.vda` files, SMART logs, and `dmesg` into `.tar.gz` and `.zip` archives.

---

## 5. Repository & Specification Map

- `docs/overview.md` — This architectural overview and suite comparison.
- `docs/falcon_spec.md` — Detailed Requirements & Problem Specification for the **Falcon** workload suite.
- `docs/nvme_storm_spec.md` — Detailed Requirements & Problem Specification for the **NVMe Storm v2.0** stress and endurance suite.

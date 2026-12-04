# NVMe Storm v2.0 — Requirements & Problem Specification

**Document Version:** 2.0  
**Reference Specification:** `nvme_storm_overview.svg` ("NVMe Storm — I/O Traffic Patterns & Stress Architecture")  
**Binary Name:** `nvme_storm`  
**Python Module:** `nvme_stress_suite.nvme_storm`  

---

## 1. Problem Statement & Objectives

**NVMe Storm** is a multi-threaded, Linux AIO, Direct I/O (`O_DIRECT`), NAND-aware stress and endurance engine engineered to push NVMe SSDs into their worst-case internal operating states:
- **FTL Mapping & Garbage Collection (GC) Saturation:** By combining hot-zone write concentration, NAND erase-block boundary straddling, page-level misalignment, write-after-write (WAW) invalidations, and `BLKDISCARD` (TRIM) before write.
- **Dynamic Tail-Latency Hunting (`-A`):** Instead of running a static profile, NVMe Storm monitors real-time P99 latency and monotonically escalates through a 5-stage stress ladder (`DELUGE -> TEMPEST -> MAELSTROM -> DERECHO -> HURRICANE`), ramping Queue Depth by `+32/thread` (up to `256/thread`) whenever P99 plateaus, never backing off.
- **Automated 6-Phase Endurance & Recovery Validation (`--endurance`):** Runs a pre-flight benchmark, SNIA PTS WIPC 2x capacity preconditioning, 5-stage adaptive stress, alternating forward/backward sequential walks, in-flight NVMe controller resets, in-flight PCIe hot-plug resets, and a final full-capacity read-only integrity sweep.

---

## 2. Architectural Specification Breakdown (`nvme_storm_overview.svg`)

### 2.1 NVMe Drive LBA Space Partitioning
- The drive's total LBA space (`LBA 0` to `LBA N`) is partitioned into $T$ **exclusive, non-overlapping LBA ranges**—one per worker thread (`Thread 0 .. Thread T-1`).
- Each thread owns:
  - Its own exclusive LBA range `[lba_start, lba_end)`.
  - Its own dedicated Linux AIO context (`io_context_t`) with `-q` Queue Depth slots (up to `256` QD/thread in adaptive mode).
  - NUMA-pinned CPU affinity matched to the NVMe controller's local PCIe NUMA node.
- **Aggregate Concurrency:** `-T threads * -q QD/thread = total pending I/Os`.
- Because threads never share LBA ranges, each thread maintains a **lock-free per-LBA tracking table** for deterministic data verification without cross-thread lock contention.

---

## 3. Functional Requirements

### FR-STM-01: Per-Thread Probabilistic I/O Decision Tree
For every I/O submission slot prepared in the thread's async pipeline, the engine evaluates a probabilistic decision tree to select **Offset**, **Block Size**, **Direction (Read/Write/TRIM)**, and **Modifiers**:

1. **Offset Selection Modes (within Thread $i$'s LBA Range):**
   - **Random Offset (Default):** Uniformly distributed random LBA aligned to logical block size within `[lba_start, lba_end)`.
   - **Hot Zone (`-H <pct>`, `-z <MB>`):** With probability `-H%`, concentrate the I/O offset within a `-z` MiB hot zone at the beginning of the thread's LBA range to force localized FTL mapping table thrashing and wear-leveling intervention.
   - **Erase Boundary (`-E <pct>`, `-e <MB>`):** With probability `-E%`, place the I/O offset so that the transfer straddles a NAND erase-block boundary (multiples of `-e` MiB, e.g., 4 MiB / 8 MiB / 16 MiB), forcing multi-block FTL/flash plane operations.
   - **Sequential Burst (`-B <pct>`, `-b <count>`):** With probability `-B%`, switch into burst mode for the next `-b` consecutive I/Os (`next_lba = prev_lba + io_blocks`). When `-V` (verification) is active, burst writes automatically queue a subsequent read-back verification.
   - **Write-After-Write / Overlay (`-W <pct>` re-write / `-O <pct>` read-back):**
     - **WAW (`-W%`):** Re-writes a recently written LBA from the thread's ring buffer of recent writes, immediately invalidating the prior flash page and generating GC garbage.
     - **Overlay (`-O%`):** Issues a read-back to a recently written LBA to stress controller write-buffer/read-cache coherency and verify fresh data.
   - **Sequential Walk (`-F` / Endurance Phase 3):** `128 KiB` transfers, `50/50` Read/Write mix, where even-numbered threads walk **forward** (`LBA_start -> LBA_end`) and odd-numbered threads walk **backward** (`LBA_end -> LBA_start`).

2. **Misalignment Modifier (`-m <bytes/sectors>`):**
   - Shifts every selected I/O offset by `+<misalign>` bytes/LBAs (e.g., `+4 KiB` on a 16 KiB NAND page) so transfers straddle internal NAND page boundaries.

3. **TRIM Before Write (`-D <pct>`):**
   - With probability `-D%` before issuing a write, issues a `BLKDISCARD` ioctl on the target LBA range, forcing the FTL to deallocate and immediately reprogram the LBA range.

### FR-STM-02: Bimodal / Trimodal Block Size Mixing
Each I/O selects its transfer size from a 3-tier distribution:
- **Small Block (`-S <bytes>`, `-r <pct>`):** Default `4 KiB` (`4096` bytes), selected with `-r%` probability.
- **Large Block Mix (`-L <pct>`):** Default `1 MiB` (`1048576` bytes), selected with `-L%` probability (or upgraded from remaining probability).
- **Normal Block (`-s <bytes>`):** Default `128 KiB` (`131072` bytes), selected for the remainder (`100% - r% - L%`).

### FR-STM-03: Write Data Patterns (`-X <0..3>`)
Payloads written after the integrity stamp header are filled according to `-X`:
- **`0` (Random):** High-entropy incompressible pseudo-random stream (xorshift64*) for uniform NAND cell stress.
- **`1` (Checker):** Alternating `0x5555555555555555` / `0xAAAAAAAAAAAAAAAA` at 8-byte granularity to stress bitline/wordline coupling.
- **`2` (Worst NAND):** Alternates full blocks of `0xFFFFFFFFFFFFFFFF` (all-1s) and `0x0000000000000000` (all-0s) on consecutive overwrites for maximum cell voltage swing.
- **`3` (Compress):** Repeating 8-byte word pattern to exercise hardware compression/decompression engines.

### FR-STM-04: Async I/O Pipeline (Per Thread)
- Each thread runs a non-blocking saturation loop:
  `Prepare -> In-Flight (io_submit) -> Complete (io_getevents batch) -> Resubmit`
- All `QD` slots are kept continuously saturated.
- **Wait State (`-w <max_us>`):** Optional random microsecond delay `0..w` μs injected before resubmission when testing burst/idle power transitions.

### FR-STM-05: Data Integrity Verification (`-V`)
- Every written sector/block begins with a deterministic **Integrity Stamp**:
  `[ drive_id + thread_id | seq_num + LBA | io_size | XOR-seeded deterministic payload ... ]`
- Each thread tracks the latest `{seq_num, io_size, pattern}` per 4 KiB LBA in its private partition.
- **Verification Triggers:**
  1. Every random/sequential Read to an LBA previously written during the run.
  2. Automatic read-back queued after Sequential Burst (`-B`) writes.
  3. Probabilistic Read Overlay (`-O%`) operations.
  4. **Integrity Sweep (Endurance Phase 6):** Read-only sequential scan across the entire capacity verifying every LBA against its expected stamp (`PASS = 0 miscompares`).
- Detects and classifies three distinct failure modes:
  - **Corruption:** Payload or stamp checksum mismatch.
  - **Stale Data:** Stamp valid for LBA, but `seq_num` matches an older overwritten generation (`seq < expected_seq`).
  - **Misdirected Write/Read:** Stamp magic valid, but embedded `LBA` or `drive_id/thread_id` does not match the target LBA read.

### FR-STM-06: Adaptive Latency-Hunting Mode (`-A`)
When `-A` (`--adaptive`) is enabled, NVMe Storm dynamically hunts for worst-case tail latency across a **5-stage monotonic escalation ladder**. Each stage compounds stress on top of prior stages and **never backs off**:

| Stage | Name | Active Stress Parameters | Purpose |
| :--- | :--- | :--- | :--- |
| **Stage 1** | **DELUGE** | `4 KiB` random writes, `100%` small block (`-r 100`) | Baseline random write saturation |
| **Stage 2** | **TEMPEST** | DELUGE `+ WAW 40% (-W 40) + Seq Burst 10% (-B 10)` | Write amplification & GC garbage generation |
| **Stage 3** | **MAELSTROM** | TEMPEST `+ Hot Zone 40% (-H 40) + Overlay 20% (-O 20) + Large 15% (-L 15)` | Compound damage & mixed-size cache pressure |
| **Stage 4** | **DERECHO** | MAELSTROM `+ Erase Boundary 30% (-E 30) + TRIM 15% (-D 15)` | Maximum internal churn & FTL mapping pressure |
| **Stage 5** | **HURRICANE** | DERECHO `+ Reads 30%` (70/30 W/R mix) | GC read/write interference; reads compete for NAND bus, exposing worst-case tail latency |

- **P99 Plateau Detection & QD Ramping:**
  - At the end of each monitoring window (or `--stress-soak` duration), if P99 latency plateaus (changes by $< 5\%$ over consecutive intervals), NVMe Storm first ramps Queue Depth by **`+32/thread`** (up to `256 QD/thread`) and/or advances to the next stage in the ladder.

### FR-STM-07: 6-Phase Automated Endurance Suite (`--endurance`)
When invoked with `--endurance`, NVMe Storm runs a fully automated, capacity-aware validation lifecycle:

1. **Pre-Flight Benchmark:**
   - Measures **Fresh** state: Sequential Write/Read BW (`1 MiB, QD=1`) and Random 4K Write/Read IOPS (`QD=1`).
   - Estimates total endurance test duration based on measured drive speed and capacity.
2. **PHASE 1: Preconditioning (SNIA PTS WIPC):**
   - `128 KiB` sequential writes across **`2x` full drive capacity** at `QD=32`.
   - Fills all physical NAND blocks (including over-provisioning) to force steady-state Garbage Collection.
   - Runs **Post-Precon Steady-State Measurement** to quantify performance degradation vs. fresh state.
3. **PHASE 2: Adaptive Stress:**
   - Executes the 5-stage escalation ladder (`DELUGE -> HURRICANE`) with integrity stamps (`-V`) on all writes, ramping QD up to `256/thread` (`--stress-soak <min>` per stage).
4. **PHASE 3: Sequential Walk:**
   - Forward/backward alternating threads (`128 KiB`, `50/50 R/W mix`) covering all LBAs across `--walk-passes N` passes.
5. **PHASE 4: NVMe Controller Resets (`--nvme-resets N`):**
   - Triggers `N` controller resets via `/sys/class/nvme/nvmeX/reset_controller` while random I/O is actively in-flight.
   - Tracks controller recovery time (ms) and classifies reset-induced completions separately under `Reset I/O Err` and `Reset Lat Exc`.
6. **PHASE 5: PCIe Resets (`--pcie-resets N`):**
   - Triggers `N` PCIe surprise-remove / hot-plug cycles via `/sys/bus/pci/devices/<BDF>/remove` followed by `/sys/bus/pci/rescan` and device handle reopen while I/O is active.
7. **PHASE 6: Integrity Sweep (`--sweep-passes N`):**
   - Full-capacity read-only sequential scan (`--sweep-passes N`).
   - Verifies every written LBA against its expected stamp (`PASS = 0 miscompares`).

### FR-STM-08: Automatic System & Kernel Tuning
At startup (when running with root privileges on a real NVMe device, unless `--no-tune` is specified), NVMe Storm automatically configures and restores on exit:
1. **NVMe Queue Discovery:** Reads `/sys/class/nvme/*/queue_count` and `/sys/class/nvme/*/iosqes` / `iocqes`.
2. **NUMA Topology Detection:** Reads `/sys/class/nvme/nvmeX/numa_node` and `/sys/devices/system/node/nodeN/cpulist` to pin worker threads (`pthread_setaffinity_np`) to local CPU cores.
3. **I/O Scheduler Bypass:** Writes `none` to `/sys/block/nvmeXnY/queue/scheduler`.
4. **Disable I/O Merging:** Writes `2` to `/sys/block/nvmeXnY/queue/nomerges` so the block layer does not coalesce adjacent random 4K I/Os.
5. **Raise Kernel AIO Limit:** Ensures `/proc/sys/fs/aio-max-nr` is large enough for `drives * threads * 256` concurrent I/Os.

### FR-STM-09: Reporting, Anomaly Classification & Metrics
- **Per-Interval & Lifetime Telemetry:**
  - Read/Write IOPS, Read/Write Bandwidth (MiB/s), Latency (`min`, `avg`, `max`, `P99`, `P99.9` in microseconds).
- **4 Distinct Anomaly Categories:**
  1. `Violations`: I/Os exceeding the target SLA latency threshold (`--lat-limit-us`) during normal operation.
  2. `Reset Lat Exc`: I/Os exceeding latency threshold during an active NVMe/PCIe reset window.
  3. `I/O Errors`: Unexpected I/O completion errors during normal operation (logged with `errno` decode, LBA, size, and latency).
  4. `Reset I/O Err`: Expected I/O aborts (`-EIO`, `-ENODEV`) occurring during an active NVMe/PCIe reset window.
- **Integrity Counters:** `verified`, `miscompare`, `stale`, `misdirect`.
- **Endurance Verdict Report:** Pre-flight vs. post-precon deltas, per-phase metrics, reset recovery times, and final `PASS` / `FAIL` banner.

---

## 4. CLI & Configuration Interface (`nvme_storm`)

```
Usage: nvme_storm [OPTIONS] <device_or_file> [<device2> ...]

Core Workload Options:
  -T, --threads <N>            Worker threads per drive (default: auto/4)
  -q, --qd <N>                 Initial AIO queue depth per thread (default: 8, max: 256)
  -d, --duration <sec>         Run duration in seconds for standalone mode (default: 60)
  -s, --normal-bs <bytes>      Normal block size (default: 131072 [128 KiB])
  -S, --small-bs <bytes>       Small block size (default: 4096 [4 KiB])
  -r, --small-pct <0-100>      % of small block I/Os (default: 50)
  -L, --large-pct <0-100>      % upgraded to 1 MiB large block I/Os (default: 10)
  -H, --hot-pct <0-100>        % of I/Os concentrated in hot zone (default: 0)
  -z, --hot-mb <MB>            Hot zone size per thread in MiB (default: 64)
  -E, --erase-pct <0-100>      % of I/Os straddling NAND erase boundary (default: 0)
  -e, --erase-mb <MB>          NAND erase-block size in MiB (default: 4)
  -B, --burst-pct <0-100>      % chance to start a sequential burst (default: 0)
  -b, --burst-len <N>          Number of consecutive I/Os per burst (default: 16)
  -W, --waw-pct <0-100>        % Write-After-Write on recent LBAs (default: 0)
  -O, --overlay-pct <0-100>    % Read-back overlay on recent LBAs (default: 0)
  -F, --seq-walk               Enable Sequential Walk mode (128K, 50/50 R/W, fwd/bkwd)
  -D, --trim-pct <0-100>       % BLKDISCARD (TRIM) before write (default: 0)
  -m, --misalign <bytes>       Shift every I/O offset by +bytes to straddle NAND pages (default: 0)
  -w, --wait-us <max_us>       Random wait state 0..max_us before resubmit (default: 0)
  -X, --pattern <0-3>          Write pattern: 0=Random, 1=Checker, 2=Worst-NAND, 3=Compress
  -V, --verify                 Enable deterministic stamp & payload verification

Adaptive & Endurance Modes:
  -A, --adaptive               Enable 5-stage Adaptive Latency-Hunting mode
                               (DELUGE -> TEMPEST -> MAELSTROM -> DERECHO -> HURRICANE)
  --endurance                  Run full 6-Phase Automated Endurance Test
  --stress-soak <min>          Minutes (or seconds in --fast-sim) per adaptive stage
  --walk-passes <N>            Sequential walk passes in Phase 3 (default: 1)
  --nvme-resets <N>            NVMe controller resets in Phase 4 (default: 3)
  --pcie-resets <N>            PCIe surprise-remove/rescan resets in Phase 5 (default: 3)
  --sweep-passes <N>           Full-capacity integrity sweep passes in Phase 6 (default: 1)

System, Simulation & Reporting:
  --lat-limit-us <us>          Latency violation threshold in microseconds (default: 10000)
  --no-tune                    Skip automatic sysfs/kernel tuning
  --sim-size <MB>              Use/create simulation backing file of <MB> size
  --fast-sim                   Scale capacity/soak timers for quick CI/functional validation
  --json-out <file>            Export full telemetry, phase results, and verdict as JSON
```

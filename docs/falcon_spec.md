# Falcon I/O Workload Suite — Requirements & Problem Specification

**Document Version:** 1.0  
**Reference Specification:** `falcon_overview.png` ("Falcon I/O Workload Implementation — I/O Workload Overview")  
**Binary Name:** `falcon`  
**Python Module:** `nvme_stress_suite.falcon`  

---

## 1. Problem Statement & Objectives

The **Falcon** I/O workload is engineered to expose NVMe controller, DMA engine, cache coherency, and firmware command-arbitration bugs that only manifest when heterogeneous I/O streams operate concurrently across overlapping LBA regions.

Unlike partitioned benchmarks where each thread is isolated to a private LBA slice, Falcon divides the target LBA range into a logical **16-segment grid (`Segments 0..15`)** (or user-configurable $N$ segments) and launches multiple concurrent worker threads that move across these segments with contrasting behaviors:
- Threads walking **up** (forward) or **down** (backward) across LBAs, intentionally crossing paths and colliding head-on (e.g., at Segment 8/9 boundaries).
- Mixed **synchronous** and **asynchronous** execution with randomized queue depths.
- Fixed vs. dynamically randomized transfer sizes and DMA buffer allocations.
- Continuous streams vs. intermittent streams with **random pauses (wait states)** and **random LBA skips**.
- Dedicated **Read Overlay threads** sweeping across regions actively being modified by write threads, performing real-time data integrity comparisons.
- Concurrent **bus resets** injected while all thread archetypes have I/O in-flight.

---

## 2. Visual Specification Breakdown (`falcon_overview.png`)

From the specification diagram, Falcon defines **four orthogonal dimensions** of thread behavior plotted over LBA segments `0..15`:

### 2.1 Color-Coded Thread Archetypes
1. **Blue Threads ("Same transfer & buffer sizes")**
   - Use a uniform, constant transfer size (`xfer_size`) and buffer size (`buf_size`) throughout the thread's lifecycle.
   - Can walk forward (e.g., Segments `0 -> 2`, `2 -> 4`) or backward (e.g., Segments `15 -> 13`, `13 -> 11`).
2. **Red Threads ("Random transfer & buffer sizes")**
   - Dynamically randomize both the I/O transfer size and the underlying buffer offset/allocation size per operation or per burst.
   - Can walk forward or backward, including **head-on collision pairs** (e.g., one Red thread walking `4 -> 8` and another walking `10 -> 8`, meeting at the boundary between Segments 8 and 9).
3. **Green Threads ("READ Overlays")**
   - Perform read-only overlay sweeps across wide LBA spans (e.g., forward `6 -> 14` or backward `10 -> 4`) that overlap with active Blue and Red write/read-modify-write threads.
   - Verify data integrity against known written patterns/stamps where applicable.

### 2.2 Line-Style Timing & Stride Modes
1. **Solid Arrows (Continuous Mode)**
   - Contiguous LBA progression (`next_lba = current_lba +/- xfer_blocks`) with zero artificial inter-I/O delay.
2. **Dashed / Dash-Dot Arrows ("Dash = Random wait states & skips")**
   - **Random Wait States (Pauses):** Injects a random microsecond/millisecond sleep (`usleep` / `nanosleep`) between I/O submissions or completions to stress power-state transitions (APST), coalescing timers, and arbitration bursts.
   - **Random LBA Skips:** Advances the LBA cursor by a randomized stride (`next_lba = current_lba +/- (xfer_blocks + skip_blocks)`), creating sparse, punctured sequential patterns.

---

## 3. Functional Requirements

### FR-FAL-01: LBA Grid & Segment Topology
- The target device capacity (or a user-specified LBA window `[start_lba, end_lba)`) SHALL be logically divided into $G$ segments (default $G = 16$, indexed `0` through `15` per the specification diagram).
- Each worker thread SHALL be configurable with a start segment, end segment, and wrap/bounce policy:
  - **Wrap:** Upon reaching `end_segment`, jump back to `start_segment`.
  - **Bounce (Ping-Pong):** Upon reaching `end_segment`, reverse direction (`UP <-> DOWN`).
  - **Random Segment Jump:** Pick a new random `[start_segment, end_segment]` window after completing a sweep.

### FR-FAL-02: Thread Access Modes & Directionality
- Each worker thread SHALL support:
  - **Access Pattern:** `sequential` or `random`.
  - **Sequential Direction:** `up` (increasing LBA: $LBA_0 \to LBA_N$) or `down` (decreasing LBA: $LBA_N \to LBA_0$).
  - **Collision Scheduling:** The default Falcon preset SHALL instantiate threads that intentionally converge on shared segments (such as the Segment `8 | 9` midpoint collision shown in the specification diagram).

### FR-FAL-03: Synchronous & Asynchronous Execution Engines
- Worker threads SHALL individually be configurable as either:
  1. **Synchronous (`sync`)**: Uses `pread64()` / `pwrite64()` (QD = 1 per thread) with `O_DIRECT`.
  2. **Asynchronous (`async`)**: Uses Linux kernel AIO (`io_setup`, `io_submit`, `io_getevents`) with `O_DIRECT`.
- **Random Queue Depths for Async:**
  - Async threads SHALL support either a fixed Queue Depth (`qd`) or a **randomized Queue Depth** drawn per-thread at startup or dynamically varied per epoch within `[qd_min, qd_max]` (default `[1, 128]`).

### FR-FAL-04: Transfer & Buffer Size Management (Blue vs. Red Threads)
- **Blue Mode (Fixed Transfer & Buffer Size):**
  - Thread allocates a fixed aligned buffer pool matching `fixed_iosize` (e.g., `4 KiB`, `64 KiB`, `128 KiB`).
- **Red Mode (Random Transfer & Buffer Sizes):**
  - For each I/O, the thread randomly selects a transfer size `io_size` (a multiple of the device logical block size, e.g., `4 KiB` to `1 MiB`) and selects from variable-sized or sub-indexed aligned DMA buffers (`buf_size >= io_size`) to exercise controller PRP (Physical Region Page) and SGL (Scatter/Gather List) boundary parsing.

### FR-FAL-05: Random Pauses (Wait States) & LBA Skips (Dashed Mode)
- Any thread (Blue, Red, or Green) SHALL support enabling **Dashed Mode**:
  - **Pause Probability & Range:** With probability `pause_pct` (0–100%), pause for a uniform random duration in `[pause_min_us, pause_max_us]`.
  - **LBA Skip Probability & Range:** In sequential mode, with probability `skip_pct` (0–100%), skip forward/backward by a random number of logical blocks in `[skip_min_lbas, skip_max_lbas]`.

### FR-FAL-06: Read Overlay Threads (Green Mode)
- Read Overlay threads SHALL execute 100% read operations across a designated multi-segment span that overlaps with active Blue/Red write threads.
- Read Overlay threads SHALL support both continuous (solid green arrow) and dashed/skipping (dash-dot green arrow) traversal in either `up` or `down` LBA direction.

### FR-FAL-07: Data Comparisons on Write/Read & Overlay Threads
- Falcon SHALL maintain a shared, thread-safe **LBA State & Generation Map** so that data comparisons remain valid even when multiple threads and Read Overlays access overlapping LBA segments:
  - **Per-LBA Lock / Atomic Generation Table:** Each logical 4 KiB block (or sector) in the active test window has an entry tracking `{generation_seq, writer_thread_id, pattern_seed, write_in_progress_flag}`.
  - **Sector Header Stamp:** Every written 4 KiB block starts with a deterministic header:
    - `magic` (`0x46414C434F4E3031` = `"FALCON01"`)
    - `lba` (64-bit starting LBA of the 4 KiB block)
    - `generation` (64-bit monotonic write generation counter)
    - `thread_id` (16-bit writer ID) + `flags` (16-bit) + `xfer_size` (32-bit)
    - `crc32c` / `xor_checksum` over the 4 KiB block payload.
  - **Safe Concurrent Verification Rule:**
    - If a block is currently marked `write_in_progress` by a concurrent thread at the exact instant a Read or Read Overlay thread reads it, verification validates that the block matches *either* the pre-write generation, the new generation, or skips transient torn-write comparison if hardware atomicity (`AWUN`/`AWUPF`) is smaller than the block; all quiescent blocks (`write_in_progress == 0`) MUST strictly verify their header magic, LBA address, generation stamp, and payload checksum.
    - Any mismatch on a quiescent block is immediately flagged and logged as a **Data Miscompare**.

### FR-FAL-08: Bus Resets & Direct CDB Passthrough Resets During I/O
- Falcon SHALL include a dedicated **Bus Reset Injector** (enabled via `--bus-resets`, `--reset-interval`, or external `SIGUSR1` from the multi-drive harness):
  - **Direct CDB Passthrough Reset (`--io-mode cdb` / `--reset-type cdb`)**: Bypasses the kernel's `NVME_IOCTL_RESET` / `reset_controller` driver path and executes a 6-step `_do_sync_command` CDB/Admin sequence (`0x00` Flush, `0x06` Identify Controller `CNS=1`, `0x06` Identify Namespace `CNS=0`, `0x02` Get Log Page Error Info, `0x02` Get Log Page SMART/Health, `0x0A` Get Features Number of Queues `FID=0x07`) via `NVME_IOCTL_IO_CMD` / `NVME_IOCTL_ADMIN_CMD`, recording `nvme_reset_timing_statistics` (`device_lost_duration_us`, `device_on_bus_duration_us`, `drive_not_ready_duration_us`, `drive_ready_duration_us`, `queue_ready_duration_us`).
  - **Driver/PCIe Reset (`--reset-type nvme|pcie`)**: Triggers NVMe controller resets (`/sys/class/nvme/nvmeX/reset_controller`) or PCIe function-level resets (`/sys/bus/pci/devices/<BDF>/reset`) while Blue, Red, and Green threads are actively issuing I/O.
  - Coordinates with the verification table so that I/Os aborted by the reset (`-EIO`, `-ENODEV`, `-ECANCELED`) are recorded as `reset_io_errors` rather than data corruptions, and verifies that once the device recovers within the 20-second queue readiness threshold, subsequent reads match either the pre-reset or post-reset committed generation.

### FR-FAL-09: Direct CDB I/O Submission (`--io-mode cdb`) & Detailed Telemetry Logging
- When `--io-mode cdb` is selected, Falcon SHALL construct 16-byte SCSI CDBs (`READ(16) = 0x88`, `WRITE(16) = 0x8A`, `UNMAP = 0x42`), translate them into 64-byte NVMe SQEs (`opcode 0x02`/`0x01`/`0x09`), and submit direct `NVME_IOCTL_IO_CMD` passthrough commands alongside high-QD `O_DIRECT` Kernel AIO.
- On device open, Falcon SHALL query NVMe Identify Controller (`opcode 0x06, CNS=1`) and sysfs to capture `serial_number`, `model_number`, `firmware_rev`, `pci_vendor_id`, `pci_subsys_id`, `ctrl_id_num`, `nvme_version`, and `mdts_bytes`, and tag `[NVME-ID]`, `[CDB-CMD]`, `[CDB-IO]`, `[CDB-RESET]`, and `[FALCON-LIVE]` log lines with `SN=<serial_number>`.

---

## 4. Default "Diagram Preset" (`--preset diagram`)

To faithfully reproduce `falcon_overview.png` out of the box, `falcon --preset diagram` instantiates the exact 13-stream topology depicted in the specification slide across Segments `0..15`:

| Stream ID | Archetype | Style | Direction | Segment Span | Sync/Async | Description |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `S01` | Green (Read Overlay) | Solid | Up ($\to$) | `5 -> 13` | Async (Random QD) | Continuous forward read overlay across mid/high segments |
| `S02` | Red (Rand Xfer/Buf) | Solid | Up ($\to$) | `4 -> 8` | Async (Random QD) | Forward random-size writer/reader |
| `S03` | Red (Rand Xfer/Buf) | Solid | Down ($\leftarrow$) | `12 -> 10` | Sync | Short backward random-size stream |
| `S04` | Blue (Same Xfer/Buf) | Solid | Up ($\to$) | `0 -> 2` | Sync | Low-LBA forward fixed-size stream |
| `S05` | Blue (Same Xfer/Buf) | Solid | Down ($\leftarrow$) | `15 -> 14` | Sync | High-LBA backward fixed-size stream |
| `S06` | Blue (Same Xfer/Buf) | Solid | Up ($\to$) | `2 -> 4` | Async (Random QD) | Handoff forward fixed-size stream |
| `S07` | Blue (Same Xfer/Buf) | Solid | Down ($\leftarrow$) | `14 -> 12` | Async (Random QD) | Handoff backward fixed-size stream |
| `S08` | Red (Rand Xfer/Buf) | Solid | Up ($\to$) | `7 -> 8` | Async (Random QD) | **Head-on collision left** into Segment 8/9 boundary |
| `S09` | Red (Rand Xfer/Buf) | Solid | Down ($\leftarrow$) | `10 -> 8` | Async (Random QD) | **Head-on collision right** into Segment 8/9 boundary |
| `S10` | Blue (Same Xfer/Buf) | Dashed | Up ($\to$) | `0 -> 3` | Async (Random QD) | Forward fixed-size with pauses & LBA skips |
| `S11` | Blue (Same Xfer/Buf) | Dashed | Down ($\leftarrow$) | `15 -> 13` | Async (Random QD) | Backward fixed-size with pauses & LBA skips |
| `S12` | Blue (Same Xfer/Buf) | Dashed | Up ($\to$) | `3 -> 6` | Sync | Mid-LBA forward dashed stream |
| `S13` | Blue (Same Xfer/Buf) | Dash-Dot | Down ($\leftarrow$) | `13 -> 10` | Sync | Mid-LBA backward dashed stream |
| `S14` | Red (Rand Xfer/Buf) | Dashed | Up ($\to$) | `6 -> 8` | Async (Random QD) | Dashed random-size forward stream |
| `S15` | Red (Rand Xfer/Buf) | Dotted | Down ($\leftarrow$) | `9 -> 8` | Sync | Fine-skip random-size backward stream |
| `S16` | Green (Read Overlay) | Dash-Dot | Down ($\leftarrow$) | `10 -> 4` | Async (Random QD) | Backward read overlay with random waits & skips |

*(Users can run `--preset diagram` or customize thread counts, ratios of Blue/Red/Green, sync/async mix, and segment spans via CLI flags or Python YAML/JSON configs.)*

---

## 5. CLI & Configuration Interface (`falcon`)

```
Usage: falcon [OPTIONS] <device_or_file>

Core Options:
  -d, --device <path>          Target NVMe device (/dev/nvmeXnY) or simulation file
  -D, --duration <sec>         Test duration in seconds (default: 60)
  -G, --segments <N>           Number of LBA grid segments (default: 16)
  -P, --preset <name>          Workload preset: 'diagram' (default), 'collision', 'overlay-heavy', 'custom'
  -T, --threads <N>            Total worker threads in custom mode (default: 16)
  --blue-pct <0-100>           % of threads with fixed transfer/buffer size (default: 45)
  --red-pct <0-100>            % of threads with random transfer/buffer size (default: 35)
  --green-pct <0-100>          % of threads acting as Read Overlays (default: 20)
  --async-pct <0-100>          % of threads using Linux AIO vs synchronous I/O (default: 60)
  --qd-range <min:max>         Random queue depth range for async threads (default: 4:64)
  --xfer-fixed <bytes>         Transfer size for Blue threads (default: 65536)
  --xfer-range <min:max>       Transfer size range for Red threads (default: 4096:524288)
  --dashed-pct <0-100>         % of threads with random pauses & LBA skips (default: 50)
  --pause-range <min:max_us>   Random wait state range in microseconds (default: 50:5000)
  --skip-range <min:max_lba>   Random LBA skip range in blocks (default: 1:256)
  --rw-mix <0-100>             Write percentage on Blue/Red threads (default: 70)
  -V, --verify                 Enable per-block header/CRC data comparison (default: on)
  --bus-resets <N>             Inject N controller/bus resets during run (default: 0)
  --reset-type <nvme|pcie|cdb> Reset mechanism: 'nvme', 'pcie', or 'cdb' (default: nvme; auto 'cdb' in cdb mode)
  --io-mode <block|cdb>        I/O path: 'block' (Linux AIO/pread/pwrite) or 'cdb' (16B SCSI CDB -> NVME_IOCTL_IO_CMD)
  --sim-size <MB>              Create/use simulation file of <MB> size if path is not a block dev
  --json-out <file>            Write structured JSON test report & per-segment telemetry
```

---

## 6. Telemetry, Reporting & Pass/Fail Criteria

### 6.1 Metrics Captured
- **Global & Per-Archetype (Blue / Red / Green) Metrics:**
  - IOPS (Read, Write, Overlay Read), Bandwidth (MiB/s), Average & Tail Latency (`min`, `avg`, `max`, `P99`, `P99.9`).
  - Sync vs. Async thread throughput breakdown.
- **LBA Grid Heatmap (`Segments 0..15`):**
  - Per-segment Read count, Write count, Overlay Read count, and **Collision count** (number of times $\ge 2$ threads accessed the same segment within the same millisecond window).
- **Data Integrity & Reset Counters:**
  - `blocks_verified`, `miscompare_errors`, `torn_write_skips`, `io_errors`, `reset_count`, `reset_recovery_ms`.

### 6.2 Pass/Fail Verdict
- **PASS:** Zero unexpected `io_errors` outside active bus-reset windows, zero `miscompare_errors`, and all injected bus resets recover within the timeout threshold (default 30 seconds).
- **FAIL:** Any data miscompare on a quiescent block, any unrecovered controller/bus reset, or any unexpected I/O completion error.

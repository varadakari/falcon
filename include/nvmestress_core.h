#ifndef NVMESTRESS_CORE_H
#define NVMESTRESS_CORE_H

#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <sys/types.h>
#include <pthread.h>
#include <linux/aio_abi.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVME_DEFAULT_BLOCK_SIZE 4096ULL
#define FALCON_STAMP_MAGIC      0x46414C434F4E3031ULL /* "FALCON01" */
#define STORM_STAMP_MAGIC       0x4E5653544F524D32ULL /* "NVSTORM2" */

/* Write data patterns */
typedef enum {
    PATTERN_RANDOM      = 0, /* High-entropy xorshift64* */
    PATTERN_CHECKER     = 1, /* 0x5555555555555555 / 0xAAAAAAAAAAAAAAAA */
    PATTERN_WORST_NAND  = 2, /* Alternating all-1s / all-0s per generation */
    PATTERN_COMPRESS    = 3  /* Repeating 8-byte word */
} nvme_pattern_t;

/* Reset mechanism */
typedef enum {
    RESET_NONE = 0,
    RESET_NVME = 1, /* Linux NVMe controller reset (NVME_IOCTL_RESET / reset_controller) */
    RESET_PCIE = 2, /* PCIe bus remove/rescan */
    RESET_CDB  = 3  /* Direct SCSI/NVMe CDB Passthrough Reset (_do_sync_command via NVME_IOCTL_ADMIN_CMD/IO_CMD, no kernel reset_controller) */
} nvme_reset_type_t;

/* Command Submission / Implementer Mode */
typedef enum {
    IO_MODE_BLOCK = 0, /* Standard Linux block layer (pread/pwrite + Kernel AIO) */
    IO_MODE_CDB   = 1  /* Direct CDB -> NVMe Passthrough (nvme_scsi_implementer style via NVME_IOCTL_IO_CMD / NVME_IOCTL_RESET) */
} nvme_io_mode_t;

/* 16-byte SCSI CDB -> 64-byte NVMe Submission Queue Entry descriptor (matches Chameleon nvme_scsi_implementer) */
typedef struct {
    uint8_t  cdb[16];          /* 16-byte SCSI CDB: 0x88 READ(16), 0x8A WRITE(16), 0x42 UNMAP, 0x1B START STOP UNIT */
    uint8_t  cdb_len;          /* CDB length in bytes (6, 10, or 16) */
    char     cdb_hex[56];      /* Formatted "88 00 00 00 00 05 a3 8a 0f a7 00 00 00 79 00 00" */
    uint8_t  nvme_opcode;      /* 0x02 Read, 0x01 Write, 0x09 DSM, 0x06 Identify, 0x0A Get Features, 0x00 Flush */
    bool     is_admin;         /* True if translated to NVMe Admin SQE (_do_sync_command) */
    uint32_t nsid;             /* Namespace ID (default 1, or 0 / 0xFFFFFFFF for Admin) */
    uint64_t slba;             /* Starting hardware LBA */
    uint32_t nlb;              /* 0-based number of logical blocks (cdw12 & 0xFFFF) */
    uint32_t cdw10;            /* Lower 32 bits of SLBA or Admin CDW10 */
    uint32_t cdw11;            /* Upper 32 bits of SLBA or Admin CDW11 */
    uint32_t cdw12;            /* NLB (0-based) | flags */
    uint32_t data_len;         /* Transfer length in bytes */
    uint32_t timeout_ms;       /* Command timeout in ms (10000ms for I/O, 30000ms for Admin/Reset _do_sync_command) */
    int      status;           /* NVMe completion status / errno */
} nvme_cdb_cmd_t;

/* Chameleon nvme_reset_timing_statistics breakdown (matches Slice 0 nvme_reset telemetry) */
typedef struct {
    uint64_t device_lost_us;       /* device_lost_duration */
    uint64_t device_on_bus_us;     /* device_on_bus_duration */
    uint64_t drive_not_ready_us;   /* drive_not_ready_duration */
    uint64_t drive_ready_us;       /* drive_ready_duration */
    uint64_t queue_ready_us;       /* queue_ready_duration */
    uint32_t sync_admin_cmds_sent; /* Number of _do_sync_command Admin/CDB commands issued during reset */
    int      sync_cmd_status;      /* 0 on success, -ETIMEDOUT (4000000000010005) on _do_sync_command timeout */
    char     reset_cdb_hex[56];    /* Primary SCSI Reset/Sync CDB issued on Slice 0 */
} nvme_reset_timing_t;

/* 64-byte deterministic sector/block stamp header */
typedef struct __attribute__((packed)) {
    uint64_t magic;        /* FALCON_STAMP_MAGIC or STORM_STAMP_MAGIC */
    uint64_t lba;          /* 4KiB block LBA index */
    uint64_t seq;          /* Monotonic generation / sequence number */
    uint32_t io_size;      /* Transfer size in bytes of the parent I/O */
    uint16_t drive_id;     /* Target drive ID */
    uint16_t thread_id;    /* Worker thread ID */
    uint32_t pattern;      /* Pattern type used */
    uint32_t flags;        /* Reserved / archetype flags */
    uint64_t timestamp_ns; /* Monotonic write timestamp */
    uint64_t payload_crc;  /* 64-bit FNV1a/XOR integrity hash of the 4K block */
    uint64_t header_crc;   /* 64-bit hash over the first 56 bytes of this header */
} nvme_block_stamp_t;

_Static_assert(sizeof(nvme_block_stamp_t) == 64, "nvme_block_stamp_t must be 64 bytes");

/* Per-4K LBA tracking entry for concurrent/partitioned verification */
typedef struct {
    _Atomic uint64_t seq;            /* Latest committed generation (0 = unwritten) */
    _Atomic uint64_t write_epoch;    /* Increments on every write start AND write end */
    _Atomic uint32_t active_writers; /* Number of threads currently writing this LBA */
    _Atomic uint16_t writer_tid;     /* Last writer thread ID */
    _Atomic uint16_t pattern;        /* Last pattern written */
    _Atomic uint8_t  overlap_gen;    /* Set to 1 if overlapping async writes occurred on this LBA */
} nvme_lba_state_t;

/* Device handle abstraction */
typedef struct {
    char     path[512];
    int      fd;
    int      ctrl_fd;          /* Controller character device fd (/dev/nvmeX) for direct NVME_IOCTL_RESET / Admin */
    uint16_t drive_id;
    bool     is_block_dev;
    bool     is_char_dev;      /* True if path is /dev/ngXnY or /dev/nvmeX char device */
    bool     is_nvme_dev;
    bool     use_o_direct;
    nvme_io_mode_t io_mode;    /* IO_MODE_BLOCK or IO_MODE_CDB */
    uint32_t nsid;             /* NVMe Namespace ID (queried via NVME_IOCTL_ID, default 1) */
    uint32_t hw_sector_size;   /* Hardware logical block size in bytes (512 or 4096, matching log 0x200) */
    uint64_t total_capacity_bytes; /* Full physical device capacity in bytes */
    uint64_t size_bytes;
    uint64_t block_size;       /* Logical block size (norm. 4096 for stress) */
    uint64_t num_blocks;       /* size_bytes / 4096 */
    int      numa_node;
    char     nvme_ctrl_path[256]; /* e.g., /sys/class/nvme/nvme0 */
    char     nvme_ctrl_dev[64];   /* e.g., /dev/nvme0 */
    char     pci_bdf[64];         /* e.g., 0000:01:00.0 */
    char     serial_number[64];   /* e.g., 005T1700001532 */
    char     model_number[128];   /* e.g., Tsecond BLK-E-16T-OPAL-G1-M2 */
    char     firmware_rev[64];    /* e.g., 3F9399EP */
    char     pci_vendor_id[16];   /* e.g., 1b4b */
    char     pci_subsys_id[16];   /* e.g., 1b4b */
    uint16_t ctrl_id_num;         /* Controller ID from Identify Controller */
    uint32_t nvme_version;        /* NVMe Version from Identify Controller (e.g. 0x00010400) */
    uint32_t mdts_bytes;          /* Maximum Data Transfer Size in bytes */

    /* CDB / Passthrough telemetry */
    _Atomic uint64_t cdb_cmds_issued;
    _Atomic uint64_t cdb_ioctl_errors;
    pthread_mutex_t  last_cdb_lock;
    nvme_cdb_cmd_t   last_error_cdb;

    /* Reset simulation & tracking */
    _Atomic bool     reset_in_progress;
    _Atomic bool     queues_ready;       /* False while controller & I/O queues are re-initializing during CDB reset */
    _Atomic uint64_t reset_window_until_ns;
    _Atomic uint64_t reset_count;
    _Atomic uint64_t cdb_reset_count;    /* Resets executed via CDB / _do_sync_command sequence */
    _Atomic uint64_t reset_timeout_errors;
    _Atomic uint64_t last_reset_recovery_us;
    nvme_reset_timing_t last_reset_timing;
    pthread_mutex_t  reset_lock;
} nvme_device_t;

/* Latency histogram (HDR-lite bucketed from 1us to >10s) */
#define LAT_BUCKETS 4096 /* 0..4095 in 10us steps up to ~40ms, plus overflow buckets */
typedef struct {
    _Atomic uint64_t count;
    _Atomic uint64_t sum_us;
    _Atomic uint64_t min_us;
    _Atomic uint64_t max_us;
    _Atomic uint64_t buckets[LAT_BUCKETS];
    _Atomic uint64_t high_buckets[1024]; /* 1ms per bucket up to 1024ms */
    _Atomic uint64_t ultra_max_count;    /* > 1s */
} nvme_lat_hist_t;

typedef struct {
    double min_us;
    double avg_us;
    double max_us;
    double p50_us;
    double p99_us;
    double p999_us;
    uint64_t count;
} nvme_lat_summary_t;

/* Linux Kernel AIO wrapper functions */
int nvme_aio_setup(unsigned nr_events, aio_context_t *ctx_out);
int nvme_aio_destroy(aio_context_t ctx);
int nvme_aio_submit(aio_context_t ctx, long nr, struct iocb **iocbpp);
int nvme_aio_getevents(aio_context_t ctx, long min_nr, long nr,
                       struct io_event *events, struct timespec *timeout);

/* Time & PRNG utilities */
uint64_t nvme_now_ns(void);
uint64_t nvme_now_us(void);
void     nvme_sleep_us(uint64_t us);
uint64_t nvme_xorshift64(uint64_t *state);
uint64_t nvme_rand_range(uint64_t *state, uint64_t min_val, uint64_t max_val);

/* Device lifecycle & tuning */
int  nvme_device_open(nvme_device_t *dev, const char *path, uint16_t drive_id,
                      uint64_t sim_size_mb, bool allow_o_direct);
void nvme_device_set_io_mode(nvme_device_t *dev, nvme_io_mode_t mode);
void nvme_device_close(nvme_device_t *dev);
int  nvme_device_trim(nvme_device_t *dev, uint64_t offset_bytes, uint64_t len_bytes);
int  nvme_device_trigger_reset(nvme_device_t *dev, nvme_reset_type_t reset_type);
void nvme_register_signal_handlers(void);
bool nvme_consume_external_reset_request(void);
int  nvme_pin_thread_to_numa(int numa_node, int thread_idx);
int  nvme_tune_system(nvme_device_t *dev, bool enable);

/* Direct CDB & NVMe Passthrough Engine (nvme_scsi_implementer compatible) */
void    nvme_build_scsi_cdb16(uint8_t opcode_scsi, uint64_t slba_hw, uint32_t transfer_blocks_hw,
                              uint32_t nsid, uint32_t data_len, nvme_cdb_cmd_t *cmd_out);
void    nvme_build_scsi_reset_cdb(uint8_t scsi_opcode, uint32_t nsid, nvme_cdb_cmd_t *cmd_out);
int     nvme_cdb_do_sync_command(nvme_device_t *dev, const nvme_cdb_cmd_t *cdb_cmd,
                                 void *data_buf, uint32_t timeout_ms);
int     nvme_cdb_passthru_reset(nvme_device_t *dev, nvme_reset_type_t reset_type,
                                nvme_reset_timing_t *timing_out);
bool    nvme_cdb_wait_queue_ready(nvme_device_t *dev, uint32_t timeout_ms);
ssize_t nvme_cdb_passthru_io(nvme_device_t *dev, void *buf, size_t io_size,
                             uint64_t offset_bytes, bool is_write, nvme_cdb_cmd_t *cmd_trace_out);
ssize_t nvme_io_sync(nvme_device_t *dev, void *buf, size_t io_size,
                     uint64_t offset_bytes, bool is_write, nvme_cdb_cmd_t *cmd_trace_out);

/* Buffer & Stamp / Verification engine */
void *nvme_alloc_aligned(size_t size_bytes);
void  nvme_free_aligned(void *ptr);

void nvme_stamp_buffer(void *buf, size_t io_size, uint64_t start_lba,
                       uint64_t magic, uint64_t seq, uint16_t drive_id,
                       uint16_t thread_id, nvme_pattern_t pattern, uint32_t flags);

typedef enum {
    VERIFY_OK         = 0,
    VERIFY_UNWRITTEN  = 1,
    VERIFY_TORN_SKIP  = 2,
    VERIFY_CORRUPT    = 3,
    VERIFY_STALE      = 4,
    VERIFY_MISDIRECT  = 5
} nvme_verify_result_t;

nvme_verify_result_t nvme_verify_block_4k(const void *block_buf, uint64_t expected_lba,
                                          uint64_t expected_magic,
                                          const nvme_lba_state_t *lba_table,
                                          uint64_t total_lbas,
                                          uint64_t pre_read_epoch,
                                          char *err_detail, size_t err_detail_len);

/* Histogram API */
void nvme_hist_init(nvme_lat_hist_t *h);
void nvme_hist_record(nvme_lat_hist_t *h, uint64_t lat_us);
void nvme_hist_summarize(const nvme_lat_hist_t *h, nvme_lat_summary_t *out);

#ifdef __cplusplus
}
#endif

#endif /* NVMESTRESS_CORE_H */

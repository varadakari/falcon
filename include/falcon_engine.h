#ifndef FALCON_ENGINE_H
#define FALCON_ENGINE_H

#include "nvmestress_core.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FALCON_MAX_SEGMENTS 64
#define FALCON_MAX_THREADS  128
#define FALCON_MAX_QD       256

/* Color-coded Falcon Thread Archetypes (per falcon_overview.png) */
typedef enum {
    FALCON_ARCH_BLUE  = 0, /* Same transfer & buffer sizes */
    FALCON_ARCH_RED   = 1, /* Random transfer & buffer sizes */
    FALCON_ARCH_GREEN = 2  /* READ Overlays */
} falcon_archetype_t;

/* Line-style Timing & Stride Modes */
typedef enum {
    FALCON_STYLE_SOLID    = 0, /* Continuous sequential or random */
    FALCON_STYLE_DASHED   = 1, /* Random wait states & LBA skips */
    FALCON_STYLE_DASHDOT  = 2, /* Alternating bursts with wait states & skips */
    FALCON_STYLE_DOTTED   = 3  /* Fine-grained frequent skips & pauses */
} falcon_style_t;

/* LBA Traversal Direction */
typedef enum {
    FALCON_DIR_UP     = 0, /* Walk up LBAs (0 -> N) */
    FALCON_DIR_DOWN   = 1, /* Walk down LBAs (N -> 0) */
    FALCON_DIR_RANDOM = 2  /* Random LBA within assigned segment window */
} falcon_dir_t;

/* Per-stream configuration */
typedef struct {
    int                stream_id;
    char               name[32];
    falcon_archetype_t archetype;
    falcon_style_t     style;
    falcon_dir_t       direction;
    int                seg_start;     /* Inclusive segment index (0..G-1) */
    int                seg_end;       /* Inclusive segment index (0..G-1) */
    bool               is_async;      /* true = Linux AIO, false = sync pread/pwrite */
    int                qd;            /* Queue depth for async (1 for sync) */
    size_t             fixed_xfer;    /* Fixed transfer size (Blue / Green) */
    size_t             min_xfer;      /* Min transfer size (Red) */
    size_t             max_xfer;      /* Max transfer size (Red) */
    int                write_pct;     /* 0 for Green, 0..100 for Blue/Red */
    int                pause_pct;     /* % chance of random pause on dashed streams */
    uint64_t           pause_min_us;
    uint64_t           pause_max_us;
    int                skip_pct;      /* % chance of LBA skip on dashed streams */
    uint64_t           skip_min_lba;
    uint64_t           skip_max_lba;
} falcon_stream_cfg_t;

/* Global Falcon run configuration */
typedef struct {
    char               device_path[512];
    uint64_t           sim_size_mb;
    uint32_t           duration_sec;
    int                num_segments;     /* Default 16 (Segments 0..15) */
    char               preset[32];       /* "diagram", "collision", "overlay-heavy", "custom" */
    int                num_threads;      /* Used in custom mode */
    int                blue_pct;
    int                red_pct;
    int                green_pct;
    int                async_pct;
    int                qd_min;
    int                qd_max;
    size_t             xfer_fixed;
    size_t             xfer_min;
    size_t             xfer_max;
    int                dashed_pct;
    uint64_t           pause_min_us;
    uint64_t           pause_max_us;
    uint64_t           skip_min_lba;
    uint64_t           skip_max_lba;
    int                rw_mix_write_pct;
    nvme_pattern_t     pattern;
    bool               verify;
    int                bus_resets;
    nvme_reset_type_t  reset_type;
    nvme_io_mode_t     io_mode;          /* IO_MODE_BLOCK or IO_MODE_CDB */
    bool               inject_corrupt_test; /* Internal test hook to validate miscompare detector */
    char               json_out[512];
    bool               quiet;
} falcon_config_t;

/* Per-segment telemetry */
typedef struct {
    _Atomic uint64_t read_ios;
    _Atomic uint64_t write_ios;
    _Atomic uint64_t overlay_read_ios;
    _Atomic uint64_t bytes_transferred;
    _Atomic uint64_t collisions;         /* Concurrent accesses detected in segment */
    _Atomic uint32_t active_threads_mask;
} falcon_segment_stats_t;

/* Aggregate Falcon run results */
typedef struct {
    bool               passed;
    double             elapsed_sec;
    uint64_t           total_read_ios;
    uint64_t           total_write_ios;
    uint64_t           total_overlay_ios;
    uint64_t           total_bytes_read;
    uint64_t           total_bytes_written;
    double             total_iops;
    double             total_bw_mib_s;

    /* Breakdown by archetype */
    uint64_t           blue_ios;
    uint64_t           red_ios;
    uint64_t           green_ios;
    uint64_t           sync_ios;
    uint64_t           async_ios;
    uint64_t           cdb_cmds_issued;
    uint64_t           pause_events;
    uint64_t           skip_events;

    /* Integrity & Error counters */
    uint64_t           blocks_verified;
    uint64_t           unwritten_skips;
    uint64_t           torn_write_skips;
    uint64_t           miscompare_errors;
    uint64_t           stale_errors;
    uint64_t           misdirect_errors;
    uint64_t           io_errors;
    uint64_t           reset_io_errors;
    uint64_t           resets_triggered;
    uint64_t           cdb_resets_triggered;
    double             last_reset_recovery_ms;
    nvme_reset_timing_t last_reset_timing;
    char               serial_number[64];
    char               model_number[128];
    char               firmware_rev[64];
    char               pci_vendor_id[16];
    char               pci_subsys_id[16];
    char               pci_bdf[64];
    char               ctrl_dev[512];
    uint32_t           nsid;
    uint32_t           hw_sector_size;
    uint64_t           total_capacity_bytes;
    char               first_error_detail[256];

    nvme_lat_summary_t read_lat;
    nvme_lat_summary_t write_lat;
    nvme_lat_summary_t overlay_lat;

    int                num_segments;
    uint64_t           seg_reads[FALCON_MAX_SEGMENTS];
    uint64_t           seg_writes[FALCON_MAX_SEGMENTS];
    uint64_t           seg_overlays[FALCON_MAX_SEGMENTS];
    uint64_t           seg_collisions[FALCON_MAX_SEGMENTS];
} falcon_results_t;

void falcon_default_config(falcon_config_t *cfg);
int  falcon_build_streams(const falcon_config_t *cfg, falcon_stream_cfg_t *streams, int max_streams);
int  falcon_run(const falcon_config_t *cfg, falcon_results_t *results_out);
int  falcon_write_json_report(const char *path, const falcon_config_t *cfg,
                              const falcon_stream_cfg_t *streams, int num_streams,
                              const falcon_results_t *res);

#ifdef __cplusplus
}
#endif

#endif /* FALCON_ENGINE_H */

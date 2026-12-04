#ifndef STORM_ENGINE_H
#define STORM_ENGINE_H

#include "nvmestress_core.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STORM_MAX_THREADS 128
#define STORM_MAX_QD      256
#define STORM_WAW_RING_SZ 128

/* 5-Stage Monotonic Adaptive Escalation Ladder */
typedef enum {
    STORM_STAGE_CUSTOM    = 0,
    STORM_STAGE_DELUGE    = 1, /* 4 KiB random writes, 100% small block */
    STORM_STAGE_TEMPEST   = 2, /* + WAW 40% + burst 10% */
    STORM_STAGE_MAELSTROM = 3, /* + hot 40% + overlay 20% + large 15% */
    STORM_STAGE_DERECHO   = 4, /* + erase 30% + TRIM 15% */
    STORM_STAGE_HURRICANE = 5  /* + reads 30% — GC interference */
} storm_stage_t;

/* NVMe Storm Configuration */
typedef struct {
    char              device_path[512];
    uint64_t          sim_size_mb;
    int               threads;           /* -T */
    int               qd;                /* -q (up to 256 in adaptive) */
    uint32_t          duration_sec;      /* -d */

    /* Block size mixing */
    size_t            normal_bs;         /* -s (default 128 KiB) */
    size_t            small_bs;          /* -S (default 4 KiB) */
    size_t            large_bs;          /* 1 MiB */
    int               small_pct;         /* -r % */
    int               large_pct;         /* -L % */

    /* Probabilistic decision tree weights */
    int               hot_pct;           /* -H % */
    uint64_t          hot_mb;            /* -z MiB */
    int               erase_pct;         /* -E % */
    uint64_t          erase_mb;          /* -e MiB */
    int               burst_pct;         /* -B % */
    int               burst_len;         /* -b count */
    int               waw_pct;           /* -W % */
    int               overlay_pct;       /* -O % */
    bool              seq_walk;          /* -F */
    int               trim_pct;          /* -D % */
    uint64_t          misalign_bytes;    /* -m bytes */
    uint64_t          wait_max_us;       /* -w max_us */
    int               read_pct;          /* Read mix % (0 default, 30 in HURRICANE, 50 in seq_walk) */

    /* Data pattern & verification */
    nvme_pattern_t    pattern;           /* -X 0..3 */
    bool              verify;            /* -V */

    /* Adaptive & Endurance modes */
    bool              adaptive;          /* -A */
    bool              endurance;         /* --endurance */
    uint32_t          stress_soak_sec;   /* --stress-soak (seconds in fast-sim, minutes*60 otherwise) */
    int               walk_passes;       /* --walk-passes */
    int               nvme_resets;       /* --nvme-resets */
    int               pcie_resets;       /* --pcie-resets */
    int               sweep_passes;      /* --sweep-passes */

    /* Thresholds & flags */
    uint64_t          lat_limit_us;      /* --lat-limit-us */
    nvme_io_mode_t    io_mode;           /* IO_MODE_BLOCK or IO_MODE_CDB */
    bool              no_tune;           /* --no-tune */
    bool              fast_sim;          /* --fast-sim */
    bool              inject_corrupt_test;
    char              json_out[512];
    bool              quiet;
} storm_config_t;

/* Pre-flight vs Post-precon Benchmark Metrics */
typedef struct {
    double seq_write_bw_mib_s;
    double seq_read_bw_mib_s;
    double rand_4k_write_iops;
    double rand_4k_read_iops;
    double degrad_seq_write_pct;
    double degrad_rand_write_pct;
} storm_preflight_t;

/* Per-Phase Summary (for 6-phase Endurance & Adaptive stages) */
typedef struct {
    char     name[48];
    double   elapsed_sec;
    double   iops;
    double   bw_mib_s;
    double   p99_us;
    double   p999_us;
    uint64_t verified;
    uint64_t errors;
} storm_phase_metric_t;

/* Aggregate NVMe Storm Results */
typedef struct {
    bool                 passed;
    double               elapsed_sec;
    uint64_t             total_read_ios;
    uint64_t             total_write_ios;
    uint64_t             total_trim_ios;
    uint64_t             total_bytes_read;
    uint64_t             total_bytes_written;
    double               total_iops;
    double               total_bw_mib_s;
    int                  peak_qd_per_thread;
    int                  highest_stage_reached;

    /* Decision tree execution counters */
    uint64_t             random_ios;
    uint64_t             hot_zone_ios;
    uint64_t             erase_straddle_ios;
    uint64_t             burst_ios;
    uint64_t             waw_ios;
    uint64_t             overlay_ios;
    uint64_t             seq_walk_ios;
    uint64_t             small_bs_ios;
    uint64_t             normal_bs_ios;
    uint64_t             large_bs_ios;
    uint64_t             cdb_cmds_issued;

    /* 4 Anomaly Categories */
    uint64_t             lat_violations;
    uint64_t             reset_lat_exc;
    uint64_t             io_errors;
    uint64_t             reset_io_errors;

    /* Integrity Counters */
    uint64_t             verified_blocks;
    uint64_t             miscompare_count;
    uint64_t             stale_count;
    uint64_t             misdirect_count;

    /* Reset telemetry */
    uint64_t             nvme_resets_done;
    uint64_t             pcie_resets_done;
    double               avg_reset_recovery_ms;
    double               max_reset_recovery_ms;

    nvme_lat_summary_t   write_lat;
    nvme_lat_summary_t   read_lat;
    storm_preflight_t    preflight_fresh;
    storm_preflight_t    preflight_post_precon;

    int                  num_phases;
    storm_phase_metric_t phases[12];
    char                 first_error_detail[256];
} storm_results_t;

void        storm_default_config(storm_config_t *cfg);
const char *storm_stage_name(storm_stage_t stage);
int         storm_run(const storm_config_t *cfg, storm_results_t *results_out);
int         storm_write_json_report(const char *path, const storm_config_t *cfg,
                                    const storm_results_t *res);

#ifdef __cplusplus
}
#endif

#endif /* STORM_ENGINE_H */

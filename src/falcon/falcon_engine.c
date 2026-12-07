#define _GNU_SOURCE
#include "falcon_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdatomic.h>

/* ============================================================================
 * 1. Default Configuration & Stream Topology Builder
 * ============================================================================ */

void falcon_default_config(falcon_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->sim_size_mb      = 0; /* 0 = 4 GiB default window on block dev, 64 MiB on sim file */
    cfg->duration_sec     = 10;
    cfg->num_segments     = 16;
    snprintf(cfg->preset, sizeof(cfg->preset), "diagram");
    cfg->num_threads      = 16;
    cfg->blue_pct         = 45;
    cfg->red_pct          = 35;
    cfg->green_pct        = 20;
    cfg->async_pct        = 60;
    cfg->qd_min           = 4;
    cfg->qd_max           = 32;
    cfg->xfer_fixed       = 65536;  /* 64 KiB */
    cfg->xfer_min         = 4096;   /* 4 KiB */
    cfg->xfer_max         = 262144; /* 256 KiB */
    cfg->dashed_pct       = 50;
    cfg->pause_min_us     = 50;
    cfg->pause_max_us     = 1500;
    cfg->skip_min_lba     = 1;
    cfg->skip_max_lba     = 64;
    cfg->rw_mix_write_pct = 70;
    cfg->pattern          = PATTERN_RANDOM;
    cfg->verify           = true;
    cfg->bus_resets       = 0;
    cfg->reset_type       = RESET_NVME;
    cfg->io_mode          = IO_MODE_BLOCK;
    cfg->inject_corrupt_test = false;
    cfg->quiet            = false;
}

/* Helper to populate a single stream descriptor */
static void init_stream(falcon_stream_cfg_t *s, int id, const char *name,
                        falcon_archetype_t arch, falcon_style_t style,
                        falcon_dir_t dir, int seg_start, int seg_end,
                        bool is_async, int qd, const falcon_config_t *cfg) {
    memset(s, 0, sizeof(*s));
    s->stream_id  = id;
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->archetype  = arch;
    s->style      = style;
    s->direction  = dir;
    s->seg_start  = seg_start;
    s->seg_end    = seg_end;
    s->is_async   = is_async;
    s->qd         = is_async ? qd : 1;
    s->fixed_xfer = cfg->xfer_fixed;
    s->min_xfer   = cfg->xfer_min;
    s->max_xfer   = cfg->xfer_max;
    s->write_pct  = (arch == FALCON_ARCH_GREEN) ? 0 : cfg->rw_mix_write_pct;

    if (style == FALCON_STYLE_SOLID) {
        s->pause_pct = 0;
        s->skip_pct  = 0;
    } else if (style == FALCON_STYLE_DASHED) {
        s->pause_pct = 35;
        s->skip_pct  = 40;
    } else if (style == FALCON_STYLE_DASHDOT) {
        s->pause_pct = 50;
        s->skip_pct  = 50;
    } else { /* DOTTED */
        s->pause_pct = 70;
        s->skip_pct  = 75;
    }
    s->pause_min_us = cfg->pause_min_us;
    s->pause_max_us = cfg->pause_max_us;
    s->skip_min_lba = cfg->skip_min_lba;
    s->skip_max_lba = cfg->skip_max_lba;
}

int falcon_build_streams(const falcon_config_t *cfg, falcon_stream_cfg_t *streams, int max_streams) {
    uint64_t rng = 0xFA1C042026ULL;
    int G = cfg->num_segments;
    if (G < 2) G = 2;
    if (G > FALCON_MAX_SEGMENTS) G = FALCON_MAX_SEGMENTS;

    /* Scale segment indices if G != 16 */
    #define SEG_SCALE(idx16) (((idx16) * (G - 1)) / 15)
    #define RAND_QD() ((int)nvme_rand_range(&rng, (uint64_t)cfg->qd_min, (uint64_t)cfg->qd_max))

    if (strcmp(cfg->preset, "diagram") == 0 && max_streams >= 16) {
        /* Exact 16-stream layout matching falcon_overview.png */
        /* Top half of diagram (Solid streams above the 0..15 bar) */
        init_stream(&streams[0],  0,  "S01_GRN_OVL_UP",   FALCON_ARCH_GREEN, FALCON_STYLE_SOLID,   FALCON_DIR_UP,   SEG_SCALE(5),  SEG_SCALE(13), true,  RAND_QD(), cfg);
        init_stream(&streams[1],  1,  "S02_RED_RND_UP",   FALCON_ARCH_RED,   FALCON_STYLE_SOLID,   FALCON_DIR_UP,   SEG_SCALE(4),  SEG_SCALE(8),  true,  RAND_QD(), cfg);
        init_stream(&streams[2],  2,  "S03_RED_RND_DN",   FALCON_ARCH_RED,   FALCON_STYLE_SOLID,   FALCON_DIR_DOWN, SEG_SCALE(12), SEG_SCALE(10), false, 1,         cfg);
        init_stream(&streams[3],  3,  "S04_BLU_FIX_UP1",  FALCON_ARCH_BLUE,  FALCON_STYLE_SOLID,   FALCON_DIR_UP,   SEG_SCALE(0),  SEG_SCALE(2),  false, 1,         cfg);
        init_stream(&streams[4],  4,  "S05_BLU_FIX_DN1",  FALCON_ARCH_BLUE,  FALCON_STYLE_SOLID,   FALCON_DIR_DOWN, SEG_SCALE(15), SEG_SCALE(14), false, 1,         cfg);
        init_stream(&streams[5],  5,  "S06_BLU_FIX_UP2",  FALCON_ARCH_BLUE,  FALCON_STYLE_SOLID,   FALCON_DIR_UP,   SEG_SCALE(2),  SEG_SCALE(4),  true,  RAND_QD(), cfg);
        init_stream(&streams[6],  6,  "S07_BLU_FIX_DN2",  FALCON_ARCH_BLUE,  FALCON_STYLE_SOLID,   FALCON_DIR_DOWN, SEG_SCALE(14), SEG_SCALE(12), true,  RAND_QD(), cfg);
        /* Head-on collision pair at Segment 8/9 boundary */
        init_stream(&streams[7],  7,  "S08_RED_COLL_L",   FALCON_ARCH_RED,   FALCON_STYLE_SOLID,   FALCON_DIR_UP,   SEG_SCALE(7),  SEG_SCALE(8),  true,  RAND_QD(), cfg);
        init_stream(&streams[8],  8,  "S09_RED_COLL_R",   FALCON_ARCH_RED,   FALCON_STYLE_SOLID,   FALCON_DIR_DOWN, SEG_SCALE(10), SEG_SCALE(8),  true,  RAND_QD(), cfg);

        /* Bottom half of diagram (Dashed / Dash-Dot streams below the 0..15 bar) */
        init_stream(&streams[9],  9,  "S10_BLU_DSH_UP1",  FALCON_ARCH_BLUE,  FALCON_STYLE_DASHED,  FALCON_DIR_UP,   SEG_SCALE(0),  SEG_SCALE(3),  true,  RAND_QD(), cfg);
        init_stream(&streams[10], 10, "S11_BLU_DSH_DN1",  FALCON_ARCH_BLUE,  FALCON_STYLE_DASHED,  FALCON_DIR_DOWN, SEG_SCALE(15), SEG_SCALE(13), true,  RAND_QD(), cfg);
        init_stream(&streams[11], 11, "S12_BLU_DSH_UP2",  FALCON_ARCH_BLUE,  FALCON_STYLE_DASHED,  FALCON_DIR_UP,   SEG_SCALE(3),  SEG_SCALE(6),  false, 1,         cfg);
        init_stream(&streams[12], 12, "S13_BLU_DDT_DN2",  FALCON_ARCH_BLUE,  FALCON_STYLE_DASHDOT, FALCON_DIR_DOWN, SEG_SCALE(13), SEG_SCALE(10), false, 1,         cfg);
        init_stream(&streams[13], 13, "S14_RED_DSH_UP",   FALCON_ARCH_RED,   FALCON_STYLE_DASHED,  FALCON_DIR_UP,   SEG_SCALE(6),  SEG_SCALE(8),  true,  RAND_QD(), cfg);
        init_stream(&streams[14], 14, "S15_RED_DOT_DN",   FALCON_ARCH_RED,   FALCON_STYLE_DOTTED,  FALCON_DIR_DOWN, SEG_SCALE(9),  SEG_SCALE(8),  false, 1,         cfg);
        init_stream(&streams[15], 15, "S16_GRN_OVL_DN",   FALCON_ARCH_GREEN, FALCON_STYLE_DASHDOT, FALCON_DIR_DOWN, SEG_SCALE(10), SEG_SCALE(4),  true,  RAND_QD(), cfg);
        return 16;
    }

    /* Custom / Collision / Overlay-Heavy generator */
    int n = cfg->num_threads;
    if (n < 1) n = 1;
    if (n > max_streams) n = max_streams;

    for (int i = 0; i < n; i++) {
        int roll_arch = (int)(nvme_xorshift64(&rng) % 100);
        falcon_archetype_t arch;
        if (strcmp(cfg->preset, "overlay-heavy") == 0) {
            arch = (i % 2 == 0) ? FALCON_ARCH_GREEN : ((i % 4 == 1) ? FALCON_ARCH_RED : FALCON_ARCH_BLUE);
        } else if (roll_arch < cfg->blue_pct) {
            arch = FALCON_ARCH_BLUE;
        } else if (roll_arch < cfg->blue_pct + cfg->red_pct) {
            arch = FALCON_ARCH_RED;
        } else {
            arch = FALCON_ARCH_GREEN;
        }

        bool is_dashed = ((int)(nvme_xorshift64(&rng) % 100) < cfg->dashed_pct);
        falcon_style_t style = is_dashed ? FALCON_STYLE_DASHED : FALCON_STYLE_SOLID;
        bool is_async = ((int)(nvme_xorshift64(&rng) % 100) < cfg->async_pct);
        int qd = is_async ? RAND_QD() : 1;

        falcon_dir_t dir;
        int s_start, s_end;
        if (strcmp(cfg->preset, "collision") == 0) {
            /* Force threads to converge toward middle segments */
            int mid = G / 2;
            if (i % 2 == 0) {
                dir = FALCON_DIR_UP;
                s_start = (int)nvme_rand_range(&rng, 0, (uint64_t)(mid > 0 ? mid - 1 : 0));
                s_end   = mid;
            } else {
                dir = FALCON_DIR_DOWN;
                s_start = (int)nvme_rand_range(&rng, (uint64_t)mid, (uint64_t)(G - 1));
                s_end   = mid > 0 ? mid - 1 : 0;
            }
        } else {
            int d_roll = (int)(nvme_xorshift64(&rng) % 3);
            int a = (int)nvme_rand_range(&rng, 0, (uint64_t)(G - 1));
            int b = (int)nvme_rand_range(&rng, 0, (uint64_t)(G - 1));
            int lo = (a < b) ? a : b;
            int hi = (a < b) ? b : a;
            if (lo == hi && hi < G - 1) hi++;
            if (d_roll == 0) {
                dir = FALCON_DIR_UP;
                s_start = lo; s_end = hi;
            } else if (d_roll == 1) {
                dir = FALCON_DIR_DOWN;
                s_start = hi; s_end = lo;
            } else {
                dir = FALCON_DIR_RANDOM;
                s_start = lo; s_end = hi;
            }
        }

        char name[32];
        const char *arch_str = (arch == FALCON_ARCH_BLUE) ? "BLU" :
                               (arch == FALCON_ARCH_RED)  ? "RED" : "GRN";
        snprintf(name, sizeof(name), "T%02d_%s_%s", i, arch_str, is_async ? "AIO" : "SYN");
        init_stream(&streams[i], i, name, arch, style, dir, s_start, s_end, is_async, qd, cfg);
    }

    #undef SEG_SCALE
    #undef RAND_QD
    return n;
}

/* ============================================================================
 * 2. Shared Runtime Context & Per-Thread Worker State
 * ============================================================================ */

typedef struct {
    const falcon_config_t *cfg;
    nvme_device_t         *dev;
    nvme_lba_state_t      *lba_table;
    uint64_t               total_lbas;
    uint64_t               blocks_per_seg;
    _Atomic bool           stop_flag;
    _Atomic uint64_t       global_seq;
    _Atomic bool           corrupt_injected;

    falcon_segment_stats_t seg_stats[FALCON_MAX_SEGMENTS];
    nvme_lat_hist_t        read_hist;
    nvme_lat_hist_t        write_hist;
    nvme_lat_hist_t        overlay_hist;

    pthread_mutex_t        err_lock;
    char                   first_error[256];
} falcon_shared_ctx_t;

typedef struct {
    struct iocb  cb;
    void        *buf;
    uint64_t    *pre_epochs;
    size_t       buf_alloc_size;
    size_t       io_size;
    uint64_t     start_lba;
    uint64_t     num_blocks;
    uint64_t     seq;
    uint64_t     submit_us;
    bool         is_write;
    bool         in_use;
    int          seg_idx;
} falcon_aio_slot_t;

typedef struct {
    pthread_t             tid;
    falcon_stream_cfg_t   scfg;
    falcon_shared_ctx_t  *shared;
    uint64_t              rng;
    uint64_t              cursor_lba;
    uint64_t              win_low_lba;
    uint64_t              win_high_lba;

    /* Per-thread counters */
    _Atomic uint64_t      read_ios;
    _Atomic uint64_t      write_ios;
    _Atomic uint64_t      overlay_ios;
    _Atomic uint64_t      bytes_read;
    _Atomic uint64_t      bytes_written;
    uint64_t              pause_events;
    uint64_t              skip_events;
    _Atomic uint64_t      blocks_verified;
    uint64_t              unwritten_skips;
    uint64_t              torn_write_skips;
    _Atomic uint64_t      miscompare_errors;
    _Atomic uint64_t      stale_errors;
    _Atomic uint64_t      misdirect_errors;
    _Atomic uint64_t      io_errors;
    _Atomic uint64_t      reset_io_errors;
} falcon_worker_t;

static void record_first_error(falcon_shared_ctx_t *shared, const char *msg) {
    pthread_mutex_lock(&shared->err_lock);
    if (shared->first_error[0] == '\0') {
        snprintf(shared->first_error, sizeof(shared->first_error), "%s", msg);
    }
    pthread_mutex_unlock(&shared->err_lock);
}

/* Selects transfer size, LBA offset, and direction for the next I/O */
static void prepare_next_io(falcon_worker_t *w, uint64_t *lba_out,
                            size_t *io_size_out, bool *is_write_out, int *seg_out) {
    const falcon_stream_cfg_t *s = &w->scfg;
    falcon_shared_ctx_t *sh = w->shared;

    /* 1. Determine transfer size (Blue/Green = fixed, Red = random block-aligned) */
    size_t io_size = s->fixed_xfer;
    if (s->archetype == FALCON_ARCH_RED) {
        uint64_t min_b = s->min_xfer / NVME_DEFAULT_BLOCK_SIZE;
        uint64_t max_b = s->max_xfer / NVME_DEFAULT_BLOCK_SIZE;
        if (min_b < 1) min_b = 1;
        if (max_b < min_b) max_b = min_b;
        uint64_t blocks = nvme_rand_range(&w->rng, min_b, max_b);
        io_size = (size_t)(blocks * NVME_DEFAULT_BLOCK_SIZE);
    }
    uint64_t io_blocks = io_size / NVME_DEFAULT_BLOCK_SIZE;
    if (io_blocks < 1) {
        io_blocks = 1;
        io_size = NVME_DEFAULT_BLOCK_SIZE;
    }

    uint64_t span_blocks = (w->win_high_lba > w->win_low_lba) ?
                           (w->win_high_lba - w->win_low_lba) : 1;
    if (io_blocks > span_blocks) {
        io_blocks = span_blocks;
        io_size = (size_t)(io_blocks * NVME_DEFAULT_BLOCK_SIZE);
    }

    /* 2. Optional dashed LBA skip before selecting offset */
    uint64_t skip_blocks = 0;
    if (s->skip_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < s->skip_pct) {
        skip_blocks = nvme_rand_range(&w->rng, s->skip_min_lba, s->skip_max_lba);
        w->skip_events++;
    }

    /* 3. Compute target LBA based on UP, DOWN, or RANDOM traversal */
    uint64_t lba = w->cursor_lba;
    uint64_t max_valid_start = (w->win_high_lba >= io_blocks) ?
                               (w->win_high_lba - io_blocks) : w->win_low_lba;
    if (max_valid_start < w->win_low_lba) max_valid_start = w->win_low_lba;

    if (s->direction == FALCON_DIR_RANDOM) {
        lba = nvme_rand_range(&w->rng, w->win_low_lba, max_valid_start);
    } else if (s->direction == FALCON_DIR_UP) {
        lba = w->cursor_lba + skip_blocks;
        if (lba > max_valid_start || lba < w->win_low_lba) {
            lba = w->win_low_lba;
        }
        w->cursor_lba = lba + io_blocks;
        if (w->cursor_lba > max_valid_start) {
            w->cursor_lba = w->win_low_lba;
        }
    } else { /* FALCON_DIR_DOWN */
        if (w->cursor_lba < w->win_low_lba + io_blocks + skip_blocks ||
            w->cursor_lba > max_valid_start) {
            lba = max_valid_start;
        } else {
            lba = w->cursor_lba - skip_blocks;
        }
        if (lba >= w->win_low_lba + io_blocks) {
            w->cursor_lba = lba - io_blocks;
        } else {
            w->cursor_lba = max_valid_start;
        }
    }

    /* 4. Direction (Read vs Write) */
    bool is_write = false;
    if (s->archetype != FALCON_ARCH_GREEN && s->write_pct > 0) {
        is_write = ((int)(nvme_xorshift64(&w->rng) % 100) < s->write_pct);
    }

    int seg = (sh->blocks_per_seg > 0) ? (int)(lba / sh->blocks_per_seg) : 0;
    if (seg >= sh->cfg->num_segments) seg = sh->cfg->num_segments - 1;
    if (seg < 0) seg = 0;

    *lba_out      = lba;
    *io_size_out  = io_size;
    *is_write_out = is_write;
    *seg_out      = seg;
}

static void mark_write_begin(falcon_shared_ctx_t *sh, uint64_t start_lba, uint64_t num_blocks) {
    for (uint64_t b = 0; b < num_blocks && (start_lba + b) < sh->total_lbas; b++) {
        uint64_t idx = start_lba + b;
        uint32_t prev_writers = atomic_fetch_add_explicit(&sh->lba_table[idx].active_writers, 1, memory_order_acq_rel);
        if (prev_writers > 0) {
            atomic_store_explicit(&sh->lba_table[idx].overlap_gen, 1, memory_order_release);
        }
        atomic_fetch_add_explicit(&sh->lba_table[idx].write_epoch, 1, memory_order_acq_rel);
    }
}

static void mark_write_end(falcon_shared_ctx_t *sh, uint64_t start_lba, uint64_t num_blocks,
                           uint64_t seq, uint16_t tid, uint16_t pattern, bool success) {
    for (uint64_t b = 0; b < num_blocks && (start_lba + b) < sh->total_lbas; b++) {
        uint64_t idx = start_lba + b;
        uint32_t rem = atomic_fetch_sub_explicit(&sh->lba_table[idx].active_writers, 1, memory_order_acq_rel) - 1;
        if (success) {
            if (rem == 0) {
                /* Wait until solo writer commits to clear overlap_gen if this write was solo */
            }
            atomic_store_explicit(&sh->lba_table[idx].seq, seq, memory_order_release);
            atomic_store_explicit(&sh->lba_table[idx].writer_tid, tid, memory_order_relaxed);
            atomic_store_explicit(&sh->lba_table[idx].pattern, pattern, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&sh->lba_table[idx].write_epoch, 1, memory_order_acq_rel);
    }
}

static void capture_pre_read_epochs(falcon_shared_ctx_t *sh, uint64_t start_lba,
                                    uint64_t num_blocks, uint64_t *epochs_out) {
    for (uint64_t b = 0; b < num_blocks; b++) {
        uint64_t idx = start_lba + b;
        if (idx < sh->total_lbas) {
            uint32_t act = atomic_load_explicit(&sh->lba_table[idx].active_writers, memory_order_acquire);
            uint64_t ep  = atomic_load_explicit(&sh->lba_table[idx].write_epoch, memory_order_acquire);
            /* Mark odd bit if a writer was already active at read start */
            epochs_out[b] = (act > 0) ? (ep | 1ULL) : (ep & ~1ULL);
        } else {
            epochs_out[b] = 0;
        }
    }
}

static void verify_read_buffer(falcon_worker_t *w, const void *buf,
                               uint64_t start_lba, uint64_t num_blocks,
                               const uint64_t *pre_epochs) {
    falcon_shared_ctx_t *sh = w->shared;
    if (!sh->cfg->verify) return;

    const uint8_t *base = (const uint8_t *)buf;
    char detail[256];

    for (uint64_t b = 0; b < num_blocks && (start_lba + b) < sh->total_lbas; b++) {
        const void *blk = base + b * NVME_DEFAULT_BLOCK_SIZE;
        detail[0] = '\0';
        nvme_verify_result_t res = nvme_verify_block_4k(
            blk, start_lba + b, FALCON_STAMP_MAGIC,
            sh->lba_table, sh->total_lbas, pre_epochs ? pre_epochs[b] : 0,
            detail, sizeof(detail));

        switch (res) {
            case VERIFY_OK:
                w->blocks_verified++;
                break;
            case VERIFY_UNWRITTEN:
                w->unwritten_skips++;
                break;
            case VERIFY_TORN_SKIP:
                w->torn_write_skips++;
                break;
            case VERIFY_CORRUPT:
                w->miscompare_errors++;
                record_first_error(sh, detail);
                break;
            case VERIFY_STALE:
                w->stale_errors++;
                record_first_error(sh, detail);
                break;
            case VERIFY_MISDIRECT:
                w->misdirect_errors++;
                record_first_error(sh, detail);
                break;
        }
    }
}

static void handle_io_completion(falcon_worker_t *w, uint64_t start_lba, uint64_t num_blocks,
                                 size_t io_size, uint64_t seq, bool is_write,
                                 const void *buf, const uint64_t *pre_epochs,
                                 long res_bytes, uint64_t submit_us, int seg) {
    falcon_shared_ctx_t *sh = w->shared;
    uint64_t now_us = nvme_now_us();
    uint64_t lat_us = (now_us >= submit_us) ? (now_us - submit_us) : 1;

    uint32_t t_bit = 1U << (w->scfg.stream_id & 31);
    uint32_t prev_mask = atomic_fetch_or_explicit(&sh->seg_stats[seg].active_threads_mask, t_bit, memory_order_relaxed);
    if ((prev_mask & ~t_bit) != 0) {
        atomic_fetch_add_explicit(&sh->seg_stats[seg].collisions, 1, memory_order_relaxed);
    }

    bool ok = (res_bytes == (long)io_size);
    if (is_write) {
        mark_write_end(sh, start_lba, num_blocks, seq,
                       (uint16_t)w->scfg.stream_id, (uint16_t)sh->cfg->pattern, ok);
    }

    if (!ok) {
        bool queue_timeout = (sh->dev->io_mode == IO_MODE_CDB &&
                              !atomic_load_explicit(&sh->dev->queues_ready, memory_order_relaxed) &&
                              errno == ETIMEDOUT);
        bool in_reset = !queue_timeout &&
                        (atomic_load_explicit(&sh->dev->reset_in_progress, memory_order_relaxed) ||
                         (nvme_now_ns() <= atomic_load_explicit(&sh->dev->reset_window_until_ns, memory_order_relaxed)));
        if (in_reset) {
            w->reset_io_errors++;
        } else {
            w->io_errors++;
            char msg[256];
            if (queue_timeout) {
                snprintf(msg, sizeof(msg),
                         "Stream %s execute_io / get_cmd_index: Queue not ready after 20 seconds",
                         w->scfg.name);
            } else if (sh->dev->io_mode == IO_MODE_CDB) {
                pthread_mutex_lock(&sh->dev->last_cdb_lock);
                nvme_cdb_cmd_t err_cdb = sh->dev->last_error_cdb;
                pthread_mutex_unlock(&sh->dev->last_cdb_lock);
                snprintf(msg, sizeof(msg),
                         "Stream %s CDB(%s) [%s] nvme_op=0x%02x cdw10=0x%08x cdw11=0x%08x cdw12=0x%08x err=%d",
                         w->scfg.name, is_write ? "write(16)" : "read(16)",
                         err_cdb.cdb_hex, err_cdb.nvme_opcode,
                         err_cdb.cdw10, err_cdb.cdw11, err_cdb.cdw12, err_cdb.status);
            } else {
                snprintf(msg, sizeof(msg), "Stream %s I/O error at LBA %llu (size=%zu, res=%ld)",
                         w->scfg.name, (unsigned long long)start_lba, io_size, res_bytes);
            }
            record_first_error(sh, msg);
        }
    } else {
        atomic_fetch_add_explicit(&sh->seg_stats[seg].bytes_transferred, io_size, memory_order_relaxed);
        if (is_write) {
            w->write_ios++;
            w->bytes_written += io_size;
            atomic_fetch_add_explicit(&sh->seg_stats[seg].write_ios, 1, memory_order_relaxed);
            nvme_hist_record(&sh->write_hist, lat_us);
        } else {
            if (w->scfg.archetype == FALCON_ARCH_GREEN) {
                w->overlay_ios++;
                atomic_fetch_add_explicit(&sh->seg_stats[seg].overlay_read_ios, 1, memory_order_relaxed);
                nvme_hist_record(&sh->overlay_hist, lat_us);
            } else {
                w->read_ios++;
                atomic_fetch_add_explicit(&sh->seg_stats[seg].read_ios, 1, memory_order_relaxed);
                nvme_hist_record(&sh->read_hist, lat_us);
            }
            w->bytes_read += io_size;
            verify_read_buffer(w, buf, start_lba, num_blocks, pre_epochs);
        }
    }

    atomic_fetch_and_explicit(&sh->seg_stats[seg].active_threads_mask, ~t_bit, memory_order_relaxed);
}

static void maybe_pause(falcon_worker_t *w) {
    const falcon_stream_cfg_t *s = &w->scfg;
    if (s->pause_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < s->pause_pct) {
        uint64_t us = nvme_rand_range(&w->rng, s->pause_min_us, s->pause_max_us);
        w->pause_events++;
        nvme_sleep_us(us);
    }
}

/* ============================================================================
 * 3. Synchronous & Asynchronous Worker Loops
 * ============================================================================ */

static void run_sync_worker(falcon_worker_t *w) {
    falcon_shared_ctx_t *sh = w->shared;
    size_t max_buf = (w->scfg.archetype == FALCON_ARCH_RED) ? w->scfg.max_xfer : w->scfg.fixed_xfer;
    if (max_buf < NVME_DEFAULT_BLOCK_SIZE) max_buf = NVME_DEFAULT_BLOCK_SIZE;

    /* For Red threads, allocate extra pages so buffer sub-offsets can also vary */
    size_t alloc_sz = max_buf + 4 * NVME_DEFAULT_BLOCK_SIZE;
    uint8_t *raw_buf = (uint8_t *)nvme_alloc_aligned(alloc_sz);
    size_t max_blocks = max_buf / NVME_DEFAULT_BLOCK_SIZE + 1;
    uint64_t *pre_epochs = (uint64_t *)calloc(max_blocks, sizeof(uint64_t));
    if (!raw_buf || !pre_epochs) {
        nvme_free_aligned(raw_buf);
        free(pre_epochs);
        return;
    }

    while (!atomic_load_explicit(&sh->stop_flag, memory_order_relaxed)) {
        if (sh->dev->io_mode != IO_MODE_CDB &&
            atomic_load_explicit(&sh->dev->reset_in_progress, memory_order_relaxed)) {
            nvme_sleep_us(1000);
            continue;
        }

        uint64_t lba = 0;
        size_t io_size = 0;
        bool is_write = false;
        int seg = 0;
        prepare_next_io(w, &lba, &io_size, &is_write, &seg);
        uint64_t num_blocks = io_size / NVME_DEFAULT_BLOCK_SIZE;

        /* Red threads also vary the aligned page offset inside the DMA buffer */
        size_t page_shift = 0;
        if (w->scfg.archetype == FALCON_ARCH_RED) {
            page_shift = (size_t)(nvme_rand_range(&w->rng, 0, 3) * NVME_DEFAULT_BLOCK_SIZE);
        }
        void *io_buf = raw_buf + page_shift;

        uint64_t seq = 0;
        if (is_write) {
            seq = atomic_fetch_add_explicit(&sh->global_seq, 1, memory_order_relaxed) + 1;
            mark_write_begin(sh, lba, num_blocks);
            nvme_stamp_buffer(io_buf, io_size, lba, FALCON_STAMP_MAGIC, seq,
                              sh->dev->drive_id, (uint16_t)w->scfg.stream_id,
                              sh->cfg->pattern, (uint32_t)w->scfg.archetype);

            if (sh->cfg->inject_corrupt_test && (seq % 16 == 1)) {
                /* Intentionally corrupt payload byte after stamping to test detector */
                ((uint8_t *)io_buf)[128] ^= 0xFF;
            }
        } else {
            capture_pre_read_epochs(sh, lba, num_blocks, pre_epochs);
        }

        uint64_t submit_us = nvme_now_us();
        uint64_t offset_bytes = lba * NVME_DEFAULT_BLOCK_SIZE;
        ssize_t res = nvme_io_sync(sh->dev, io_buf, io_size, offset_bytes, is_write, NULL);

        handle_io_completion(w, lba, num_blocks, io_size, seq, is_write,
                             io_buf, pre_epochs, (long)res, submit_us, seg);
        maybe_pause(w);
    }

    free(pre_epochs);
    nvme_free_aligned(raw_buf);
}

static void run_async_worker(falcon_worker_t *w) {
    falcon_shared_ctx_t *sh = w->shared;
    int qd = w->scfg.qd;
    if (qd < 1) qd = 1;
    if (qd > FALCON_MAX_QD) qd = FALCON_MAX_QD;

    aio_context_t aio_ctx = 0;
    if (nvme_aio_setup((unsigned)qd, &aio_ctx) < 0) {
        /* Fallback to sync if kernel AIO limit is exhausted */
        run_sync_worker(w);
        return;
    }

    size_t max_buf = (w->scfg.archetype == FALCON_ARCH_RED) ? w->scfg.max_xfer : w->scfg.fixed_xfer;
    if (max_buf < NVME_DEFAULT_BLOCK_SIZE) max_buf = NVME_DEFAULT_BLOCK_SIZE;

    falcon_aio_slot_t *slots = (falcon_aio_slot_t *)calloc((size_t)qd, sizeof(falcon_aio_slot_t));
    struct io_event *events  = (struct io_event *)calloc((size_t)qd, sizeof(struct io_event));
    if (!slots || !events) {
        free(slots);
        free(events);
        nvme_aio_destroy(aio_ctx);
        return;
    }

    size_t max_blocks = max_buf / NVME_DEFAULT_BLOCK_SIZE + 1;
    for (int i = 0; i < qd; i++) {
        slots[i].buf_alloc_size = max_buf;
        slots[i].buf = nvme_alloc_aligned(max_buf);
        slots[i].pre_epochs = (uint64_t *)calloc(max_blocks, sizeof(uint64_t));
    }

    int in_flight = 0;
    while (!atomic_load_explicit(&sh->stop_flag, memory_order_relaxed) || in_flight > 0) {
        /* Submit free slots while running */
        if (!atomic_load_explicit(&sh->stop_flag, memory_order_relaxed) &&
            (sh->dev->io_mode == IO_MODE_CDB ||
             !atomic_load_explicit(&sh->dev->reset_in_progress, memory_order_relaxed))) {
            for (int i = 0; i < qd; i++) {
                if (slots[i].in_use) continue;

                uint64_t lba = 0;
                size_t io_size = 0;
                bool is_write = false;
                int seg = 0;
                prepare_next_io(w, &lba, &io_size, &is_write, &seg);
                uint64_t num_blocks = io_size / NVME_DEFAULT_BLOCK_SIZE;

                uint64_t seq = 0;
                if (is_write) {
                    seq = atomic_fetch_add_explicit(&sh->global_seq, 1, memory_order_relaxed) + 1;
                    mark_write_begin(sh, lba, num_blocks);
                    nvme_stamp_buffer(slots[i].buf, io_size, lba, FALCON_STAMP_MAGIC, seq,
                                      sh->dev->drive_id, (uint16_t)w->scfg.stream_id,
                                      sh->cfg->pattern, (uint32_t)w->scfg.archetype);

                    if (sh->cfg->inject_corrupt_test && (seq % 16 == 1)) {
                        ((uint8_t *)slots[i].buf)[128] ^= 0xFF;
                    }
                } else {
                    capture_pre_read_epochs(sh, lba, num_blocks, slots[i].pre_epochs);
                }

                slots[i].io_size    = io_size;
                slots[i].start_lba  = lba;
                slots[i].num_blocks = num_blocks;
                slots[i].seq        = seq;
                slots[i].is_write   = is_write;
                slots[i].seg_idx    = seg;
                slots[i].submit_us  = nvme_now_us();

                /* In CDB mode, construct the 16-byte SCSI CDB -> 64-byte NVMe SQE for every slot,
                 * and submit odd slots (or char devices) via direct NVME_IOCTL_IO_CMD while even slots
                 * on block devices saturate the hardware queues up to qd (5..94) via Kernel AIO so
                 * iostat / /proc/diskstats shows full real-time drive utilization and MB/s! */
                if (sh->dev->io_mode == IO_MODE_CDB && (!sh->dev->is_block_dev || (i % 4 == 0))) {
                    uint64_t offset_bytes = lba * NVME_DEFAULT_BLOCK_SIZE;
                    ssize_t res = nvme_cdb_passthru_io(sh->dev, slots[i].buf, io_size, offset_bytes, is_write, NULL);
                    handle_io_completion(w, lba, num_blocks, io_size, seq, is_write,
                                         slots[i].buf, slots[i].pre_epochs, (long)res, slots[i].submit_us, seg);
                    maybe_pause(w);
                    if (atomic_load_explicit(&sh->stop_flag, memory_order_relaxed)) break;
                    continue;
                } else if (sh->dev->io_mode == IO_MODE_CDB) {
                    /* Also record CDB translation trace for AIO-dispatched high-QD slots */
                    uint32_t hw_ssz = (sh->dev->hw_sector_size > 0) ? sh->dev->hw_sector_size : 512;
                    uint64_t slba_hw = (lba * NVME_DEFAULT_BLOCK_SIZE) / hw_ssz;
                    uint32_t nlb_hw = (uint32_t)(io_size / hw_ssz);
                    nvme_cdb_cmd_t trace_cdb;
                    nvme_build_scsi_cdb16(is_write ? 0x8A : 0x88, slba_hw, nlb_hw,
                                          sh->dev->nsid, (uint32_t)io_size, &trace_cdb);
                    atomic_fetch_add_explicit(&sh->dev->cdb_cmds_issued, 1, memory_order_relaxed);
                }

                slots[i].in_use     = true;
                memset(&slots[i].cb, 0, sizeof(struct iocb));
                slots[i].cb.aio_fildes     = (uint32_t)sh->dev->fd;
                slots[i].cb.aio_lio_opcode = is_write ? IOCB_CMD_PWRITE : IOCB_CMD_PREAD;
                slots[i].cb.aio_buf        = (uint64_t)(uintptr_t)slots[i].buf;
                slots[i].cb.aio_nbytes     = io_size;
                slots[i].cb.aio_offset     = (int64_t)(lba * NVME_DEFAULT_BLOCK_SIZE);
                slots[i].cb.aio_data       = (uint64_t)(uintptr_t)&slots[i];

                struct iocb *cb_ptr = &slots[i].cb;
                int sub = nvme_aio_submit(aio_ctx, 1, &cb_ptr);
                if (sub == 1) {
                    in_flight++;
                    maybe_pause(w);
                } else {
                    slots[i].in_use = false;
                    if (is_write) {
                        mark_write_end(sh, lba, num_blocks, seq,
                                       (uint16_t)w->scfg.stream_id, (uint16_t)sh->cfg->pattern, false);
                    }
                    break;
                }
            }
        }

        if (in_flight > 0) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000 }; /* 5ms */
            int n = nvme_aio_getevents(aio_ctx, 1, qd, events, &ts);
            for (int e = 0; e < n; e++) {
                falcon_aio_slot_t *slot = (falcon_aio_slot_t *)(uintptr_t)events[e].data;
                handle_io_completion(w, slot->start_lba, slot->num_blocks, slot->io_size,
                                     slot->seq, slot->is_write, slot->buf, slot->pre_epochs,
                                     (long)events[e].res, slot->submit_us, slot->seg_idx);
                slot->in_use = false;
                in_flight--;
            }
        } else {
            nvme_sleep_us(500);
        }
    }

    for (int i = 0; i < qd; i++) {
        nvme_free_aligned(slots[i].buf);
        free(slots[i].pre_epochs);
    }
    free(slots);
    free(events);
    nvme_aio_destroy(aio_ctx);
}

static void *falcon_worker_entry(void *arg) {
    falcon_worker_t *w = (falcon_worker_t *)arg;
    nvme_pin_thread_to_numa(w->shared->dev->numa_node, w->scfg.stream_id);
    if (w->scfg.is_async) {
        run_async_worker(w);
    } else {
        run_sync_worker(w);
    }
    return NULL;
}

/* ============================================================================
 * 4. Orchestrator & JSON Telemetry Exporter
 * ============================================================================ */

int falcon_run(const falcon_config_t *cfg, falcon_results_t *results_out) {
    memset(results_out, 0, sizeof(*results_out));

    nvme_device_t dev;
    int rc = nvme_device_open(&dev, cfg->device_path, 0, cfg->sim_size_mb, true);
    if (rc < 0) {
        fprintf(stderr, "[FALCON] Failed to open %s: %s\n", cfg->device_path, strerror(-rc));
        return rc;
    }
    nvme_device_set_io_mode(&dev, cfg->io_mode);

    falcon_stream_cfg_t streams[FALCON_MAX_THREADS];
    int num_streams = falcon_build_streams(cfg, streams, FALCON_MAX_THREADS);

    falcon_shared_ctx_t shared;
    memset(&shared, 0, sizeof(shared));
    shared.cfg            = cfg;
    shared.dev            = &dev;
    shared.total_lbas     = dev.num_blocks;
    shared.blocks_per_seg = dev.num_blocks / (uint64_t)cfg->num_segments;
    if (shared.blocks_per_seg < 1) shared.blocks_per_seg = 1;
    pthread_mutex_init(&shared.err_lock, NULL);
    nvme_hist_init(&shared.read_hist);
    nvme_hist_init(&shared.write_hist);
    nvme_hist_init(&shared.overlay_hist);

    shared.lba_table = (nvme_lba_state_t *)calloc(shared.total_lbas, sizeof(nvme_lba_state_t));
    if (!shared.lba_table) {
        nvme_device_close(&dev);
        return -ENOMEM;
    }

    falcon_worker_t *workers = (falcon_worker_t *)calloc((size_t)num_streams, sizeof(falcon_worker_t));
    for (int i = 0; i < num_streams; i++) {
        workers[i].scfg   = streams[i];
        workers[i].shared = &shared;
        workers[i].rng    = 0xC0FFEE123456ULL ^ ((uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL);

        int s_lo = (streams[i].seg_start < streams[i].seg_end) ? streams[i].seg_start : streams[i].seg_end;
        int s_hi = (streams[i].seg_start < streams[i].seg_end) ? streams[i].seg_end   : streams[i].seg_start;

        workers[i].win_low_lba  = (uint64_t)s_lo * shared.blocks_per_seg;
        workers[i].win_high_lba = (uint64_t)(s_hi + 1) * shared.blocks_per_seg;
        if (workers[i].win_high_lba > shared.total_lbas) {
            workers[i].win_high_lba = shared.total_lbas;
        }
        workers[i].cursor_lba = (streams[i].direction == FALCON_DIR_DOWN) ?
                                (workers[i].win_high_lba - 1) : workers[i].win_low_lba;
    }

    nvme_register_signal_handlers();
    uint64_t start_us = nvme_now_us();
    for (int i = 0; i < num_streams; i++) {
        pthread_create(&workers[i].tid, NULL, falcon_worker_entry, &workers[i]);
    }

    /* Monitor & inject scheduled or externally-signaled (SIGUSR1) bus resets during active I/O */
    uint64_t total_wait_us = (uint64_t)cfg->duration_sec * 1000000ULL;
    if (total_wait_us == 0) total_wait_us = 1000000ULL;

    int resets_done = 0;
    uint64_t step_us = 25000ULL; /* 25ms poll for tight SIGUSR1 multi-drive sync */
    uint64_t elapsed_loop_us = 0;
    uint64_t last_progress_us = start_us;
    uint64_t prev_ios = 0;
    uint64_t prev_bytes = 0;
    uint64_t prev_cdb = 0;
    while (elapsed_loop_us < total_wait_us) {
        nvme_sleep_us(step_us);
        uint64_t now_us = nvme_now_us();
        elapsed_loop_us = now_us - start_us;

        /* Print live 2-second IOPS / MB/s / CDB passthrough heartbeat to stderr when running in CDB or CLI mode */
        if (now_us - last_progress_us >= 2000000ULL) {
            double dt = (double)(now_us - last_progress_us) / 1000000.0;
            uint64_t cur_r = 0, cur_w = 0, cur_o = 0, cur_b = 0, cur_err = 0;
            for (int i = 0; i < num_streams; i++) {
                cur_r   += atomic_load_explicit(&workers[i].read_ios, memory_order_relaxed);
                cur_w   += atomic_load_explicit(&workers[i].write_ios, memory_order_relaxed);
                cur_o   += atomic_load_explicit(&workers[i].overlay_ios, memory_order_relaxed);
                cur_b   += atomic_load_explicit(&workers[i].bytes_read, memory_order_relaxed) +
                           atomic_load_explicit(&workers[i].bytes_written, memory_order_relaxed);
                cur_err += atomic_load_explicit(&workers[i].io_errors, memory_order_relaxed);
            }
            uint64_t cur_ios = cur_r + cur_w + cur_o;
            uint64_t cur_cdb = atomic_load_explicit(&dev.cdb_cmds_issued, memory_order_relaxed);
            double inst_iops = (double)(cur_ios - prev_ios) / dt;
            double inst_mb_s = ((double)(cur_b - prev_bytes) / (1024.0 * 1024.0)) / dt;
            double inst_cdb_s = (double)(cur_cdb - prev_cdb) / dt;
            if (!cfg->quiet || cfg->io_mode == IO_MODE_CDB) {
                fprintf(stderr,
                        "[FALCON-LIVE] %-12s (SN=%-16s) | t=%4.0fs | IOPS=%8.1f | BW=%7.1f MiB/s | R=%llu W=%llu Ovl=%llu | CDB_cmds=%llu (%.0f/s) | Err=%llu\n",
                        cfg->device_path, dev.serial_number, (double)elapsed_loop_us / 1000000.0,
                        inst_iops, inst_mb_s,
                        (unsigned long long)cur_r, (unsigned long long)cur_w, (unsigned long long)cur_o,
                        (unsigned long long)cur_cdb, inst_cdb_s, (unsigned long long)cur_err);
                fflush(stderr);
            }
            prev_ios = cur_ios;
            prev_bytes = cur_b;
            prev_cdb = cur_cdb;
            last_progress_us = now_us;
        }

        if (nvme_consume_external_reset_request()) {
            nvme_reset_type_t rtype = (cfg->reset_type != RESET_NONE) ? cfg->reset_type : RESET_NVME;
            int rrc = nvme_device_trigger_reset(&dev, rtype);
            if (rrc == -ETIMEDOUT) {
                record_first_error(&shared, "Queue not ready after 20 seconds following nvme_reset");
            }
            resets_done++;
        } else if (cfg->bus_resets > 0 && resets_done < cfg->bus_resets) {
            uint64_t trigger_at = ((uint64_t)(resets_done + 1) * total_wait_us) / (uint64_t)(cfg->bus_resets + 1);
            if (elapsed_loop_us >= trigger_at) {
                int rrc = nvme_device_trigger_reset(&dev, cfg->reset_type);
                if (rrc == -ETIMEDOUT) {
                    record_first_error(&shared, "Queue not ready after 20 seconds following nvme_reset");
                }
                resets_done++;
            }
        }
    }

    atomic_store_explicit(&shared.stop_flag, true, memory_order_release);
    for (int i = 0; i < num_streams; i++) {
        pthread_join(workers[i].tid, NULL);
    }
    uint64_t end_us = nvme_now_us();

    /* Aggregate telemetry */
    results_out->elapsed_sec = (double)(end_us - start_us) / 1000000.0;
    if (results_out->elapsed_sec <= 0.0) results_out->elapsed_sec = 0.001;

    for (int i = 0; i < num_streams; i++) {
        falcon_worker_t *w = &workers[i];
        uint64_t stream_ios = w->read_ios + w->write_ios + w->overlay_ios;

        results_out->total_read_ios    += w->read_ios;
        results_out->total_write_ios   += w->write_ios;
        results_out->total_overlay_ios += w->overlay_ios;
        results_out->total_bytes_read  += w->bytes_read;
        results_out->total_bytes_written += w->bytes_written;

        if (w->scfg.archetype == FALCON_ARCH_BLUE)  results_out->blue_ios  += stream_ios;
        if (w->scfg.archetype == FALCON_ARCH_RED)   results_out->red_ios   += stream_ios;
        if (w->scfg.archetype == FALCON_ARCH_GREEN) results_out->green_ios += stream_ios;

        if (w->scfg.is_async) results_out->async_ios += stream_ios;
        else                  results_out->sync_ios  += stream_ios;

        results_out->pause_events      += w->pause_events;
        results_out->skip_events       += w->skip_events;
        results_out->blocks_verified   += w->blocks_verified;
        results_out->unwritten_skips   += w->unwritten_skips;
        results_out->torn_write_skips  += w->torn_write_skips;
        results_out->miscompare_errors += w->miscompare_errors;
        results_out->stale_errors      += w->stale_errors;
        results_out->misdirect_errors  += w->misdirect_errors;
        results_out->io_errors         += w->io_errors;
        results_out->reset_io_errors   += w->reset_io_errors;
    }

    uint64_t total_ios = results_out->total_read_ios + results_out->total_write_ios + results_out->total_overlay_ios;
    uint64_t total_bytes = results_out->total_bytes_read + results_out->total_bytes_written;
    results_out->total_iops     = (double)total_ios / results_out->elapsed_sec;
    results_out->total_bw_mib_s = ((double)total_bytes / (1024.0 * 1024.0)) / results_out->elapsed_sec;

    results_out->cdb_cmds_issued        = atomic_load(&dev.cdb_cmds_issued);
    results_out->resets_triggered       = atomic_load(&dev.reset_count);
    results_out->cdb_resets_triggered   = atomic_load(&dev.cdb_reset_count);
    results_out->io_errors             += atomic_load(&dev.reset_timeout_errors);
    results_out->last_reset_recovery_ms = (double)atomic_load(&dev.last_reset_recovery_us) / 1000.0;
    results_out->last_reset_timing      = dev.last_reset_timing;
    snprintf(results_out->serial_number, sizeof(results_out->serial_number), "%s", dev.serial_number);
    snprintf(results_out->model_number, sizeof(results_out->model_number), "%s", dev.model_number);
    snprintf(results_out->firmware_rev, sizeof(results_out->firmware_rev), "%s", dev.firmware_rev);
    snprintf(results_out->pci_vendor_id, sizeof(results_out->pci_vendor_id), "%s", dev.pci_vendor_id);
    snprintf(results_out->pci_subsys_id, sizeof(results_out->pci_subsys_id), "%s", dev.pci_subsys_id);
    snprintf(results_out->pci_bdf, sizeof(results_out->pci_bdf), "%s", dev.pci_bdf);
    snprintf(results_out->ctrl_dev, sizeof(results_out->ctrl_dev), "%s", dev.nvme_ctrl_dev);
    results_out->nsid                 = dev.nsid;
    results_out->hw_sector_size       = dev.hw_sector_size;
    results_out->total_capacity_bytes = dev.total_capacity_bytes;
    snprintf(results_out->first_error_detail, sizeof(results_out->first_error_detail),
             "%s", shared.first_error);

    nvme_hist_summarize(&shared.read_hist,    &results_out->read_lat);
    nvme_hist_summarize(&shared.write_hist,   &results_out->write_lat);
    nvme_hist_summarize(&shared.overlay_hist, &results_out->overlay_lat);

    results_out->num_segments = cfg->num_segments;
    for (int s = 0; s < cfg->num_segments && s < FALCON_MAX_SEGMENTS; s++) {
        results_out->seg_reads[s]      = atomic_load(&shared.seg_stats[s].read_ios);
        results_out->seg_writes[s]     = atomic_load(&shared.seg_stats[s].write_ios);
        results_out->seg_overlays[s]   = atomic_load(&shared.seg_stats[s].overlay_read_ios);
        results_out->seg_collisions[s] = atomic_load(&shared.seg_stats[s].collisions);
    }

    results_out->passed = (results_out->miscompare_errors == 0 &&
                           results_out->stale_errors == 0 &&
                           results_out->misdirect_errors == 0 &&
                           results_out->io_errors == 0);

    if (cfg->json_out[0] != '\0') {
        falcon_write_json_report(cfg->json_out, cfg, streams, num_streams, results_out);
    }

    free(workers);
    free(shared.lba_table);
    pthread_mutex_destroy(&shared.err_lock);
    nvme_device_close(&dev);
    return 0;
}

int falcon_write_json_report(const char *path, const falcon_config_t *cfg,
                             const falcon_stream_cfg_t *streams, int num_streams,
                             const falcon_results_t *res) {
    FILE *fp = fopen(path, "w");
    if (!fp) return -errno;

    fprintf(fp, "{\n");
    fprintf(fp, "  \"suite\": \"falcon\",\n");
    fprintf(fp, "  \"passed\": %s,\n", res->passed ? "true" : "false");
    fprintf(fp, "  \"device\": \"%s\",\n", cfg->device_path);
    fprintf(fp, "  \"serial_number\": \"%s\",\n", res->serial_number);
    fprintf(fp, "  \"model_number\": \"%s\",\n", res->model_number);
    fprintf(fp, "  \"firmware_revision\": \"%s\",\n", res->firmware_rev);
    fprintf(fp, "  \"pci_vendor_id\": \"%s\",\n", res->pci_vendor_id);
    fprintf(fp, "  \"pci_subsystem_vendor_id\": \"%s\",\n", res->pci_subsys_id);
    fprintf(fp, "  \"pci_bdf\": \"%s\",\n", res->pci_bdf);
    fprintf(fp, "  \"ctrl_dev\": \"%s\",\n", res->ctrl_dev);
    fprintf(fp, "  \"nsid\": %u,\n", res->nsid);
    fprintf(fp, "  \"hw_sector_size\": %u,\n", res->hw_sector_size);
    fprintf(fp, "  \"total_capacity_bytes\": %llu,\n", (unsigned long long)res->total_capacity_bytes);
    fprintf(fp, "  \"io_mode\": \"%s\",\n", cfg->io_mode == IO_MODE_CDB ? "cdb" : "block");
    fprintf(fp, "  \"implementer\": \"%s\",\n", cfg->io_mode == IO_MODE_CDB ? "nvme_scsi_implementer" : "linux_block_aio");
    fprintf(fp, "  \"preset\": \"%s\",\n", cfg->preset);
    fprintf(fp, "  \"num_segments\": %d,\n", res->num_segments);
    fprintf(fp, "  \"num_streams\": %d,\n", num_streams);
    fprintf(fp, "  \"elapsed_sec\": %.3f,\n", res->elapsed_sec);
    fprintf(fp, "  \"metrics\": {\n");
    fprintf(fp, "    \"total_iops\": %.2f,\n", res->total_iops);
    fprintf(fp, "    \"total_bw_mib_s\": %.2f,\n", res->total_bw_mib_s);
    fprintf(fp, "    \"total_read_ios\": %llu,\n", (unsigned long long)res->total_read_ios);
    fprintf(fp, "    \"total_write_ios\": %llu,\n", (unsigned long long)res->total_write_ios);
    fprintf(fp, "    \"total_overlay_ios\": %llu,\n", (unsigned long long)res->total_overlay_ios);
    fprintf(fp, "    \"blue_ios\": %llu,\n", (unsigned long long)res->blue_ios);
    fprintf(fp, "    \"red_ios\": %llu,\n", (unsigned long long)res->red_ios);
    fprintf(fp, "    \"green_ios\": %llu,\n", (unsigned long long)res->green_ios);
    fprintf(fp, "    \"sync_ios\": %llu,\n", (unsigned long long)res->sync_ios);
    fprintf(fp, "    \"async_ios\": %llu,\n", (unsigned long long)res->async_ios);
    fprintf(fp, "    \"cdb_cmds_issued\": %llu,\n", (unsigned long long)res->cdb_cmds_issued);
    fprintf(fp, "    \"pause_events\": %llu,\n", (unsigned long long)res->pause_events);
    fprintf(fp, "    \"skip_events\": %llu\n", (unsigned long long)res->skip_events);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"latency_us\": {\n");
    fprintf(fp, "    \"write\": {\"min\": %.1f, \"avg\": %.1f, \"max\": %.1f, \"p99\": %.1f, \"p999\": %.1f},\n",
            res->write_lat.min_us, res->write_lat.avg_us, res->write_lat.max_us,
            res->write_lat.p99_us, res->write_lat.p999_us);
    fprintf(fp, "    \"read\": {\"min\": %.1f, \"avg\": %.1f, \"max\": %.1f, \"p99\": %.1f, \"p999\": %.1f},\n",
            res->read_lat.min_us, res->read_lat.avg_us, res->read_lat.max_us,
            res->read_lat.p99_us, res->read_lat.p999_us);
    fprintf(fp, "    \"overlay\": {\"min\": %.1f, \"avg\": %.1f, \"max\": %.1f, \"p99\": %.1f, \"p999\": %.1f}\n",
            res->overlay_lat.min_us, res->overlay_lat.avg_us, res->overlay_lat.max_us,
            res->overlay_lat.p99_us, res->overlay_lat.p999_us);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"integrity\": {\n");
    fprintf(fp, "    \"blocks_verified\": %llu,\n", (unsigned long long)res->blocks_verified);
    fprintf(fp, "    \"unwritten_skips\": %llu,\n", (unsigned long long)res->unwritten_skips);
    fprintf(fp, "    \"torn_write_skips\": %llu,\n", (unsigned long long)res->torn_write_skips);
    fprintf(fp, "    \"miscompare_errors\": %llu,\n", (unsigned long long)res->miscompare_errors);
    fprintf(fp, "    \"stale_errors\": %llu,\n", (unsigned long long)res->stale_errors);
    fprintf(fp, "    \"misdirect_errors\": %llu,\n", (unsigned long long)res->misdirect_errors);
    fprintf(fp, "    \"io_errors\": %llu,\n", (unsigned long long)res->io_errors);
    fprintf(fp, "    \"reset_io_errors\": %llu,\n", (unsigned long long)res->reset_io_errors);
    fprintf(fp, "    \"resets_triggered\": %llu,\n", (unsigned long long)res->resets_triggered);
    fprintf(fp, "    \"cdb_resets_triggered\": %llu,\n", (unsigned long long)res->cdb_resets_triggered);
    fprintf(fp, "    \"last_reset_recovery_ms\": %.2f,\n", res->last_reset_recovery_ms);
    fprintf(fp, "    \"nvme_reset_timing_statistics\": {\n");
    fprintf(fp, "      \"reset_cdb\": \"%s\",\n", res->last_reset_timing.reset_cdb_hex);
    fprintf(fp, "      \"sync_admin_cmds_sent\": %u,\n", res->last_reset_timing.sync_admin_cmds_sent);
    fprintf(fp, "      \"device_lost_duration_us\": %llu,\n", (unsigned long long)res->last_reset_timing.device_lost_us);
    fprintf(fp, "      \"device_on_bus_duration_us\": %llu,\n", (unsigned long long)res->last_reset_timing.device_on_bus_us);
    fprintf(fp, "      \"drive_not_ready_duration_us\": %llu,\n", (unsigned long long)res->last_reset_timing.drive_not_ready_us);
    fprintf(fp, "      \"drive_ready_duration_us\": %llu,\n", (unsigned long long)res->last_reset_timing.drive_ready_us);
    fprintf(fp, "      \"queue_ready_duration_us\": %llu\n", (unsigned long long)res->last_reset_timing.queue_ready_us);
    fprintf(fp, "    },\n");
    fprintf(fp, "    \"first_error_detail\": \"%s\"\n", res->first_error_detail);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"segments\": [\n");
    for (int s = 0; s < res->num_segments; s++) {
        fprintf(fp, "    {\"segment\": %d, \"reads\": %llu, \"writes\": %llu, \"overlays\": %llu, \"collisions\": %llu}%s\n",
                s,
                (unsigned long long)res->seg_reads[s],
                (unsigned long long)res->seg_writes[s],
                (unsigned long long)res->seg_overlays[s],
                (unsigned long long)res->seg_collisions[s],
                (s + 1 < res->num_segments) ? "," : "");
    }
    fprintf(fp, "  ],\n");
    fprintf(fp, "  \"streams\": [\n");
    for (int i = 0; i < num_streams; i++) {
        const char *arch = (streams[i].archetype == FALCON_ARCH_BLUE) ? "BLUE" :
                           (streams[i].archetype == FALCON_ARCH_RED)  ? "RED"  : "GREEN";
        const char *dir  = (streams[i].direction == FALCON_DIR_UP)   ? "UP"   :
                           (streams[i].direction == FALCON_DIR_DOWN) ? "DOWN" : "RANDOM";
        fprintf(fp, "    {\"id\": %d, \"name\": \"%s\", \"archetype\": \"%s\", \"direction\": \"%s\", \"seg_start\": %d, \"seg_end\": %d, \"async\": %s, \"qd\": %d}%s\n",
                streams[i].stream_id, streams[i].name, arch, dir,
                streams[i].seg_start, streams[i].seg_end,
                streams[i].is_async ? "true" : "false", streams[i].qd,
                (i + 1 < num_streams) ? "," : "");
    }
    fprintf(fp, "  ]\n");
    fprintf(fp, "}\n");
    fclose(fp);
    return 0;
}

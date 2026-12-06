#define _GNU_SOURCE
#include "storm_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdatomic.h>

/* ============================================================================
 * 1. Default Config & Adaptive Stage Definitions
 * ============================================================================ */

void storm_default_config(storm_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->sim_size_mb      = 0; /* 0 = 4 GiB default window on block dev, 64 MiB on sim file */
    cfg->threads          = 4;
    cfg->qd               = 8;
    cfg->duration_sec     = 10;
    cfg->normal_bs        = 131072;  /* 128 KiB */
    cfg->small_bs         = 4096;    /* 4 KiB */
    cfg->large_bs         = 1048576; /* 1 MiB */
    cfg->small_pct        = 50;
    cfg->large_pct        = 10;
    cfg->hot_pct          = 0;
    cfg->hot_mb           = 8;
    cfg->erase_pct        = 0;
    cfg->erase_mb         = 4;
    cfg->burst_pct        = 0;
    cfg->burst_len        = 8;
    cfg->waw_pct          = 0;
    cfg->overlay_pct      = 0;
    cfg->seq_walk         = false;
    cfg->trim_pct         = 0;
    cfg->misalign_bytes   = 0;
    cfg->wait_max_us      = 0;
    cfg->read_pct         = 20;
    cfg->pattern          = PATTERN_RANDOM;
    cfg->verify           = true;
    cfg->adaptive         = false;
    cfg->endurance        = false;
    cfg->stress_soak_sec  = 2;
    cfg->walk_passes      = 1;
    cfg->nvme_resets      = 2;
    cfg->pcie_resets      = 2;
    cfg->sweep_passes     = 1;
    cfg->lat_limit_us     = 50000; /* 50ms default SLA violation threshold */
    cfg->io_mode          = IO_MODE_BLOCK;
    cfg->no_tune          = false;
    cfg->fast_sim         = false;
    cfg->inject_corrupt_test = false;
    cfg->quiet            = false;
}

const char *storm_stage_name(storm_stage_t stage) {
    switch (stage) {
        case STORM_STAGE_DELUGE:    return "DELUGE";
        case STORM_STAGE_TEMPEST:   return "TEMPEST";
        case STORM_STAGE_MAELSTROM: return "MAELSTROM";
        case STORM_STAGE_DERECHO:   return "DERECHO";
        case STORM_STAGE_HURRICANE: return "HURRICANE";
        default:                    return "CUSTOM";
    }
}

/* Applies the 5-stage monotonic escalation ladder parameters */
static void apply_adaptive_stage(storm_config_t *active_cfg, storm_stage_t stage) {
    /* Each stage compounds stress on top of prior stages and never backs off */
    if (stage >= STORM_STAGE_DELUGE) {
        active_cfg->small_pct   = 100;
        active_cfg->large_pct   = 0;
        active_cfg->waw_pct     = 0;
        active_cfg->burst_pct   = 0;
        active_cfg->hot_pct     = 0;
        active_cfg->overlay_pct = 0;
        active_cfg->erase_pct   = 0;
        active_cfg->trim_pct    = 0;
        active_cfg->read_pct    = 0;
    }
    if (stage >= STORM_STAGE_TEMPEST) {
        active_cfg->waw_pct   = 40;
        active_cfg->burst_pct = 10;
    }
    if (stage >= STORM_STAGE_MAELSTROM) {
        active_cfg->hot_pct     = 40;
        active_cfg->overlay_pct = 20;
        active_cfg->large_pct   = 15;
        active_cfg->small_pct   = 70;
    }
    if (stage >= STORM_STAGE_DERECHO) {
        active_cfg->erase_pct = 30;
        active_cfg->trim_pct  = 15;
    }
    if (stage >= STORM_STAGE_HURRICANE) {
        active_cfg->read_pct  = 30;
    }
}

/* ============================================================================
 * 2. Shared Runtime State & Per-Thread Exclusive Partition Worker
 * ============================================================================ */

typedef struct {
    _Atomic int            current_qd;
    _Atomic int            current_stage;
    storm_config_t         dynamic_cfg;
    pthread_rwlock_t       cfg_lock;

    nvme_device_t         *dev;
    nvme_lba_state_t      *lba_table;
    uint64_t               total_lbas;
    _Atomic bool           stop_flag;
    _Atomic uint64_t       global_seq;

    nvme_lat_hist_t        write_hist;
    nvme_lat_hist_t        read_hist;
    nvme_lat_hist_t        interval_hist;

    pthread_mutex_t        err_lock;
    char                   first_error[256];
} storm_shared_t;

typedef struct {
    struct iocb  cb;
    void        *buf;
    uint64_t    *pre_epochs;
    size_t       io_size;
    uint64_t     start_lba;
    uint64_t     num_blocks;
    uint64_t     seq;
    uint64_t     submit_us;
    bool         is_write;
    bool         in_use;
} storm_aio_slot_t;

typedef struct {
    uint64_t lba;
    size_t   io_size;
} storm_recent_io_t;

typedef struct {
    pthread_t          tid;
    int                thread_idx;
    storm_shared_t    *shared;
    uint64_t           lba_start; /* Exclusive partition start LBA */
    uint64_t           lba_end;   /* Exclusive partition end LBA */
    uint64_t           rng;

    /* Sequential walk & burst state */
    uint64_t           walk_cursor;
    int                burst_remaining;
    uint64_t           burst_lba;
    bool               burst_readback_pending;
    uint64_t           burst_start_lba;
    size_t             burst_total_bytes;

    /* Ring buffer of recently written LBAs for WAW (-W) and Overlay (-O) */
    storm_recent_io_t  recent_ring[STORM_WAW_RING_SZ];
    size_t             recent_head;
    size_t             recent_count;

    /* Per-thread telemetry */
    uint64_t           read_ios;
    uint64_t           write_ios;
    uint64_t           trim_ios;
    uint64_t           bytes_read;
    uint64_t           bytes_written;
    uint64_t           random_ios;
    uint64_t           hot_zone_ios;
    uint64_t           erase_straddle_ios;
    uint64_t           burst_ios;
    uint64_t           waw_ios;
    uint64_t           overlay_ios;
    uint64_t           seq_walk_ios;
    uint64_t           small_bs_ios;
    uint64_t           normal_bs_ios;
    uint64_t           large_bs_ios;

    uint64_t           lat_violations;
    uint64_t           reset_lat_exc;
    uint64_t           io_errors;
    uint64_t           reset_io_errors;

    uint64_t           verified_blocks;
    uint64_t           miscompare_count;
    uint64_t           stale_count;
    uint64_t           misdirect_count;
} storm_worker_t;

static void record_storm_error(storm_shared_t *sh, const char *msg) {
    pthread_mutex_lock(&sh->err_lock);
    if (sh->first_error[0] == '\0') {
        snprintf(sh->first_error, sizeof(sh->first_error), "%s", msg);
    }
    pthread_mutex_unlock(&sh->err_lock);
}

static void record_recent_write(storm_worker_t *w, uint64_t lba, size_t io_size) {
    w->recent_ring[w->recent_head].lba     = lba;
    w->recent_ring[w->recent_head].io_size = io_size;
    w->recent_head = (w->recent_head + 1) % STORM_WAW_RING_SZ;
    if (w->recent_count < STORM_WAW_RING_SZ) {
        w->recent_count++;
    }
}

static bool pick_recent_write(storm_worker_t *w, uint64_t *lba_out, size_t *io_size_out) {
    if (w->recent_count == 0) return false;
    uint64_t idx = nvme_xorshift64(&w->rng) % w->recent_count;
    *lba_out     = w->recent_ring[idx].lba;
    *io_size_out = w->recent_ring[idx].io_size;
    return true;
}

/* Evaluates the Per-Thread I/O Decision Tree (per nvme_storm_overview.svg) */
static void storm_decide_next_io(storm_worker_t *w, const storm_config_t *cfg,
                                 uint64_t *lba_out, size_t *io_size_out,
                                 bool *is_write_out, bool *do_trim_out) {
    *do_trim_out = false;
    uint64_t part_blocks = (w->lba_end > w->lba_start) ? (w->lba_end - w->lba_start) : 1;

    /* 1. Sequential Walk Mode (-F or Endurance Phase 3) */
    if (cfg->seq_walk) {
        size_t bs = 131072; /* 128 KiB per spec */
        uint64_t blks = bs / NVME_DEFAULT_BLOCK_SIZE;
        if (blks > part_blocks) {
            blks = part_blocks;
            bs = (size_t)(blks * NVME_DEFAULT_BLOCK_SIZE);
        }
        uint64_t max_start = w->lba_end - blks;
        bool forward = (w->thread_idx % 2 == 0);
        uint64_t lba = w->walk_cursor;

        if (forward) {
            if (lba < w->lba_start || lba > max_start) lba = w->lba_start;
            w->walk_cursor = (lba + blks <= max_start) ? (lba + blks) : w->lba_start;
        } else {
            if (lba < w->lba_start || lba > max_start) lba = max_start;
            w->walk_cursor = (lba >= w->lba_start + blks) ? (lba - blks) : max_start;
        }

        *lba_out      = lba;
        *io_size_out  = bs;
        *is_write_out = ((nvme_xorshift64(&w->rng) % 100) < 50);
        w->seq_walk_ios++;
        w->normal_bs_ios++;
        return;
    }

    /* 2. Auto Read-Back Verification after a Sequential Burst Write */
    if (w->burst_readback_pending) {
        w->burst_readback_pending = false;
        *lba_out      = w->burst_start_lba;
        *io_size_out  = w->burst_total_bytes;
        *is_write_out = false;
        w->overlay_ios++;
        return;
    }

    /* 3. Active Sequential Burst (-B / -b) continuation */
    if (w->burst_remaining > 0) {
        size_t bs = cfg->small_bs;
        uint64_t blks = bs / NVME_DEFAULT_BLOCK_SIZE;
        if (w->burst_lba + blks <= w->lba_end) {
            *lba_out      = w->burst_lba;
            *io_size_out  = bs;
            *is_write_out = true;
            w->burst_lba += blks;
            w->burst_total_bytes += bs;
            w->burst_remaining--;
            if (w->burst_remaining == 0 && cfg->verify && w->burst_total_bytes <= cfg->large_bs) {
                w->burst_readback_pending = true;
            }
            w->burst_ios++;
            w->small_bs_ios++;
            return;
        }
        w->burst_remaining = 0;
    }

    /* 4. Block Size Mixing (Small -r%, Large -L%, Normal remainder) */
    int bs_roll = (int)(nvme_xorshift64(&w->rng) % 100);
    size_t io_size;
    if (bs_roll < cfg->small_pct) {
        io_size = cfg->small_bs;
        w->small_bs_ios++;
    } else if (bs_roll < cfg->small_pct + cfg->large_pct) {
        io_size = cfg->large_bs;
        w->large_bs_ios++;
    } else {
        io_size = cfg->normal_bs;
        w->normal_bs_ios++;
    }

    uint64_t io_blocks = io_size / NVME_DEFAULT_BLOCK_SIZE;
    if (io_blocks < 1) {
        io_blocks = 1;
        io_size = NVME_DEFAULT_BLOCK_SIZE;
    }
    if (io_blocks > part_blocks) {
        io_blocks = part_blocks;
        io_size = (size_t)(io_blocks * NVME_DEFAULT_BLOCK_SIZE);
    }
    uint64_t max_lba = w->lba_end - io_blocks;

    /* 5. Probabilistic Offset & Modifier Selection */
    int mode_roll = (int)(nvme_xorshift64(&w->rng) % 100);

    /* Check Read-Back Overlay (-O%) */
    if (cfg->overlay_pct > 0 && mode_roll < cfg->overlay_pct) {
        uint64_t rec_lba = 0;
        size_t rec_sz = 0;
        if (pick_recent_write(w, &rec_lba, &rec_sz) && rec_lba + (rec_sz / NVME_DEFAULT_BLOCK_SIZE) <= w->lba_end) {
            *lba_out      = rec_lba;
            *io_size_out  = rec_sz;
            *is_write_out = false;
            w->overlay_ios++;
            return;
        }
    }

    /* Check Write-After-Write (-W%) */
    if (cfg->waw_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < cfg->waw_pct) {
        uint64_t rec_lba = 0;
        size_t rec_sz = 0;
        if (pick_recent_write(w, &rec_lba, &rec_sz) && rec_lba + (rec_sz / NVME_DEFAULT_BLOCK_SIZE) <= w->lba_end) {
            *lba_out      = rec_lba;
            *io_size_out  = rec_sz;
            *is_write_out = true;
            w->waw_ios++;
            if (cfg->trim_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < cfg->trim_pct) {
                *do_trim_out = true;
            }
            return;
        }
    }

    /* Check Sequential Burst Initiation (-B%) */
    if (cfg->burst_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < cfg->burst_pct) {
        size_t bs = cfg->small_bs;
        uint64_t blks = bs / NVME_DEFAULT_BLOCK_SIZE;
        uint64_t total_burst_blks = blks * (uint64_t)cfg->burst_len;
        if (total_burst_blks < part_blocks) {
            uint64_t start = nvme_rand_range(&w->rng, w->lba_start, w->lba_end - total_burst_blks);
            w->burst_start_lba   = start;
            w->burst_lba         = start + blks;
            w->burst_total_bytes = bs;
            w->burst_remaining   = (cfg->burst_len > 1) ? (cfg->burst_len - 1) : 0;
            *lba_out             = start;
            *io_size_out         = bs;
            *is_write_out        = true;
            w->burst_ios++;
            return;
        }
    }

    uint64_t chosen_lba = w->lba_start;

    /* Check Erase-Block Boundary Straddle (-E%) */
    if (cfg->erase_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < cfg->erase_pct) {
        uint64_t erase_blocks = (cfg->erase_mb * 1024ULL * 1024ULL) / NVME_DEFAULT_BLOCK_SIZE;
        if (erase_blocks < 4) erase_blocks = 256;
        uint64_t first_boundary = ((w->lba_start + erase_blocks) / erase_blocks) * erase_blocks;
        if (first_boundary > w->lba_start && first_boundary < max_lba) {
            uint64_t num_boundaries = (max_lba - first_boundary) / erase_blocks + 1;
            uint64_t b_idx = nvme_xorshift64(&w->rng) % num_boundaries;
            uint64_t boundary_lba = first_boundary + b_idx * erase_blocks;
            /* Straddle boundary by starting 1..io_blocks/2 before the boundary */
            uint64_t shift = (io_blocks > 1) ? (io_blocks / 2) : 1;
            chosen_lba = (boundary_lba >= w->lba_start + shift) ? (boundary_lba - shift) : boundary_lba;
            if (chosen_lba > max_lba) chosen_lba = max_lba;
            w->erase_straddle_ios++;
        } else {
            chosen_lba = nvme_rand_range(&w->rng, w->lba_start, max_lba);
            w->random_ios++;
        }
    } else if (cfg->hot_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < cfg->hot_pct) {
        /* Hot Zone Concentration (-H% in first -z MiB of thread's partition) */
        uint64_t hot_blocks = (cfg->hot_mb * 1024ULL * 1024ULL) / NVME_DEFAULT_BLOCK_SIZE;
        if (hot_blocks > part_blocks / 2) hot_blocks = part_blocks / 4;
        if (hot_blocks < io_blocks) hot_blocks = io_blocks;
        uint64_t hot_max = w->lba_start + hot_blocks - io_blocks;
        if (hot_max > max_lba) hot_max = max_lba;
        chosen_lba = nvme_rand_range(&w->rng, w->lba_start, hot_max);
        w->hot_zone_ios++;
    } else {
        /* Default Random Offset */
        chosen_lba = nvme_rand_range(&w->rng, w->lba_start, max_lba);
        w->random_ios++;
    }

    /* Misalignment Modifier (-m): shift by +misalign blocks to straddle NAND pages */
    if (cfg->misalign_bytes > 0) {
        uint64_t mis_blks = (cfg->misalign_bytes + NVME_DEFAULT_BLOCK_SIZE - 1) / NVME_DEFAULT_BLOCK_SIZE;
        if (chosen_lba + mis_blks <= max_lba) {
            chosen_lba += mis_blks;
        }
    }

    bool is_write = ((int)(nvme_xorshift64(&w->rng) % 100) >= cfg->read_pct);
    if (is_write && cfg->trim_pct > 0 && (int)(nvme_xorshift64(&w->rng) % 100) < cfg->trim_pct) {
        *do_trim_out = true;
    }

    *lba_out      = chosen_lba;
    *io_size_out  = io_size;
    *is_write_out = is_write;
}

static void storm_mark_write_begin(storm_shared_t *sh, uint64_t start_lba, uint64_t num_blocks) {
    for (uint64_t b = 0; b < num_blocks && (start_lba + b) < sh->total_lbas; b++) {
        uint64_t idx = start_lba + b;
        uint32_t prev = atomic_fetch_add_explicit(&sh->lba_table[idx].active_writers, 1, memory_order_acq_rel);
        if (prev > 0) {
            atomic_store_explicit(&sh->lba_table[idx].overlap_gen, 1, memory_order_release);
        }
        atomic_fetch_add_explicit(&sh->lba_table[idx].write_epoch, 1, memory_order_acq_rel);
    }
}

static void storm_mark_free_trimmed(storm_shared_t *sh, uint64_t start_lba, uint64_t num_blocks) {
    for (uint64_t b = 0; b < num_blocks && (start_lba + b) < sh->total_lbas; b++) {
        uint64_t idx = start_lba + b;
        atomic_store_explicit(&sh->lba_table[idx].seq, 0, memory_order_release);
        atomic_fetch_add_explicit(&sh->lba_table[idx].write_epoch, 2, memory_order_acq_rel);
    }
}

static void storm_mark_write_end(storm_shared_t *sh, uint64_t start_lba, uint64_t num_blocks,
                                 uint64_t seq, uint16_t tid, uint16_t pattern, bool success) {
    for (uint64_t b = 0; b < num_blocks && (start_lba + b) < sh->total_lbas; b++) {
        uint64_t idx = start_lba + b;
        if (success) {
            atomic_store_explicit(&sh->lba_table[idx].seq, seq, memory_order_release);
            atomic_store_explicit(&sh->lba_table[idx].writer_tid, tid, memory_order_relaxed);
            atomic_store_explicit(&sh->lba_table[idx].pattern, pattern, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&sh->lba_table[idx].write_epoch, 1, memory_order_acq_rel);
        atomic_fetch_sub_explicit(&sh->lba_table[idx].active_writers, 1, memory_order_acq_rel);
    }
}

static void storm_capture_epochs(storm_shared_t *sh, uint64_t start_lba,
                                 uint64_t num_blocks, uint64_t *epochs_out) {
    for (uint64_t b = 0; b < num_blocks; b++) {
        uint64_t idx = start_lba + b;
        if (idx < sh->total_lbas) {
            uint32_t act = atomic_load_explicit(&sh->lba_table[idx].active_writers, memory_order_acquire);
            uint64_t ep  = atomic_load_explicit(&sh->lba_table[idx].write_epoch, memory_order_acquire);
            epochs_out[b] = (act > 0) ? (ep | 1ULL) : (ep & ~1ULL);
        } else {
            epochs_out[b] = 0;
        }
    }
}

static void storm_handle_completion(storm_worker_t *w, const storm_config_t *cfg,
                                    storm_aio_slot_t *slot, long res_bytes) {
    storm_shared_t *sh = w->shared;
    uint64_t now_us = nvme_now_us();
    uint64_t lat_us = (now_us >= slot->submit_us) ? (now_us - slot->submit_us) : 1;

    bool in_reset = atomic_load_explicit(&sh->dev->reset_in_progress, memory_order_relaxed) ||
                    (nvme_now_ns() <= atomic_load_explicit(&sh->dev->reset_window_until_ns, memory_order_relaxed));

    bool ok = (res_bytes == (long)slot->io_size);
    if (slot->is_write) {
        storm_mark_write_end(sh, slot->start_lba, slot->num_blocks, slot->seq,
                             (uint16_t)w->thread_idx, (uint16_t)cfg->pattern, ok);
        if (ok) {
            record_recent_write(w, slot->start_lba, slot->io_size);
        }
    }

    if (!ok) {
        if (in_reset) {
            w->reset_io_errors++;
        } else {
            w->io_errors++;
            char msg[256];
            snprintf(msg, sizeof(msg), "Thread %d I/O error at LBA %llu (size=%zu, res=%ld)",
                     w->thread_idx, (unsigned long long)slot->start_lba, slot->io_size, res_bytes);
            record_storm_error(sh, msg);
        }
        return;
    }

    if (lat_us > cfg->lat_limit_us) {
        if (in_reset) w->reset_lat_exc++;
        else          w->lat_violations++;
    }

    nvme_hist_record(&sh->interval_hist, lat_us);
    if (slot->is_write) {
        w->write_ios++;
        w->bytes_written += slot->io_size;
        nvme_hist_record(&sh->write_hist, lat_us);
    } else {
        w->read_ios++;
        w->bytes_read += slot->io_size;
        nvme_hist_record(&sh->read_hist, lat_us);

        if (cfg->verify) {
            const uint8_t *base = (const uint8_t *)slot->buf;
            char detail[256];
            for (uint64_t b = 0; b < slot->num_blocks && (slot->start_lba + b) < sh->total_lbas; b++) {
                detail[0] = '\0';
                nvme_verify_result_t vres = nvme_verify_block_4k(
                    base + b * NVME_DEFAULT_BLOCK_SIZE, slot->start_lba + b,
                    STORM_STAMP_MAGIC, sh->lba_table, sh->total_lbas,
                    slot->pre_epochs[b], detail, sizeof(detail));
                if (vres == VERIFY_OK) {
                    w->verified_blocks++;
                } else if (vres == VERIFY_CORRUPT) {
                    w->miscompare_count++;
                    record_storm_error(sh, detail);
                } else if (vres == VERIFY_STALE) {
                    w->stale_count++;
                    record_storm_error(sh, detail);
                } else if (vres == VERIFY_MISDIRECT) {
                    w->misdirect_count++;
                    record_storm_error(sh, detail);
                }
            }
        }
    }
}

static void *storm_worker_entry(void *arg) {
    storm_worker_t *w = (storm_worker_t *)arg;
    storm_shared_t *sh = w->shared;
    nvme_pin_thread_to_numa(sh->dev->numa_node, w->thread_idx);

    aio_context_t aio_ctx = 0;
    bool use_aio = (sh->dev->io_mode != IO_MODE_CDB) && (nvme_aio_setup(STORM_MAX_QD, &aio_ctx) == 0);

    size_t max_buf = sh->dynamic_cfg.large_bs;
    if (max_buf < 1048576) max_buf = 1048576;
    size_t max_blocks = max_buf / NVME_DEFAULT_BLOCK_SIZE + 1;

    int alloc_slots = use_aio ? STORM_MAX_QD : 1;
    storm_aio_slot_t *slots = (storm_aio_slot_t *)calloc((size_t)alloc_slots, sizeof(storm_aio_slot_t));
    struct io_event *events = (struct io_event *)calloc((size_t)alloc_slots, sizeof(struct io_event));

    for (int i = 0; i < alloc_slots; i++) {
        slots[i].buf = nvme_alloc_aligned(max_buf);
        slots[i].pre_epochs = (uint64_t *)calloc(max_blocks, sizeof(uint64_t));
    }

    int in_flight = 0;
    while (!atomic_load_explicit(&sh->stop_flag, memory_order_relaxed) || in_flight > 0) {
        int target_qd = atomic_load_explicit(&sh->current_qd, memory_order_relaxed);
        if (target_qd > alloc_slots) target_qd = alloc_slots;
        if (target_qd < 1) target_qd = 1;

        storm_config_t local_cfg;
        pthread_rwlock_rdlock(&sh->cfg_lock);
        local_cfg = sh->dynamic_cfg;
        pthread_rwlock_unlock(&sh->cfg_lock);

        if (!atomic_load_explicit(&sh->stop_flag, memory_order_relaxed) &&
            (sh->dev->io_mode == IO_MODE_CDB ||
             !atomic_load_explicit(&sh->dev->reset_in_progress, memory_order_relaxed))) {
            for (int i = 0; i < target_qd && in_flight < target_qd; i++) {
                if (slots[i].in_use) continue;

                uint64_t lba = 0;
                size_t io_size = 0;
                bool is_write = false;
                bool do_trim = false;
                storm_decide_next_io(w, &local_cfg, &lba, &io_size, &is_write, &do_trim);
                uint64_t num_blocks = io_size / NVME_DEFAULT_BLOCK_SIZE;

                if (do_trim) {
                    storm_mark_free_trimmed(sh, lba, num_blocks);
                    nvme_device_trim(sh->dev, lba * NVME_DEFAULT_BLOCK_SIZE, io_size);
                    w->trim_ios++;
                }

                uint64_t seq = 0;
                if (is_write) {
                    seq = atomic_fetch_add_explicit(&sh->global_seq, 1, memory_order_relaxed) + 1;
                    storm_mark_write_begin(sh, lba, num_blocks);
                    nvme_stamp_buffer(slots[i].buf, io_size, lba, STORM_STAMP_MAGIC, seq,
                                      sh->dev->drive_id, (uint16_t)w->thread_idx,
                                      local_cfg.pattern, (uint32_t)atomic_load(&sh->current_stage));
                    if (local_cfg.inject_corrupt_test && (seq % 16 == 1)) {
                        ((uint8_t *)slots[i].buf)[128] ^= 0xFF;
                    }
                } else {
                    storm_capture_epochs(sh, lba, num_blocks, slots[i].pre_epochs);
                }

                slots[i].io_size    = io_size;
                slots[i].start_lba  = lba;
                slots[i].num_blocks = num_blocks;
                slots[i].seq        = seq;
                slots[i].is_write   = is_write;
                slots[i].submit_us  = nvme_now_us();
                slots[i].in_use     = true;

                if (use_aio) {
                    memset(&slots[i].cb, 0, sizeof(struct iocb));
                    slots[i].cb.aio_fildes     = (uint32_t)sh->dev->fd;
                    slots[i].cb.aio_lio_opcode = is_write ? IOCB_CMD_PWRITE : IOCB_CMD_PREAD;
                    slots[i].cb.aio_buf        = (uint64_t)(uintptr_t)slots[i].buf;
                    slots[i].cb.aio_nbytes     = io_size;
                    slots[i].cb.aio_offset     = (int64_t)(lba * NVME_DEFAULT_BLOCK_SIZE);
                    slots[i].cb.aio_data       = (uint64_t)(uintptr_t)&slots[i];

                    struct iocb *cb_ptr = &slots[i].cb;
                    if (nvme_aio_submit(aio_ctx, 1, &cb_ptr) == 1) {
                        in_flight++;
                    } else {
                        slots[i].in_use = false;
                        if (is_write) {
                            storm_mark_write_end(sh, lba, num_blocks, seq,
                                                 (uint16_t)w->thread_idx, (uint16_t)local_cfg.pattern, false);
                        }
                        break;
                    }
                } else {
                    uint64_t off = lba * NVME_DEFAULT_BLOCK_SIZE;
                    ssize_t r = nvme_io_sync(sh->dev, slots[i].buf, io_size, off, is_write, NULL);
                    storm_handle_completion(w, &local_cfg, &slots[i], (long)r);
                    slots[i].in_use = false;
                }

                if (local_cfg.wait_max_us > 0) {
                    nvme_sleep_us(nvme_rand_range(&w->rng, 0, local_cfg.wait_max_us));
                }
            }
        }

        if (use_aio && in_flight > 0) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000 };
            int n = nvme_aio_getevents(aio_ctx, 1, target_qd, events, &ts);
            for (int e = 0; e < n; e++) {
                storm_aio_slot_t *slot = (storm_aio_slot_t *)(uintptr_t)events[e].data;
                storm_handle_completion(w, &local_cfg, slot, (long)events[e].res);
                slot->in_use = false;
                in_flight--;
            }
        } else if (use_aio) {
            nvme_sleep_us(500);
        }
    }

    for (int i = 0; i < alloc_slots; i++) {
        nvme_free_aligned(slots[i].buf);
        free(slots[i].pre_epochs);
    }
    free(slots);
    free(events);
    if (use_aio) nvme_aio_destroy(aio_ctx);
    return NULL;
}

/* ============================================================================
 * 3. Pre-Flight Benchmark, Integrity Sweep & Endurance Phases
 * ============================================================================ */

static void run_preflight_benchmark(nvme_device_t *dev, storm_preflight_t *out, bool fast_sim) {
    memset(out, 0, sizeof(*out));
    size_t seq_bs = 1048576; /* 1 MiB */
    if (seq_bs > dev->size_bytes) seq_bs = NVME_DEFAULT_BLOCK_SIZE;
    void *buf = nvme_alloc_aligned(seq_bs);
    if (!buf) return;

    int iters = fast_sim ? 16 : 64;
    uint64_t max_blocks = dev->num_blocks;
    uint64_t seq_blks = seq_bs / NVME_DEFAULT_BLOCK_SIZE;

    /* 1. Sequential Write (1 MiB, QD=1) */
    uint64_t t0 = nvme_now_us();
    uint64_t bytes = 0;
    for (int i = 0; i < iters; i++) {
        uint64_t lba = ((uint64_t)i * seq_blks) % (max_blocks >= seq_blks ? (max_blocks - seq_blks + 1) : 1);
        if (nvme_io_sync(dev, buf, seq_bs, lba * NVME_DEFAULT_BLOCK_SIZE, true, NULL) == (ssize_t)seq_bs)
            bytes += seq_bs;
    }
    double dt = (double)(nvme_now_us() - t0) / 1000000.0;
    out->seq_write_bw_mib_s = (dt > 0) ? ((double)bytes / (1024.0 * 1024.0)) / dt : 0.0;

    /* 2. Sequential Read (1 MiB, QD=1) */
    t0 = nvme_now_us();
    bytes = 0;
    for (int i = 0; i < iters; i++) {
        uint64_t lba = ((uint64_t)i * seq_blks) % (max_blocks >= seq_blks ? (max_blocks - seq_blks + 1) : 1);
        if (nvme_io_sync(dev, buf, seq_bs, lba * NVME_DEFAULT_BLOCK_SIZE, false, NULL) == (ssize_t)seq_bs)
            bytes += seq_bs;
    }
    dt = (double)(nvme_now_us() - t0) / 1000000.0;
    out->seq_read_bw_mib_s = (dt > 0) ? ((double)bytes / (1024.0 * 1024.0)) / dt : 0.0;

    /* 3. Random 4K Write & Read (QD=1) */
    uint64_t rng = 0x123456789ABCDEFULL;
    int r_iters = fast_sim ? 64 : 256;
    t0 = nvme_now_us();
    for (int i = 0; i < r_iters; i++) {
        uint64_t lba = nvme_xorshift64(&rng) % max_blocks;
        ssize_t unused = nvme_io_sync(dev, buf, NVME_DEFAULT_BLOCK_SIZE, lba * NVME_DEFAULT_BLOCK_SIZE, true, NULL);
        (void)unused;
    }
    dt = (double)(nvme_now_us() - t0) / 1000000.0;
    out->rand_4k_write_iops = (dt > 0) ? ((double)r_iters / dt) : 0.0;

    t0 = nvme_now_us();
    for (int i = 0; i < r_iters; i++) {
        uint64_t lba = nvme_xorshift64(&rng) % max_blocks;
        ssize_t unused = nvme_io_sync(dev, buf, NVME_DEFAULT_BLOCK_SIZE, lba * NVME_DEFAULT_BLOCK_SIZE, false, NULL);
        (void)unused;
    }
    dt = (double)(nvme_now_us() - t0) / 1000000.0;
    out->rand_4k_read_iops = (dt > 0) ? ((double)r_iters / dt) : 0.0;

    nvme_free_aligned(buf);
}

/* Executes a bounded workload phase across T partitioned worker threads */
static void execute_worker_phase(storm_shared_t *sh, int num_threads,
                                 uint32_t duration_sec, bool adaptive_ladder,
                                 int inject_nvme_resets, int inject_pcie_resets,
                                 storm_results_t *agg_res, const char *phase_label) {
    atomic_store(&sh->stop_flag, false);
    nvme_hist_init(&sh->interval_hist);

    storm_worker_t *workers = (storm_worker_t *)calloc((size_t)num_threads, sizeof(storm_worker_t));
    uint64_t blocks_per_thr = sh->total_lbas / (uint64_t)num_threads;

    for (int t = 0; t < num_threads; t++) {
        workers[t].thread_idx  = t;
        workers[t].shared      = sh;
        workers[t].lba_start   = (uint64_t)t * blocks_per_thr;
        workers[t].lba_end     = (t + 1 == num_threads) ? sh->total_lbas : ((uint64_t)(t + 1) * blocks_per_thr);
        workers[t].walk_cursor = (t % 2 == 0) ? workers[t].lba_start : (workers[t].lba_end - 1);
        workers[t].rng         = 0x5408AA00ULL ^ ((uint64_t)(t + 1) * 0x9E3779B97F4A7C15ULL);
    }

    if (adaptive_ladder) {
        pthread_rwlock_wrlock(&sh->cfg_lock);
        apply_adaptive_stage(&sh->dynamic_cfg, STORM_STAGE_DELUGE);
        pthread_rwlock_unlock(&sh->cfg_lock);
        atomic_store(&sh->current_stage, STORM_STAGE_DELUGE);
    }

    uint64_t start_us = nvme_now_us();
    for (int t = 0; t < num_threads; t++) {
        pthread_create(&workers[t].tid, NULL, storm_worker_entry, &workers[t]);
    }

    uint64_t total_us = (uint64_t)duration_sec * 1000000ULL;
    if (total_us == 0) total_us = 1000000ULL;

    int total_resets = inject_nvme_resets + inject_pcie_resets;
    int resets_done = 0;
    double prev_p99 = 0.0;
    int stage_steps = adaptive_ladder ? 5 : 1;
    uint64_t step_us = total_us / (uint64_t)stage_steps;
    if (step_us < 200000ULL) step_us = 200000ULL;

    for (int s = 0; s < stage_steps; s++) {
        if (adaptive_ladder) {
            storm_stage_t st = (storm_stage_t)(s + 1);
            pthread_rwlock_wrlock(&sh->cfg_lock);
            apply_adaptive_stage(&sh->dynamic_cfg, st);
            pthread_rwlock_unlock(&sh->cfg_lock);
            atomic_store(&sh->current_stage, (int)st);
            if ((int)st > agg_res->highest_stage_reached) {
                agg_res->highest_stage_reached = (int)st;
            }
        }

        uint64_t sub_wait = 0;
        while (sub_wait < step_us) {
            uint64_t chunk = (step_us - sub_wait > 25000ULL) ? 25000ULL : (step_us - sub_wait);
            nvme_sleep_us(chunk);
            sub_wait += chunk;

            uint64_t elapsed_now = nvme_now_us() - start_us;
            if (nvme_consume_external_reset_request()) {
                nvme_device_trigger_reset(sh->dev, RESET_NVME);
                double rec_ms = (double)atomic_load(&sh->dev->last_reset_recovery_us) / 1000.0;
                if (rec_ms > agg_res->max_reset_recovery_ms) agg_res->max_reset_recovery_ms = rec_ms;
                agg_res->avg_reset_recovery_ms += rec_ms;
                agg_res->nvme_resets_done++;
                resets_done++;
            } else if (total_resets > 0 && resets_done < total_resets) {
                uint64_t trig_at = ((uint64_t)(resets_done + 1) * total_us) / (uint64_t)(total_resets + 1);
                if (elapsed_now >= trig_at) {
                    nvme_reset_type_t rtype = (resets_done < inject_nvme_resets) ? RESET_NVME : RESET_PCIE;
                    nvme_device_trigger_reset(sh->dev, rtype);
                    double rec_ms = (double)atomic_load(&sh->dev->last_reset_recovery_us) / 1000.0;
                    if (rec_ms > agg_res->max_reset_recovery_ms) agg_res->max_reset_recovery_ms = rec_ms;
                    agg_res->avg_reset_recovery_ms += rec_ms;
                    if (rtype == RESET_NVME) agg_res->nvme_resets_done++;
                    else                     agg_res->pcie_resets_done++;
                    resets_done++;
                }
            }
        }

        if (adaptive_ladder) {
            nvme_lat_summary_t snap;
            nvme_hist_summarize(&sh->interval_hist, &snap);
            /* On P99 plateau or stage escalation, ramp QD by +32/thread up to 256 */
            if (prev_p99 == 0.0 || snap.p99_us <= prev_p99 * 1.10) {
                int cur_qd = atomic_load(&sh->current_qd);
                int next_qd = cur_qd + 32;
                if (next_qd > STORM_MAX_QD) next_qd = STORM_MAX_QD;
                atomic_store(&sh->current_qd, next_qd);
                if (next_qd > agg_res->peak_qd_per_thread) {
                    agg_res->peak_qd_per_thread = next_qd;
                }
            }
            prev_p99 = snap.p99_us;
        }
    }

    atomic_store(&sh->stop_flag, true);
    for (int t = 0; t < num_threads; t++) {
        pthread_join(workers[t].tid, NULL);
    }
    double phase_sec = (double)(nvme_now_us() - start_us) / 1000000.0;
    if (phase_sec <= 0.0) phase_sec = 0.001;

    uint64_t ph_ios = 0, ph_bytes = 0, ph_ver = 0, ph_err = 0;
    for (int t = 0; t < num_threads; t++) {
        storm_worker_t *w = &workers[t];
        agg_res->total_read_ios      += w->read_ios;
        agg_res->total_write_ios     += w->write_ios;
        agg_res->total_trim_ios      += w->trim_ios;
        agg_res->total_bytes_read    += w->bytes_read;
        agg_res->total_bytes_written += w->bytes_written;

        agg_res->random_ios          += w->random_ios;
        agg_res->hot_zone_ios        += w->hot_zone_ios;
        agg_res->erase_straddle_ios  += w->erase_straddle_ios;
        agg_res->burst_ios           += w->burst_ios;
        agg_res->waw_ios             += w->waw_ios;
        agg_res->overlay_ios         += w->overlay_ios;
        agg_res->seq_walk_ios        += w->seq_walk_ios;
        agg_res->small_bs_ios        += w->small_bs_ios;
        agg_res->normal_bs_ios       += w->normal_bs_ios;
        agg_res->large_bs_ios        += w->large_bs_ios;

        agg_res->lat_violations      += w->lat_violations;
        agg_res->reset_lat_exc       += w->reset_lat_exc;
        agg_res->io_errors           += w->io_errors;
        agg_res->reset_io_errors     += w->reset_io_errors;

        agg_res->verified_blocks     += w->verified_blocks;
        agg_res->miscompare_count    += w->miscompare_count;
        agg_res->stale_count         += w->stale_count;
        agg_res->misdirect_count     += w->misdirect_count;

        ph_ios   += w->read_ios + w->write_ios;
        ph_bytes += w->bytes_read + w->bytes_written;
        ph_ver   += w->verified_blocks;
        ph_err   += w->io_errors + w->miscompare_count + w->stale_count + w->misdirect_count;
    }

    if (agg_res->num_phases < 12) {
        nvme_lat_summary_t snap;
        nvme_hist_summarize(&sh->interval_hist, &snap);
        storm_phase_metric_t *pm = &agg_res->phases[agg_res->num_phases++];
        snprintf(pm->name, sizeof(pm->name), "%s", phase_label);
        pm->elapsed_sec = phase_sec;
        pm->iops        = (double)ph_ios / phase_sec;
        pm->bw_mib_s    = ((double)ph_bytes / (1024.0 * 1024.0)) / phase_sec;
        pm->p99_us      = snap.p99_us;
        pm->p999_us     = snap.p999_us;
        pm->verified    = ph_ver;
        pm->errors      = ph_err;
    }

    free(workers);
}

/* Phase 1: SNIA PTS WIPC Preconditioning (128 KiB SEQ writes, 2x capacity) */
static void run_phase1_preconditioning(storm_shared_t *sh, storm_results_t *agg_res, bool fast_sim) {
    uint64_t t0 = nvme_now_us();
    size_t bs = 131072; /* 128 KiB */
    uint64_t blks = bs / NVME_DEFAULT_BLOCK_SIZE;
    if (blks > sh->total_lbas) {
        blks = sh->total_lbas;
        bs = (size_t)(blks * NVME_DEFAULT_BLOCK_SIZE);
    }

    void *buf = nvme_alloc_aligned(bs);
    uint64_t passes = fast_sim ? 1 : 2; /* 2x capacity per SNIA PTS WIPC */
    uint64_t max_lbas = fast_sim ? (sh->total_lbas / 2 > blks ? sh->total_lbas / 2 : sh->total_lbas) : sh->total_lbas;
    uint64_t ios = 0, bytes = 0;

    for (uint64_t p = 0; p < passes; p++) {
        for (uint64_t lba = 0; lba + blks <= max_lbas; lba += blks) {
            uint64_t seq = atomic_fetch_add_explicit(&sh->global_seq, 1, memory_order_relaxed) + 1;
            storm_mark_write_begin(sh, lba, blks);
            nvme_stamp_buffer(buf, bs, lba, STORM_STAMP_MAGIC, seq,
                              sh->dev->drive_id, 0, sh->dynamic_cfg.pattern, 0);
            ssize_t r = nvme_io_sync(sh->dev, buf, bs, lba * NVME_DEFAULT_BLOCK_SIZE, true, NULL);
            bool ok = (r == (ssize_t)bs);
            storm_mark_write_end(sh, lba, blks, seq, 0, (uint16_t)sh->dynamic_cfg.pattern, ok);
            if (ok) {
                ios++;
                bytes += bs;
            } else {
                agg_res->io_errors++;
            }
        }
    }
    nvme_free_aligned(buf);

    double dt = (double)(nvme_now_us() - t0) / 1000000.0;
    if (dt <= 0.0) dt = 0.001;
    agg_res->total_write_ios     += ios;
    agg_res->total_bytes_written += bytes;

    if (agg_res->num_phases < 12) {
        storm_phase_metric_t *pm = &agg_res->phases[agg_res->num_phases++];
        snprintf(pm->name, sizeof(pm->name), "PHASE 1: Preconditioning (WIPC)");
        pm->elapsed_sec = dt;
        pm->iops        = (double)ios / dt;
        pm->bw_mib_s    = ((double)bytes / (1024.0 * 1024.0)) / dt;
    }
}

/* Phase 6: Read-Only Full-Capacity Integrity Sweep */
static void run_phase6_integrity_sweep(storm_shared_t *sh, int passes, storm_results_t *agg_res) {
    uint64_t t0 = nvme_now_us();
    size_t bs = 131072; /* 128 KiB */
    uint64_t blks = bs / NVME_DEFAULT_BLOCK_SIZE;
    if (blks > sh->total_lbas) {
        blks = sh->total_lbas;
        bs = (size_t)(blks * NVME_DEFAULT_BLOCK_SIZE);
    }

    uint8_t *buf = (uint8_t *)nvme_alloc_aligned(bs);
    uint64_t *epochs = (uint64_t *)calloc(blks, sizeof(uint64_t));
    uint64_t ios = 0, bytes = 0, verified = 0, errs = 0;
    char detail[256];

    for (int p = 0; p < passes; p++) {
        for (uint64_t lba = 0; lba + blks <= sh->total_lbas; lba += blks) {
            storm_capture_epochs(sh, lba, blks, epochs);
            ssize_t r = nvme_io_sync(sh->dev, buf, bs, lba * NVME_DEFAULT_BLOCK_SIZE, false, NULL);
            if (r != (ssize_t)bs) {
                agg_res->io_errors++;
                errs++;
                continue;
            }
            ios++;
            bytes += bs;

            for (uint64_t b = 0; b < blks; b++) {
                detail[0] = '\0';
                nvme_verify_result_t vres = nvme_verify_block_4k(
                    buf + b * NVME_DEFAULT_BLOCK_SIZE, lba + b,
                    STORM_STAMP_MAGIC, sh->lba_table, sh->total_lbas,
                    epochs[b], detail, sizeof(detail));
                if (vres == VERIFY_OK) {
                    verified++;
                    agg_res->verified_blocks++;
                } else if (vres == VERIFY_CORRUPT) {
                    agg_res->miscompare_count++;
                    errs++;
                    record_storm_error(sh, detail);
                } else if (vres == VERIFY_STALE) {
                    agg_res->stale_count++;
                    errs++;
                    record_storm_error(sh, detail);
                } else if (vres == VERIFY_MISDIRECT) {
                    agg_res->misdirect_count++;
                    errs++;
                    record_storm_error(sh, detail);
                }
            }
        }
    }

    free(epochs);
    nvme_free_aligned(buf);

    double dt = (double)(nvme_now_us() - t0) / 1000000.0;
    if (dt <= 0.0) dt = 0.001;
    agg_res->total_read_ios   += ios;
    agg_res->total_bytes_read += bytes;

    if (agg_res->num_phases < 12) {
        storm_phase_metric_t *pm = &agg_res->phases[agg_res->num_phases++];
        snprintf(pm->name, sizeof(pm->name), "PHASE 6: Integrity Sweep");
        pm->elapsed_sec = dt;
        pm->iops        = (double)ios / dt;
        pm->bw_mib_s    = ((double)bytes / (1024.0 * 1024.0)) / dt;
        pm->verified    = verified;
        pm->errors      = errs;
    }
}

/* ============================================================================
 * 4. Top-Level NVMe Storm Runner & JSON Exporter
 * ============================================================================ */

int storm_run(const storm_config_t *cfg, storm_results_t *results_out) {
    memset(results_out, 0, sizeof(*results_out));

    nvme_device_t dev;
    int rc = nvme_device_open(&dev, cfg->device_path, 0, cfg->sim_size_mb, true);
    if (rc < 0) {
        fprintf(stderr, "[NVME_STORM] Failed to open %s: %s\n", cfg->device_path, strerror(-rc));
        return rc;
    }
    nvme_device_set_io_mode(&dev, cfg->io_mode);

    nvme_register_signal_handlers();
    nvme_tune_system(&dev, !cfg->no_tune);

    storm_shared_t shared;
    memset(&shared, 0, sizeof(shared));
    shared.dev         = &dev;
    shared.total_lbas  = dev.num_blocks;
    shared.dynamic_cfg = *cfg;
    atomic_store(&shared.current_qd, cfg->qd);
    pthread_rwlock_init(&shared.cfg_lock, NULL);
    pthread_mutex_init(&shared.err_lock, NULL);
    nvme_hist_init(&shared.write_hist);
    nvme_hist_init(&shared.read_hist);
    nvme_hist_init(&shared.interval_hist);

    shared.lba_table = (nvme_lba_state_t *)calloc(shared.total_lbas, sizeof(nvme_lba_state_t));
    if (!shared.lba_table) {
        nvme_device_close(&dev);
        return -ENOMEM;
    }

    results_out->peak_qd_per_thread = cfg->qd;
    uint64_t overall_start_us = nvme_now_us();

    if (cfg->endurance) {
        /* Pre-Flight Fresh Benchmark */
        run_preflight_benchmark(&dev, &results_out->preflight_fresh, cfg->fast_sim);

        /* PHASE 1: Preconditioning */
        run_phase1_preconditioning(&shared, results_out, cfg->fast_sim);

        /* Post-Preconditioning Steady-State Benchmark (before stamping table starts) */
        run_preflight_benchmark(&dev, &results_out->preflight_post_precon, cfg->fast_sim);
        if (results_out->preflight_fresh.seq_write_bw_mib_s > 0.0) {
            results_out->preflight_post_precon.degrad_seq_write_pct =
                100.0 * (1.0 - (results_out->preflight_post_precon.seq_write_bw_mib_s /
                                results_out->preflight_fresh.seq_write_bw_mib_s));
        }

        /* Re-stamp Phase 1 blocks so all preconditioned LBAs have valid integrity stamps */
        memset(shared.lba_table, 0, shared.total_lbas * sizeof(nvme_lba_state_t));
        run_phase1_preconditioning(&shared, results_out, cfg->fast_sim);
        results_out->num_phases--; /* Keep Phase 1 as single entry */

        /* PHASE 2: 5-Stage Adaptive Stress */
        uint32_t soak_sec = cfg->stress_soak_sec > 0 ? cfg->stress_soak_sec : 2;
        execute_worker_phase(&shared, cfg->threads, soak_sec, true, 0, 0,
                             results_out, "PHASE 2: Adaptive Stress (5-Stage)");

        /* PHASE 3: Sequential Walk (Fwd/Bkwd alternating, 128 KiB, 50/50 R/W) */
        pthread_rwlock_wrlock(&shared.cfg_lock);
        shared.dynamic_cfg = *cfg;
        shared.dynamic_cfg.seq_walk = true;
        pthread_rwlock_unlock(&shared.cfg_lock);
        atomic_store(&shared.current_qd, cfg->qd);
        execute_worker_phase(&shared, cfg->threads, (uint32_t)cfg->walk_passes, false, 0, 0,
                             results_out, "PHASE 3: Sequential Walk");

        /* PHASE 4: NVMe Controller Resets while random I/O in-flight */
        pthread_rwlock_wrlock(&shared.cfg_lock);
        shared.dynamic_cfg = *cfg;
        shared.dynamic_cfg.seq_walk = false;
        pthread_rwlock_unlock(&shared.cfg_lock);
        execute_worker_phase(&shared, cfg->threads, 1, false, cfg->nvme_resets, 0,
                             results_out, "PHASE 4: NVMe Controller Resets");

        /* PHASE 5: PCIe Hot-Plug Resets while random I/O in-flight */
        execute_worker_phase(&shared, cfg->threads, 1, false, 0, cfg->pcie_resets,
                             results_out, "PHASE 5: PCIe Hot-Plug Resets");

        /* PHASE 6: Full-Capacity Read-Only Integrity Sweep */
        run_phase6_integrity_sweep(&shared, cfg->sweep_passes, results_out);
    } else if (cfg->adaptive) {
        execute_worker_phase(&shared, cfg->threads, cfg->duration_sec, true,
                             cfg->nvme_resets, cfg->pcie_resets,
                             results_out, "ADAPTIVE (DELUGE..HURRICANE)");
    } else {
        execute_worker_phase(&shared, cfg->threads, cfg->duration_sec, false,
                             cfg->nvme_resets, cfg->pcie_resets,
                             results_out, "STANDALONE STRESS");
    }

    uint64_t overall_end_us = nvme_now_us();
    results_out->elapsed_sec = (double)(overall_end_us - overall_start_us) / 1000000.0;
    if (results_out->elapsed_sec <= 0.0) results_out->elapsed_sec = 0.001;

    uint64_t total_ios = results_out->total_read_ios + results_out->total_write_ios;
    uint64_t total_bytes = results_out->total_bytes_read + results_out->total_bytes_written;
    results_out->total_iops     = (double)total_ios / results_out->elapsed_sec;
    results_out->total_bw_mib_s = ((double)total_bytes / (1024.0 * 1024.0)) / results_out->elapsed_sec;

    uint64_t tot_resets = results_out->nvme_resets_done + results_out->pcie_resets_done;
    if (tot_resets > 0) {
        results_out->avg_reset_recovery_ms /= (double)tot_resets;
    }
    results_out->cdb_cmds_issued = atomic_load(&dev.cdb_cmds_issued);

    nvme_hist_summarize(&shared.write_hist, &results_out->write_lat);
    nvme_hist_summarize(&shared.read_hist,  &results_out->read_lat);
    snprintf(results_out->first_error_detail, sizeof(results_out->first_error_detail),
             "%s", shared.first_error);

    results_out->passed = (results_out->miscompare_count == 0 &&
                           results_out->stale_count == 0 &&
                           results_out->misdirect_count == 0 &&
                           results_out->io_errors == 0);

    if (cfg->json_out[0] != '\0') {
        storm_write_json_report(cfg->json_out, cfg, results_out);
    }

    free(shared.lba_table);
    pthread_rwlock_destroy(&shared.cfg_lock);
    pthread_mutex_destroy(&shared.err_lock);
    nvme_device_close(&dev);
    return 0;
}

int storm_write_json_report(const char *path, const storm_config_t *cfg,
                            const storm_results_t *res) {
    FILE *fp = fopen(path, "w");
    if (!fp) return -errno;

    fprintf(fp, "{\n");
    fprintf(fp, "  \"suite\": \"nvme_storm\",\n");
    fprintf(fp, "  \"version\": \"2.0\",\n");
    fprintf(fp, "  \"passed\": %s,\n", res->passed ? "true" : "false");
    fprintf(fp, "  \"device\": \"%s\",\n", cfg->device_path);
    fprintf(fp, "  \"io_mode\": \"%s\",\n", cfg->io_mode == IO_MODE_CDB ? "cdb" : "block");
    fprintf(fp, "  \"implementer\": \"%s\",\n", cfg->io_mode == IO_MODE_CDB ? "nvme_scsi_implementer" : "linux_block_aio");
    fprintf(fp, "  \"mode\": \"%s\",\n",
            cfg->endurance ? "endurance" : (cfg->adaptive ? "adaptive" : "standalone"));
    fprintf(fp, "  \"threads\": %d,\n", cfg->threads);
    fprintf(fp, "  \"initial_qd\": %d,\n", cfg->qd);
    fprintf(fp, "  \"peak_qd_per_thread\": %d,\n", res->peak_qd_per_thread);
    fprintf(fp, "  \"highest_stage_reached\": \"%s\",\n",
            storm_stage_name((storm_stage_t)res->highest_stage_reached));
    fprintf(fp, "  \"elapsed_sec\": %.3f,\n", res->elapsed_sec);
    fprintf(fp, "  \"metrics\": {\n");
    fprintf(fp, "    \"total_iops\": %.2f,\n", res->total_iops);
    fprintf(fp, "    \"total_bw_mib_s\": %.2f,\n", res->total_bw_mib_s);
    fprintf(fp, "    \"total_read_ios\": %llu,\n", (unsigned long long)res->total_read_ios);
    fprintf(fp, "    \"total_write_ios\": %llu,\n", (unsigned long long)res->total_write_ios);
    fprintf(fp, "    \"total_trim_ios\": %llu,\n", (unsigned long long)res->total_trim_ios);
    fprintf(fp, "    \"random_ios\": %llu,\n", (unsigned long long)res->random_ios);
    fprintf(fp, "    \"hot_zone_ios\": %llu,\n", (unsigned long long)res->hot_zone_ios);
    fprintf(fp, "    \"erase_straddle_ios\": %llu,\n", (unsigned long long)res->erase_straddle_ios);
    fprintf(fp, "    \"burst_ios\": %llu,\n", (unsigned long long)res->burst_ios);
    fprintf(fp, "    \"waw_ios\": %llu,\n", (unsigned long long)res->waw_ios);
    fprintf(fp, "    \"overlay_ios\": %llu,\n", (unsigned long long)res->overlay_ios);
    fprintf(fp, "    \"seq_walk_ios\": %llu,\n", (unsigned long long)res->seq_walk_ios);
    fprintf(fp, "    \"small_bs_ios\": %llu,\n", (unsigned long long)res->small_bs_ios);
    fprintf(fp, "    \"normal_bs_ios\": %llu,\n", (unsigned long long)res->normal_bs_ios);
    fprintf(fp, "    \"large_bs_ios\": %llu\n", (unsigned long long)res->large_bs_ios);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"latency_us\": {\n");
    fprintf(fp, "    \"write\": {\"min\": %.1f, \"avg\": %.1f, \"max\": %.1f, \"p99\": %.1f, \"p999\": %.1f},\n",
            res->write_lat.min_us, res->write_lat.avg_us, res->write_lat.max_us,
            res->write_lat.p99_us, res->write_lat.p999_us);
    fprintf(fp, "    \"read\": {\"min\": %.1f, \"avg\": %.1f, \"max\": %.1f, \"p99\": %.1f, \"p999\": %.1f}\n",
            res->read_lat.min_us, res->read_lat.avg_us, res->read_lat.max_us,
            res->read_lat.p99_us, res->read_lat.p999_us);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"anomalies\": {\n");
    fprintf(fp, "    \"violations\": %llu,\n", (unsigned long long)res->lat_violations);
    fprintf(fp, "    \"reset_lat_exc\": %llu,\n", (unsigned long long)res->reset_lat_exc);
    fprintf(fp, "    \"io_errors\": %llu,\n", (unsigned long long)res->io_errors);
    fprintf(fp, "    \"reset_io_err\": %llu\n", (unsigned long long)res->reset_io_errors);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"integrity\": {\n");
    fprintf(fp, "    \"verified\": %llu,\n", (unsigned long long)res->verified_blocks);
    fprintf(fp, "    \"miscompare\": %llu,\n", (unsigned long long)res->miscompare_count);
    fprintf(fp, "    \"stale\": %llu,\n", (unsigned long long)res->stale_count);
    fprintf(fp, "    \"misdirect\": %llu,\n", (unsigned long long)res->misdirect_count);
    fprintf(fp, "    \"nvme_resets_done\": %llu,\n", (unsigned long long)res->nvme_resets_done);
    fprintf(fp, "    \"pcie_resets_done\": %llu,\n", (unsigned long long)res->pcie_resets_done);
    fprintf(fp, "    \"avg_reset_recovery_ms\": %.2f,\n", res->avg_reset_recovery_ms);
    fprintf(fp, "    \"max_reset_recovery_ms\": %.2f,\n", res->max_reset_recovery_ms);
    fprintf(fp, "    \"first_error_detail\": \"%s\"\n", res->first_error_detail);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"preflight\": {\n");
    fprintf(fp, "    \"fresh_seq_write_mib_s\": %.2f,\n", res->preflight_fresh.seq_write_bw_mib_s);
    fprintf(fp, "    \"fresh_seq_read_mib_s\": %.2f,\n", res->preflight_fresh.seq_read_bw_mib_s);
    fprintf(fp, "    \"fresh_rand_4k_write_iops\": %.1f,\n", res->preflight_fresh.rand_4k_write_iops);
    fprintf(fp, "    \"fresh_rand_4k_read_iops\": %.1f,\n", res->preflight_fresh.rand_4k_read_iops);
    fprintf(fp, "    \"post_precon_seq_write_mib_s\": %.2f,\n", res->preflight_post_precon.seq_write_bw_mib_s);
    fprintf(fp, "    \"degrad_seq_write_pct\": %.2f\n", res->preflight_post_precon.degrad_seq_write_pct);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"phases\": [\n");
    for (int i = 0; i < res->num_phases; i++) {
        const storm_phase_metric_t *p = &res->phases[i];
        fprintf(fp, "    {\"name\": \"%s\", \"elapsed_sec\": %.3f, \"iops\": %.1f, \"bw_mib_s\": %.2f, \"p99_us\": %.1f, \"verified\": %llu, \"errors\": %llu}%s\n",
                p->name, p->elapsed_sec, p->iops, p->bw_mib_s, p->p99_us,
                (unsigned long long)p->verified, (unsigned long long)p->errors,
                (i + 1 < res->num_phases) ? "," : "");
    }
    fprintf(fp, "  ]\n");
    fprintf(fp, "}\n");
    fclose(fp);
    return 0;
}

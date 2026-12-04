#define _GNU_SOURCE
#include "nvmestress_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/fs.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>

static volatile sig_atomic_t g_ext_reset_pending = 0;

static void nvme_sigusr1_handler(int sig) {
    (void)sig;
    g_ext_reset_pending = 1;
}

void nvme_register_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = nvme_sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
}

bool nvme_consume_external_reset_request(void) {
    if (g_ext_reset_pending) {
        g_ext_reset_pending = 0;
        return true;
    }
    return false;
}

#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE  0x01
#endif

/* ============================================================================
 * 1. Linux Kernel AIO Syscall Wrappers
 * ============================================================================ */

int nvme_aio_setup(unsigned nr_events, aio_context_t *ctx_out) {
    *ctx_out = 0;
    long ret = syscall(__NR_io_setup, nr_events, ctx_out);
    return (ret < 0) ? -errno : 0;
}

int nvme_aio_destroy(aio_context_t ctx) {
    long ret = syscall(__NR_io_destroy, ctx);
    return (ret < 0) ? -errno : 0;
}

int nvme_aio_submit(aio_context_t ctx, long nr, struct iocb **iocbpp) {
    long ret = syscall(__NR_io_submit, ctx, nr, iocbpp);
    return (ret < 0) ? -errno : (int)ret;
}

int nvme_aio_getevents(aio_context_t ctx, long min_nr, long nr,
                       struct io_event *events, struct timespec *timeout) {
    long ret = syscall(__NR_io_getevents, ctx, min_nr, nr, events, timeout);
    return (ret < 0) ? -errno : (int)ret;
}

/* ============================================================================
 * 2. Time & Fast PRNG Utilities
 * ============================================================================ */

uint64_t nvme_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t nvme_now_us(void) {
    return nvme_now_ns() / 1000ULL;
}

void nvme_sleep_us(uint64_t us) {
    if (us == 0) return;
    struct timespec ts;
    ts.tv_sec  = (time_t)(us / 1000000ULL);
    ts.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
    nanosleep(&ts, NULL);
}

uint64_t nvme_xorshift64(uint64_t *state) {
    uint64_t x = *state;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

uint64_t nvme_rand_range(uint64_t *state, uint64_t min_val, uint64_t max_val) {
    if (max_val <= min_val) return min_val;
    uint64_t span = max_val - min_val + 1;
    return min_val + (nvme_xorshift64(state) % span);
}

/* ============================================================================
 * 3. Device Lifecycle, Safety Guards, TRIM & Bus Resets
 * ============================================================================ */

static bool is_device_mounted(const char *path) {
    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp) return false;
    char dev[256], mnt[256], fstype[64], opts[256];
    int freq, passno;
    bool mounted = false;
    while (fscanf(fp, "%255s %255s %63s %255s %d %d\n",
                  dev, mnt, fstype, opts, &freq, &passno) == 6) {
        if (strcmp(dev, path) == 0) {
            mounted = true;
            break;
        }
    }
    fclose(fp);
    return mounted;
}

static void detect_nvme_sysfs(nvme_device_t *dev) {
    dev->numa_node = 0;
    dev->nvme_ctrl_path[0] = '\0';
    dev->pci_bdf[0] = '\0';

    const char *base = strrchr(dev->path, '/');
    base = base ? base + 1 : dev->path;

    /* Match nvmeXnY -> nvmeX */
    int ctrl_id = -1;
    if (sscanf(base, "nvme%d", &ctrl_id) == 1 && ctrl_id >= 0) {
        dev->is_nvme_dev = true;
        snprintf(dev->nvme_ctrl_path, sizeof(dev->nvme_ctrl_path),
                 "/sys/class/nvme/nvme%d", ctrl_id);

        char numa_file[300];
        snprintf(numa_file, sizeof(numa_file), "%s/numa_node", dev->nvme_ctrl_path);
        FILE *f = fopen(numa_file, "r");
        if (f) {
            if (fscanf(f, "%d", &dev->numa_node) != 1 || dev->numa_node < 0)
                dev->numa_node = 0;
            fclose(f);
        }

        char dev_link[300], resolved[512];
        snprintf(dev_link, sizeof(dev_link), "%s/device", dev->nvme_ctrl_path);
        ssize_t len = readlink(dev_link, resolved, sizeof(resolved) - 1);
        if (len > 0) {
            resolved[len] = '\0';
            const char *bdf = strrchr(resolved, '/');
            if (bdf && bdf[1]) {
                snprintf(dev->pci_bdf, sizeof(dev->pci_bdf), "%s", bdf + 1);
            }
        }
    }
}

int nvme_device_open(nvme_device_t *dev, const char *path, uint16_t drive_id,
                     uint64_t sim_size_mb, bool allow_o_direct) {
    memset(dev, 0, sizeof(*dev));
    snprintf(dev->path, sizeof(dev->path), "%s", path);
    dev->drive_id = drive_id;
    dev->block_size = NVME_DEFAULT_BLOCK_SIZE;
    pthread_mutex_init(&dev->reset_lock, NULL);

    struct stat st;
    bool exists = (stat(path, &st) == 0);

    if (exists && S_ISBLK(st.st_mode)) {
        if (is_device_mounted(path)) {
            fprintf(stderr, "[ERROR] Refusing to run destructive I/O on mounted block device: %s\n", path);
            return -EBUSY;
        }
        dev->is_block_dev = true;
        int flags = O_RDWR | (allow_o_direct ? O_DIRECT : 0);
        dev->fd = open(path, flags);
        if (dev->fd < 0 && allow_o_direct) {
            flags = O_RDWR;
            dev->fd = open(path, flags);
            dev->use_o_direct = false;
        } else {
            dev->use_o_direct = allow_o_direct;
        }
        if (dev->fd < 0) return -errno;

        uint64_t blk_bytes = 0;
        if (ioctl(dev->fd, BLKGETSIZE64, &blk_bytes) < 0) {
            close(dev->fd);
            return -errno;
        }
        /* Cap active test window on multi-TB drives so per-4K verification table stays bounded in RAM.
         * Default active window cap on block devices is 4 GiB (1M 4KiB blocks = 24 MiB RAM per drive),
         * or user-specified --sim-size / --window-mb if provided. */
        uint64_t max_win_bytes = (sim_size_mb > 0 ? sim_size_mb : 4096ULL) * 1024ULL * 1024ULL;
        dev->size_bytes = (blk_bytes > max_win_bytes) ? max_win_bytes : blk_bytes;
        detect_nvme_sysfs(dev);
    } else {
        /* Regular file / simulation backend */
        dev->is_block_dev = false;
        dev->is_nvme_dev = false;
        uint64_t target_bytes = (sim_size_mb > 0 ? sim_size_mb : 64ULL) * 1024ULL * 1024ULL;
        if (exists && S_ISREG(st.st_mode) && st.st_size > 0 && sim_size_mb == 0) {
            target_bytes = (uint64_t)st.st_size;
        }

        int flags = O_RDWR | O_CREAT | (allow_o_direct ? O_DIRECT : 0);
        dev->fd = open(path, flags, 0644);
        if (dev->fd < 0 && allow_o_direct) {
            /* tmpfs or certain fs may reject O_DIRECT; fall back gracefully */
            dev->fd = open(path, O_RDWR | O_CREAT, 0644);
            dev->use_o_direct = false;
        } else {
            dev->use_o_direct = allow_o_direct;
        }
        if (dev->fd < 0) return -errno;

        if (ftruncate(dev->fd, (off_t)target_bytes) < 0) {
            close(dev->fd);
            return -errno;
        }
        dev->size_bytes = target_bytes;
    }

    dev->num_blocks = dev->size_bytes / dev->block_size;
    return 0;
}

void nvme_device_close(nvme_device_t *dev) {
    if (dev->fd >= 0) {
        close(dev->fd);
        dev->fd = -1;
    }
    pthread_mutex_destroy(&dev->reset_lock);
}

int nvme_device_trim(nvme_device_t *dev, uint64_t offset_bytes, uint64_t len_bytes) {
    if (dev->is_block_dev) {
        uint64_t range[2] = { offset_bytes, len_bytes };
        if (ioctl(dev->fd, BLKDISCARD, &range) < 0) {
            return -errno;
        }
        return 0;
    } else {
        /* Emulate TRIM via hole punch on simulation file */
        if (fallocate(dev->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                      (off_t)offset_bytes, (off_t)len_bytes) < 0) {
            return 0; /* Non-fatal if underlying fs doesn't support punch hole */
        }
        return 0;
    }
}

static int write_sysfs_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, val, strlen(val));
    int err = (n < 0) ? -errno : 0;
    close(fd);
    return err;
}

int nvme_device_trigger_reset(nvme_device_t *dev, nvme_reset_type_t reset_type) {
    if (reset_type == RESET_NONE) return 0;

    pthread_mutex_lock(&dev->reset_lock);
    uint64_t start_us = nvme_now_us();
    atomic_store(&dev->reset_in_progress, true);
    /* Grace window of 500ms after reset completion for in-flight completions */
    atomic_store(&dev->reset_window_until_ns, nvme_now_ns() + 2000000000ULL);

    int rc = 0;
    if (dev->is_nvme_dev && dev->nvme_ctrl_path[0] != '\0') {
        if (reset_type == RESET_NVME) {
            char reset_path[300], state_path[300], state_buf[64];
            snprintf(reset_path, sizeof(reset_path), "%s/reset_controller", dev->nvme_ctrl_path);
            snprintf(state_path, sizeof(state_path), "%s/state", dev->nvme_ctrl_path);
            rc = write_sysfs_str(reset_path, "1\n");
            /* Poll up to 20 seconds (1000 x 20ms) matching Merlin's "Queue not ready after 20 seconds" check */
            bool recovered = false;
            for (int i = 0; i < 1000; i++) {
                nvme_sleep_us(20000);
                bool is_live = true;
                FILE *sf = fopen(state_path, "r");
                if (sf) {
                    if (fgets(state_buf, sizeof(state_buf), sf)) {
                        is_live = (strncmp(state_buf, "live", 4) == 0);
                    }
                    fclose(sf);
                }
                if (is_live && access(dev->path, R_OK | W_OK) == 0) {
                    int flags = O_RDWR | (dev->use_o_direct ? O_DIRECT : 0);
                    int new_fd = open(dev->path, flags);
                    if (new_fd >= 0) {
                        dup2(new_fd, dev->fd);
                        close(new_fd);
                        recovered = true;
                        break;
                    }
                }
            }
            if (!recovered) {
                fprintf(stderr, "[ERROR] %s: Queue not ready after 20 seconds following nvme_reset\n", dev->path);
                atomic_fetch_add(&dev->reset_timeout_errors, 1);
                rc = -ETIMEDOUT;
            }
        } else if (reset_type == RESET_PCIE && dev->pci_bdf[0] != '\0') {
            char remove_path[300];
            snprintf(remove_path, sizeof(remove_path),
                     "/sys/bus/pci/devices/%s/remove", dev->pci_bdf);
            rc = write_sysfs_str(remove_path, "1\n");
            nvme_sleep_us(100000);
            rc = write_sysfs_str("/sys/bus/pci/rescan", "1\n");
            for (int i = 0; i < 150; i++) {
                nvme_sleep_us(20000);
                if (access(dev->path, R_OK | W_OK) == 0) {
                    int flags = O_RDWR | (dev->use_o_direct ? O_DIRECT : 0);
                    int new_fd = open(dev->path, flags);
                    if (new_fd >= 0) {
                        dup2(new_fd, dev->fd);
                        close(new_fd);
                        break;
                    }
                }
            }
        }
    } else {
        /* Simulation mode: emulate controller/PCIe reset window (~15ms) */
        nvme_sleep_us(reset_type == RESET_PCIE ? 25000 : 12000);
        rc = 0;
    }

    uint64_t elapsed_us = nvme_now_us() - start_us;
    atomic_store(&dev->last_reset_recovery_us, elapsed_us);
    atomic_fetch_add(&dev->reset_count, 1);
    atomic_store(&dev->reset_window_until_ns, nvme_now_ns() + 250000000ULL);
    atomic_store(&dev->reset_in_progress, false);
    pthread_mutex_unlock(&dev->reset_lock);
    return rc;
}

int nvme_pin_thread_to_numa(int numa_node, int thread_idx) {
    (void)numa_node;
    long nprocs = sysconf(_SC_NPROCESSORS_ONLN);
    if (nprocs <= 0) return -1;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(thread_idx % nprocs, &cpuset);
    return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
}

int nvme_tune_system(nvme_device_t *dev, bool enable) {
    if (!enable || !dev->is_block_dev) return 0;
    const char *base = strrchr(dev->path, '/');
    base = base ? base + 1 : dev->path;

    char sched_path[600], merge_path[600];
    snprintf(sched_path, sizeof(sched_path), "/sys/block/%s/queue/scheduler", base);
    snprintf(merge_path, sizeof(merge_path), "/sys/block/%s/queue/nomerges", base);

    write_sysfs_str(sched_path, "none");
    write_sysfs_str(merge_path, "2");
    write_sysfs_str("/proc/sys/fs/aio-max-nr", "1048576");
    return 0;
}

/* ============================================================================
 * 4. Aligned DMA Buffers & Deterministic Stamp / Verification Engine
 * ============================================================================ */

void *nvme_alloc_aligned(size_t size_bytes) {
    void *ptr = NULL;
    size_t aligned_sz = (size_bytes + 4095ULL) & ~4095ULL;
    if (posix_memalign(&ptr, 4096, aligned_sz) != 0) {
        return NULL;
    }
    memset(ptr, 0, aligned_sz);
    return ptr;
}

void nvme_free_aligned(void *ptr) {
    free(ptr);
}

static uint64_t compute_fnv1a_64(const void *data, size_t len) {
    const uint64_t *words = (const uint64_t *)data;
    size_t nwords = len / sizeof(uint64_t);
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < nwords; i++) {
        hash ^= words[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

static void fill_4k_payload(uint8_t *block_ptr, uint64_t lba, uint64_t seq,
                            nvme_pattern_t pattern) {
    uint64_t *words = (uint64_t *)(block_ptr + sizeof(nvme_block_stamp_t));
    size_t num_words = (NVME_DEFAULT_BLOCK_SIZE - sizeof(nvme_block_stamp_t)) / sizeof(uint64_t);

    if (pattern == PATTERN_CHECKER) {
        for (size_t i = 0; i < num_words; i++) {
            words[i] = ((i + seq) & 1) ? 0xAAAAAAAAAAAAAAAAULL : 0x5555555555555555ULL;
        }
    } else if (pattern == PATTERN_WORST_NAND) {
        uint64_t v = (seq & 1) ? 0xFFFFFFFFFFFFFFFFULL : 0x0000000000000000ULL;
        for (size_t i = 0; i < num_words; i++) {
            words[i] = v;
        }
    } else if (pattern == PATTERN_COMPRESS) {
        uint64_t v = 0x4E564D4553545253ULL ^ lba ^ seq;
        for (size_t i = 0; i < num_words; i++) {
            words[i] = v;
        }
    } else {
        /* PATTERN_RANDOM: deterministic XOR-seeded stream from (lba, seq) */
        uint64_t seed = (lba * 0x9E3779B97F4A7C15ULL) ^ (seq * 0xBF58476D1CE4E5B9ULL) ^ 0x94D049BB133111EBULL;
        for (size_t i = 0; i < num_words; i++) {
            words[i] = nvme_xorshift64(&seed);
        }
    }
}

void nvme_stamp_buffer(void *buf, size_t io_size, uint64_t start_lba,
                       uint64_t magic, uint64_t seq, uint16_t drive_id,
                       uint16_t thread_id, nvme_pattern_t pattern, uint32_t flags) {
    size_t num_blocks = io_size / NVME_DEFAULT_BLOCK_SIZE;
    uint8_t *base = (uint8_t *)buf;
    uint64_t now = nvme_now_ns();

    for (size_t b = 0; b < num_blocks; b++) {
        uint8_t *blk = base + b * NVME_DEFAULT_BLOCK_SIZE;
        uint64_t lba = start_lba + b;

        fill_4k_payload(blk, lba, seq, pattern);

        nvme_block_stamp_t *hdr = (nvme_block_stamp_t *)blk;
        hdr->magic        = magic;
        hdr->lba          = lba;
        hdr->seq          = seq;
        hdr->io_size      = (uint32_t)io_size;
        hdr->drive_id     = drive_id;
        hdr->thread_id    = thread_id;
        hdr->pattern      = (uint32_t)pattern;
        hdr->flags        = flags;
        hdr->timestamp_ns = now;
        hdr->payload_crc  = compute_fnv1a_64(blk + sizeof(nvme_block_stamp_t),
                                             NVME_DEFAULT_BLOCK_SIZE - sizeof(nvme_block_stamp_t));
        hdr->header_crc   = compute_fnv1a_64(hdr, 56);
    }
}

nvme_verify_result_t nvme_verify_block_4k(const void *block_buf, uint64_t expected_lba,
                                          uint64_t expected_magic,
                                          const nvme_lba_state_t *lba_table,
                                          uint64_t total_lbas,
                                          uint64_t pre_read_epoch,
                                          char *err_detail, size_t err_detail_len) {
    if (expected_lba >= total_lbas) return VERIFY_OK;

    uint32_t active = atomic_load_explicit(&lba_table[expected_lba].active_writers, memory_order_acquire);
    uint64_t post_epoch = atomic_load_explicit(&lba_table[expected_lba].write_epoch, memory_order_acquire);
    uint64_t expected_seq = atomic_load_explicit(&lba_table[expected_lba].seq, memory_order_acquire);

    /* If a writer is currently active OR any write started/finished while this read was in flight */
    if (active > 0 || post_epoch != pre_read_epoch || (pre_read_epoch & 1ULL)) {
        return VERIFY_TORN_SKIP;
    }
    if (expected_seq == 0) {
        return VERIFY_UNWRITTEN;
    }

    const uint8_t *blk = (const uint8_t *)block_buf;
    const nvme_block_stamp_t *hdr = (const nvme_block_stamp_t *)blk;

    /* Re-check if a writer started while we were inspecting the buffer */
    if (atomic_load_explicit(&lba_table[expected_lba].active_writers, memory_order_acquire) > 0 ||
        atomic_load_explicit(&lba_table[expected_lba].write_epoch, memory_order_acquire) != post_epoch) {
        return VERIFY_TORN_SKIP;
    }

    if (hdr->magic != expected_magic) {
        if (err_detail) {
            snprintf(err_detail, err_detail_len,
                     "LBA %llu magic mismatch: got 0x%llx expected 0x%llx (expected_seq=%llu)",
                     (unsigned long long)expected_lba,
                     (unsigned long long)hdr->magic,
                     (unsigned long long)expected_magic,
                     (unsigned long long)expected_seq);
        }
        return VERIFY_CORRUPT;
    }

    uint64_t calc_hdr_crc = compute_fnv1a_64(hdr, 56);
    if (hdr->header_crc != calc_hdr_crc) {
        if (err_detail) {
            snprintf(err_detail, err_detail_len,
                     "LBA %llu header CRC mismatch: got 0x%llx expected 0x%llx",
                     (unsigned long long)expected_lba,
                     (unsigned long long)hdr->header_crc,
                     (unsigned long long)calc_hdr_crc);
        }
        return VERIFY_CORRUPT;
    }

    if (hdr->lba != expected_lba) {
        if (err_detail) {
            snprintf(err_detail, err_detail_len,
                     "LBA %llu misdirected I/O: stamp has LBA %llu",
                     (unsigned long long)expected_lba,
                     (unsigned long long)hdr->lba);
        }
        return VERIFY_MISDIRECT;
    }

    uint64_t calc_payload_crc = compute_fnv1a_64(blk + sizeof(nvme_block_stamp_t),
                                                 NVME_DEFAULT_BLOCK_SIZE - sizeof(nvme_block_stamp_t));
    if (hdr->payload_crc != calc_payload_crc) {
        if (err_detail) {
            snprintf(err_detail, err_detail_len,
                     "LBA %llu payload CRC mismatch: got 0x%llx expected 0x%llx",
                     (unsigned long long)expected_lba,
                     (unsigned long long)hdr->payload_crc,
                     (unsigned long long)calc_payload_crc);
        }
        return VERIFY_CORRUPT;
    }

    /* Check if another write completed between read submission and check */
    if (atomic_load_explicit(&lba_table[expected_lba].write_epoch, memory_order_acquire) != post_epoch) {
        return VERIFY_TORN_SKIP;
    }

    uint8_t had_overlap = atomic_load_explicit(&lba_table[expected_lba].overlap_gen, memory_order_acquire);
    if (!had_overlap && hdr->seq != expected_seq) {
        if (err_detail) {
            snprintf(err_detail, err_detail_len,
                     "LBA %llu stale generation: stamp seq=%llu != expected seq=%llu",
                     (unsigned long long)expected_lba,
                     (unsigned long long)hdr->seq,
                     (unsigned long long)expected_seq);
        }
        return VERIFY_STALE;
    }

    return VERIFY_OK;
}

/* ============================================================================
 * 5. Lock-Free Latency Histogram
 * ============================================================================ */

void nvme_hist_init(nvme_lat_hist_t *h) {
    memset(h, 0, sizeof(*h));
    atomic_store(&h->min_us, UINT64_MAX);
}

void nvme_hist_record(nvme_lat_hist_t *h, uint64_t lat_us) {
    atomic_fetch_add_explicit(&h->count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&h->sum_us, lat_us, memory_order_relaxed);

    uint64_t cur_min = atomic_load_explicit(&h->min_us, memory_order_relaxed);
    while (lat_us < cur_min &&
           !atomic_compare_exchange_weak_explicit(&h->min_us, &cur_min, lat_us,
                                                  memory_order_relaxed, memory_order_relaxed)) {}

    uint64_t cur_max = atomic_load_explicit(&h->max_us, memory_order_relaxed);
    while (lat_us > cur_max &&
           !atomic_compare_exchange_weak_explicit(&h->max_us, &cur_max, lat_us,
                                                  memory_order_relaxed, memory_order_relaxed)) {}

    uint64_t idx = lat_us / 10ULL;
    if (idx < LAT_BUCKETS) {
        atomic_fetch_add_explicit(&h->buckets[idx], 1, memory_order_relaxed);
    } else {
        uint64_t ms = lat_us / 1000ULL;
        if (ms < 1024) {
            atomic_fetch_add_explicit(&h->high_buckets[ms], 1, memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&h->ultra_max_count, 1, memory_order_relaxed);
        }
    }
}

static double percentile_from_hist(const nvme_lat_hist_t *h, uint64_t total, double pct) {
    if (total == 0) return 0.0;
    uint64_t target = (uint64_t)((double)total * pct);
    if (target == 0) target = 1;
    uint64_t acc = 0;

    for (size_t i = 0; i < LAT_BUCKETS; i++) {
        acc += atomic_load_explicit(&h->buckets[i], memory_order_relaxed);
        if (acc >= target) {
            return (double)(i * 10 + 5);
        }
    }
    for (size_t m = 0; m < 1024; m++) {
        acc += atomic_load_explicit(&h->high_buckets[m], memory_order_relaxed);
        if (acc >= target) {
            return (double)(m * 1000 + 500);
        }
    }
    return (double)atomic_load_explicit(&h->max_us, memory_order_relaxed);
}

void nvme_hist_summarize(const nvme_lat_hist_t *h, nvme_lat_summary_t *out) {
    memset(out, 0, sizeof(*out));
    uint64_t cnt = atomic_load_explicit(&h->count, memory_order_relaxed);
    out->count = cnt;
    if (cnt == 0) return;

    uint64_t min_v = atomic_load_explicit(&h->min_us, memory_order_relaxed);
    uint64_t max_v = atomic_load_explicit(&h->max_us, memory_order_relaxed);
    uint64_t sum_v = atomic_load_explicit(&h->sum_us, memory_order_relaxed);

    out->min_us  = (min_v == UINT64_MAX) ? 0.0 : (double)min_v;
    out->max_us  = (double)max_v;
    out->avg_us  = (double)sum_v / (double)cnt;
    out->p50_us  = percentile_from_hist(h, cnt, 0.50);
    out->p99_us  = percentile_from_hist(h, cnt, 0.99);
    out->p999_us = percentile_from_hist(h, cnt, 0.999);
}

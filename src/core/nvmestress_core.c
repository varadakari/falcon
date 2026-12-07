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
#include <linux/nvme_ioctl.h>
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

static void read_sysfs_trimmed(const char *path, char *out, size_t out_sz) {
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)out_sz, f)) {
        size_t len = strlen(out);
        while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r' || out[len - 1] == ' ' || out[len - 1] == '\t')) {
            out[--len] = '\0';
        }
    }
    fclose(f);
}

static void copy_id_ascii_trimmed(char *dst, size_t dst_sz, const uint8_t *src, size_t src_len) {
    size_t n = (src_len < dst_sz - 1) ? src_len : (dst_sz - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\0' || dst[n - 1] == '\n' || dst[n - 1] == '\r')) {
        dst[--n] = '\0';
    }
}

static void detect_nvme_sysfs(nvme_device_t *dev) {
    dev->numa_node = 0;
    dev->nvme_ctrl_path[0] = '\0';
    dev->nvme_ctrl_dev[0] = '\0';
    dev->pci_bdf[0] = '\0';

    const char *base = strrchr(dev->path, '/');
    base = base ? base + 1 : dev->path;

    /* Match nvmeXnY or ngXnY -> resolve REAL parent controller via /sys/class/block/<base>/device
     * because with Linux NVMe multipathing (CONFIG_NVME_MULTIPATH=y), namespace /dev/nvmeXn1
     * may belong to controller /dev/nvmeY where X != Y! */
    int ctrl_id = -1;
    int ns_id = 1;
    if ((sscanf(base, "nvme%dn%d", &ctrl_id, &ns_id) >= 1 ||
         sscanf(base, "ng%dn%d", &ctrl_id, &ns_id) >= 1) && ctrl_id >= 0) {
        dev->is_nvme_dev = true;
        if (ns_id >= 1 && dev->nsid == 0) {
            dev->nsid = (uint32_t)ns_id;
        }

        int resolved_ctrl_id = -1;
        char blk_dev_link[600], blk_resolved[512];
        snprintf(blk_dev_link, sizeof(blk_dev_link), "/sys/class/block/%.255s/device", base);
        ssize_t blen = readlink(blk_dev_link, blk_resolved, sizeof(blk_resolved) - 1);
        if (blen > 0) {
            blk_resolved[blen] = '\0';
            const char *last_comp = strrchr(blk_resolved, '/');
            last_comp = last_comp ? last_comp + 1 : blk_resolved;
            int tmp_c = -1, tmp_s = -1;
            if (sscanf(last_comp, "nvme%d", &tmp_c) == 1 && strchr(last_comp, 'c') == NULL &&
                strncmp(last_comp, "nvme-subsys", 11) != 0) {
                resolved_ctrl_id = tmp_c;
            } else if (sscanf(last_comp, "nvme-subsys%d", &tmp_s) == 1) {
                /* Multipath subsystem: scan /sys/class/block/<base>/device/nvme* for the controller */
                for (int c = 0; c < 64; c++) {
                    char cand[600];
                    snprintf(cand, sizeof(cand), "/sys/class/block/%.255s/device/nvme%d", base, c);
                    if (access(cand, F_OK) == 0) {
                        resolved_ctrl_id = c;
                        break;
                    }
                }
            }
        }
        if (resolved_ctrl_id >= 0) {
            ctrl_id = resolved_ctrl_id;
        }

        snprintf(dev->nvme_ctrl_path, sizeof(dev->nvme_ctrl_path),
                 "/sys/class/nvme/nvme%d", ctrl_id);
        snprintf(dev->nvme_ctrl_dev, sizeof(dev->nvme_ctrl_dev),
                 "/dev/nvme%d", ctrl_id);

        /* Read serial, model, and firmware_rev from sysfs */
        char sys_file[600];
        snprintf(sys_file, sizeof(sys_file), "/sys/class/block/%.255s/device/serial", base);
        read_sysfs_trimmed(sys_file, dev->serial_number, sizeof(dev->serial_number));
        if (dev->serial_number[0] == '\0') {
            snprintf(sys_file, sizeof(sys_file), "%s/serial", dev->nvme_ctrl_path);
            read_sysfs_trimmed(sys_file, dev->serial_number, sizeof(dev->serial_number));
        }

        snprintf(sys_file, sizeof(sys_file), "/sys/class/block/%.255s/device/model", base);
        read_sysfs_trimmed(sys_file, dev->model_number, sizeof(dev->model_number));
        if (dev->model_number[0] == '\0') {
            snprintf(sys_file, sizeof(sys_file), "%s/model", dev->nvme_ctrl_path);
            read_sysfs_trimmed(sys_file, dev->model_number, sizeof(dev->model_number));
        }

        snprintf(sys_file, sizeof(sys_file), "/sys/class/block/%.255s/device/firmware_rev", base);
        read_sysfs_trimmed(sys_file, dev->firmware_rev, sizeof(dev->firmware_rev));
        if (dev->firmware_rev[0] == '\0') {
            snprintf(sys_file, sizeof(sys_file), "%s/firmware_rev", dev->nvme_ctrl_path);
            read_sysfs_trimmed(sys_file, dev->firmware_rev, sizeof(dev->firmware_rev));
        }

        /* Safety guard: never open controller char device if model is Dell BOSS / OS drive */
        if (strstr(dev->model_number, "BOSS") != NULL || strstr(dev->model_number, "Dell BOSS") != NULL) {
            fprintf(stderr,
                    "[WARN] Controller %s for %s has protected model '%s'; disabling controller reset fd\n",
                    dev->nvme_ctrl_dev, dev->path, dev->model_number);
            dev->nvme_ctrl_dev[0] = '\0';
            dev->nvme_ctrl_path[0] = '\0';
            return;
        }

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

        if (dev->pci_bdf[0] != '\0') {
            char vpath[300];
            snprintf(vpath, sizeof(vpath), "/sys/bus/pci/devices/%s/vendor", dev->pci_bdf);
            read_sysfs_trimmed(vpath, dev->pci_vendor_id, sizeof(dev->pci_vendor_id));
            snprintf(vpath, sizeof(vpath), "/sys/bus/pci/devices/%s/subsystem_vendor", dev->pci_bdf);
            read_sysfs_trimmed(vpath, dev->pci_subsys_id, sizeof(dev->pci_subsys_id));
        }
    }
}

static void nvme_query_identify_controller(nvme_device_t *dev) {
    if (!dev) return;
    if (dev->is_nvme_dev || dev->is_block_dev || dev->is_char_dev) {
        uint8_t *id_buf = (uint8_t *)nvme_alloc_aligned(4096);
        if (id_buf) {
            memset(id_buf, 0, 4096);
            struct nvme_passthru_cmd id_cmd;
            memset(&id_cmd, 0, sizeof(id_cmd));
            id_cmd.opcode     = 0x06; /* Admin Identify */
            id_cmd.nsid       = 0;
            id_cmd.addr       = (uint64_t)(uintptr_t)id_buf;
            id_cmd.data_len   = 4096;
            id_cmd.cdw10      = 1;    /* CNS=1: Identify Controller */
            id_cmd.timeout_ms = 10000;

            int target_fd = (dev->ctrl_fd >= 0) ? dev->ctrl_fd : dev->fd;
            int rc = ioctl(target_fd, NVME_IOCTL_ADMIN_CMD, &id_cmd);
            if (rc < 0 && target_fd != dev->fd && dev->fd >= 0) {
                rc = ioctl(dev->fd, NVME_IOCTL_ADMIN_CMD, &id_cmd);
            }
            if (rc == 0) {
                uint16_t vid   = (uint16_t)(id_buf[0] | (id_buf[1] << 8));
                uint16_t ssvid = (uint16_t)(id_buf[2] | (id_buf[3] << 8));
                snprintf(dev->pci_vendor_id, sizeof(dev->pci_vendor_id), "0x%04x", vid);
                snprintf(dev->pci_subsys_id, sizeof(dev->pci_subsys_id), "0x%04x", ssvid);
                copy_id_ascii_trimmed(dev->serial_number, sizeof(dev->serial_number), &id_buf[4], 20);
                copy_id_ascii_trimmed(dev->model_number,  sizeof(dev->model_number),  &id_buf[24], 40);
                copy_id_ascii_trimmed(dev->firmware_rev,  sizeof(dev->firmware_rev),  &id_buf[64], 8);
                uint8_t mdts = id_buf[77];
                dev->mdts_bytes = (mdts > 0 && mdts < 20) ? (4096U << mdts) : 262144U;
                dev->ctrl_id_num = (uint16_t)(id_buf[78] | (id_buf[79] << 8));
                dev->nvme_version = (uint32_t)(id_buf[80] | (id_buf[81] << 8) | (id_buf[82] << 16) | (id_buf[83] << 24));
            }
            nvme_free_aligned(id_buf);
        }
    }
    if (dev->serial_number[0] == '\0') {
        snprintf(dev->serial_number, sizeof(dev->serial_number), "SIM_%04u_%08x",
                 (unsigned)dev->drive_id, (unsigned)(0x17001000U + dev->drive_id));
    }
    if (dev->model_number[0] == '\0') {
        snprintf(dev->model_number, sizeof(dev->model_number), "NVMe_Sim_Drive");
    }
    if (dev->firmware_rev[0] == '\0') {
        snprintf(dev->firmware_rev, sizeof(dev->firmware_rev), "SIM_FW01");
    }
    if (dev->pci_vendor_id[0] == '\0') {
        snprintf(dev->pci_vendor_id, sizeof(dev->pci_vendor_id), "0x1b4b");
    }
    if (dev->pci_subsys_id[0] == '\0') {
        snprintf(dev->pci_subsys_id, sizeof(dev->pci_subsys_id), "0x1b4b");
    }
    if (dev->nvme_version == 0) {
        dev->nvme_version = 0x00010400U;
    }
    if (dev->mdts_bytes == 0) {
        dev->mdts_bytes = 262144U;
    }

    uint64_t total_lbas_hw = (dev->hw_sector_size > 0) ? (dev->total_capacity_bytes / dev->hw_sector_size) : 0;
    fprintf(stderr,
            "[NVME-ID]  %-12s (ctrl=%-10s bdf=%-12s) | SN=%-18s | Model=%-30s | FW=%-8s | "
            "VID=%s SSVID=%s CtrlID=0x%04x Ver=0x%08x MDTS=0x%x | NSID=0x%x Cap=%.2f GiB (max_lba=0x%llx blk_len=0x%x) | NUMA=%d\n",
            dev->path,
            dev->nvme_ctrl_dev[0] ? dev->nvme_ctrl_dev : "sim",
            dev->pci_bdf[0] ? dev->pci_bdf : "sim",
            dev->serial_number,
            dev->model_number,
            dev->firmware_rev,
            dev->pci_vendor_id,
            dev->pci_subsys_id,
            dev->ctrl_id_num,
            dev->nvme_version,
            dev->mdts_bytes,
            dev->nsid,
            (double)dev->total_capacity_bytes / (1024.0 * 1024.0 * 1024.0),
            (unsigned long long)(total_lbas_hw > 0 ? total_lbas_hw - 1 : 0),
            dev->hw_sector_size,
            dev->numa_node);
    fflush(stderr);
}

int nvme_device_open(nvme_device_t *dev, const char *path, uint16_t drive_id,
                     uint64_t sim_size_mb, bool allow_o_direct) {
    memset(dev, 0, sizeof(*dev));
    snprintf(dev->path, sizeof(dev->path), "%s", path);
    dev->fd = -1;
    dev->ctrl_fd = -1;
    dev->drive_id = drive_id;
    dev->nsid = 1;
    dev->hw_sector_size = 512; /* Default 0x200 matching Merlin nvme_scsi_implementer */
    dev->block_size = NVME_DEFAULT_BLOCK_SIZE;
    atomic_store(&dev->queues_ready, true);
    pthread_mutex_init(&dev->reset_lock, NULL);
    pthread_mutex_init(&dev->last_cdb_lock, NULL);

    struct stat st;
    bool exists = (stat(path, &st) == 0);

    if (exists && (S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode))) {
        if (S_ISBLK(st.st_mode) && is_device_mounted(path)) {
            fprintf(stderr, "[ERROR] Refusing to run destructive I/O on mounted block device: %s\n", path);
            return -EBUSY;
        }
        dev->is_block_dev = S_ISBLK(st.st_mode);
        dev->is_char_dev  = S_ISCHR(st.st_mode);
        int flags = O_RDWR | ((allow_o_direct && dev->is_block_dev) ? O_DIRECT : 0);
        dev->fd = open(path, flags);
        if (dev->fd < 0 && allow_o_direct) {
            flags = O_RDWR;
            dev->fd = open(path, flags);
            dev->use_o_direct = false;
        } else {
            dev->use_o_direct = allow_o_direct && dev->is_block_dev;
        }
        if (dev->fd < 0) return -errno;

        int nsid_rc = ioctl(dev->fd, NVME_IOCTL_ID);
        if (nsid_rc > 0) {
            dev->nsid = (uint32_t)nsid_rc;
        }

        int ssz = 0;
        if (dev->is_block_dev && ioctl(dev->fd, BLKSSZGET, &ssz) == 0 && (ssz == 512 || ssz == 4096)) {
            dev->hw_sector_size = (uint32_t)ssz;
        }

        uint64_t blk_bytes = 0;
        if (dev->is_block_dev) {
            if (ioctl(dev->fd, BLKGETSIZE64, &blk_bytes) < 0) {
                close(dev->fd);
                return -errno;
            }
        } else {
            /* For /dev/ngXnY char devices, default to 4 GiB active window unless sim_size_mb set */
            blk_bytes = (sim_size_mb > 0 ? sim_size_mb : 4096ULL) * 1024ULL * 1024ULL;
        }
        /* Cap active test window on multi-TB drives so per-4K verification table stays bounded in RAM.
         * Default active window cap on block devices is 4 GiB (1M 4KiB blocks = 24 MiB RAM per drive),
         * or user-specified --sim-size / --window-mb if provided. */
        uint64_t max_win_bytes = (sim_size_mb > 0 ? sim_size_mb : 4096ULL) * 1024ULL * 1024ULL;
        dev->total_capacity_bytes = blk_bytes;
        dev->size_bytes = (blk_bytes > max_win_bytes) ? max_win_bytes : blk_bytes;
        detect_nvme_sysfs(dev);
        if (dev->nvme_ctrl_dev[0] != '\0') {
            dev->ctrl_fd = open(dev->nvme_ctrl_dev, O_RDWR);
        }
    } else {
        /* Regular file / simulation backend */
        dev->is_block_dev = false;
        dev->is_char_dev = false;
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
        dev->total_capacity_bytes = target_bytes;
        dev->size_bytes = target_bytes;
    }

    dev->num_blocks = dev->size_bytes / dev->block_size;
    nvme_query_identify_controller(dev);
    return 0;
}

void nvme_device_set_io_mode(nvme_device_t *dev, nvme_io_mode_t mode) {
    if (!dev) return;
    dev->io_mode = mode;
}

void nvme_device_close(nvme_device_t *dev) {
    if (dev->ctrl_fd >= 0) {
        close(dev->ctrl_fd);
        dev->ctrl_fd = -1;
    }
    if (dev->fd >= 0) {
        close(dev->fd);
        dev->fd = -1;
    }
    pthread_mutex_destroy(&dev->last_cdb_lock);
    pthread_mutex_destroy(&dev->reset_lock);
}

int nvme_device_trim(nvme_device_t *dev, uint64_t offset_bytes, uint64_t len_bytes) {
    if (dev->io_mode == IO_MODE_CDB && (dev->is_block_dev || dev->is_char_dev || dev->is_nvme_dev)) {
        /* Construct 16-byte SCSI UNMAP (0x42) CDB & translate to NVMe Dataset Management (opcode 0x09) */
        uint32_t hw_ssz = dev->hw_sector_size ? dev->hw_sector_size : 512;
        uint64_t slba_hw = offset_bytes / hw_ssz;
        uint32_t nlb_hw  = (uint32_t)(len_bytes / hw_ssz);
        if (nlb_hw < 1) nlb_hw = 1;

        nvme_cdb_cmd_t cdb_cmd;
        nvme_build_scsi_cdb16(0x42, slba_hw, nlb_hw, dev->nsid, 16, &cdb_cmd);
        atomic_fetch_add_explicit(&dev->cdb_cmds_issued, 1, memory_order_relaxed);

        /* NVMe Dataset Management range definition (16 bytes: Context Attributes, NLB, SLBA) */
        struct {
            uint32_t cattr;
            uint32_t nlb;
            uint64_t slba;
        } dsm_range = {
            .cattr = 0,
            .nlb   = nlb_hw,
            .slba  = slba_hw
        };

        struct nvme_passthru_cmd cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.opcode     = 0x09; /* NVMe NVM Command Set: Dataset Management */
        cmd.nsid       = dev->nsid ? dev->nsid : 1;
        cmd.addr       = (uint64_t)(uintptr_t)&dsm_range;
        cmd.data_len   = sizeof(dsm_range);
        cmd.cdw10      = 0;        /* NR = 0 (1 range) */
        cmd.cdw11      = 0x04;     /* AD = Attribute Deallocate (bit 2) */
        cmd.timeout_ms = 10000;

        if (ioctl(dev->fd, NVME_IOCTL_IO_CMD, &cmd) == 0) {
            return 0;
        }
        /* Fall through to BLKDISCARD if passthru DSM is unsupported */
    }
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

/* ============================================================================
 * 3b. Direct CDB & NVMe Passthrough Engine (nvme_scsi_implementer compatible)
 * ============================================================================ */

void nvme_build_scsi_cdb16(uint8_t opcode_scsi, uint64_t slba_hw, uint32_t transfer_blocks_hw,
                           uint32_t nsid, uint32_t data_len, nvme_cdb_cmd_t *cmd_out) {
    if (!cmd_out) return;
    memset(cmd_out, 0, sizeof(*cmd_out));
    if (transfer_blocks_hw < 1) transfer_blocks_hw = 1;

    /* 16-Byte SCSI CDB construction (READ(16)=0x88, WRITE(16)=0x8A, UNMAP=0x42)
     * Byte 0     : SCSI Opcode (0x88 or 0x8A)
     * Byte 1     : Flags (0x00)
     * Bytes 2..9 : 64-bit Starting LBA (Big-Endian)
     * Bytes 10..13: 32-bit Transfer Length in blocks (Big-Endian)
     * Byte 14    : Group Number (0x00)
     * Byte 15    : Control (0x00)
     */
    cmd_out->cdb[0]  = opcode_scsi;
    cmd_out->cdb[1]  = 0x00;
    cmd_out->cdb[2]  = (uint8_t)((slba_hw >> 56) & 0xFF);
    cmd_out->cdb[3]  = (uint8_t)((slba_hw >> 48) & 0xFF);
    cmd_out->cdb[4]  = (uint8_t)((slba_hw >> 40) & 0xFF);
    cmd_out->cdb[5]  = (uint8_t)((slba_hw >> 32) & 0xFF);
    cmd_out->cdb[6]  = (uint8_t)((slba_hw >> 24) & 0xFF);
    cmd_out->cdb[7]  = (uint8_t)((slba_hw >> 16) & 0xFF);
    cmd_out->cdb[8]  = (uint8_t)((slba_hw >> 8)  & 0xFF);
    cmd_out->cdb[9]  = (uint8_t)(slba_hw & 0xFF);
    cmd_out->cdb[10] = (uint8_t)((transfer_blocks_hw >> 24) & 0xFF);
    cmd_out->cdb[11] = (uint8_t)((transfer_blocks_hw >> 16) & 0xFF);
    cmd_out->cdb[12] = (uint8_t)((transfer_blocks_hw >> 8)  & 0xFF);
    cmd_out->cdb[13] = (uint8_t)(transfer_blocks_hw & 0xFF);
    cmd_out->cdb[14] = 0x00;
    cmd_out->cdb[15] = 0x00;
    cmd_out->cdb_len = 16;

    snprintf(cmd_out->cdb_hex, sizeof(cmd_out->cdb_hex),
             "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
             cmd_out->cdb[0],  cmd_out->cdb[1],  cmd_out->cdb[2],  cmd_out->cdb[3],
             cmd_out->cdb[4],  cmd_out->cdb[5],  cmd_out->cdb[6],  cmd_out->cdb[7],
             cmd_out->cdb[8],  cmd_out->cdb[9],  cmd_out->cdb[10], cmd_out->cdb[11],
             cmd_out->cdb[12], cmd_out->cdb[13], cmd_out->cdb[14], cmd_out->cdb[15]);

    /* Translate SCSI CDB(16) -> 64-byte NVMe Submission Queue Entry (nvme_scsi_implementer) */
    if (opcode_scsi == 0x8A) {
        cmd_out->nvme_opcode = 0x01; /* NVMe Write */
    } else if (opcode_scsi == 0x88) {
        cmd_out->nvme_opcode = 0x02; /* NVMe Read */
    } else {
        cmd_out->nvme_opcode = 0x09; /* NVMe Dataset Management */
    }

    cmd_out->is_admin   = false;
    cmd_out->nsid       = (nsid > 0) ? nsid : 1;
    cmd_out->slba       = slba_hw;
    cmd_out->nlb        = (transfer_blocks_hw - 1) & 0xFFFFU;
    cmd_out->cdw10      = (uint32_t)(slba_hw & 0xFFFFFFFFULL);
    cmd_out->cdw11      = (uint32_t)((slba_hw >> 32) & 0xFFFFFFFFULL);
    cmd_out->cdw12      = cmd_out->nlb;
    cmd_out->data_len   = data_len;
    cmd_out->timeout_ms = 10000; /* 10s I/O timeout matching Chameleon wait_command_completion */
    cmd_out->status     = 0;
}

void nvme_build_scsi_reset_cdb(uint8_t scsi_opcode, uint32_t nsid, nvme_cdb_cmd_t *cmd_out) {
    if (!cmd_out) return;
    memset(cmd_out, 0, sizeof(*cmd_out));

    if (scsi_opcode == 0x1B) {
        /* SCSI START STOP UNIT (6-byte CDB): 1b 00 00 00 01 00
         * Translated by nvme_scsi_implementer / nvme_device_control.cpp (_do_sync_command)
         * to NVMe Admin Identify Controller (opcode 0x06, CNS=0x01) */
        cmd_out->cdb[0]      = 0x1B;
        cmd_out->cdb[4]      = 0x01; /* Start=1, Power Condition=0 */
        cmd_out->cdb_len     = 6;
        cmd_out->nvme_opcode = 0x06; /* NVMe Admin Identify */
        cmd_out->is_admin    = true;
        cmd_out->nsid        = 0;
        cmd_out->cdw10       = 0x00000001; /* CNS = 0x01 (Identify Controller) */
        cmd_out->data_len    = 4096;
        cmd_out->timeout_ms  = 30000; /* 30s timeout matching _do_sync_command line 864 */
    } else if (scsi_opcode == 0xEC) {
        /* SCSI/Translator Power State / Controller Cycle CDB (0xEC -> NVMe Admin Set Features FID=0x02 Power Management) */
        cmd_out->cdb[0]      = 0xEC;
        cmd_out->cdb_len     = 6;
        cmd_out->nvme_opcode = 0x09; /* NVMe Admin Set Features */
        cmd_out->is_admin    = true;
        cmd_out->nsid        = 0;
        cmd_out->cdw10       = 0x00000002; /* FID = 0x02 (Power Management) */
        cmd_out->cdw11       = 0x00000000; /* PS = 0 (Active Power State 0) */
        cmd_out->data_len    = 0;
        cmd_out->timeout_ms  = 30000;
    } else if (scsi_opcode == 0x12) {
        /* SCSI INQUIRY (6-byte CDB): 12 00 00 00 24 00
         * Translated to NVMe Admin Identify Namespace (opcode 0x06, CNS=0x00) */
        cmd_out->cdb[0]      = 0x12;
        cmd_out->cdb[4]      = 0x24;
        cmd_out->cdb_len     = 6;
        cmd_out->nvme_opcode = 0x06; /* NVMe Admin Identify */
        cmd_out->is_admin    = true;
        cmd_out->nsid        = (nsid > 0) ? nsid : 1;
        cmd_out->cdw10       = 0x00000000; /* CNS = 0x00 (Identify Namespace) */
        cmd_out->data_len    = 4096;
        cmd_out->timeout_ms  = 30000;
    } else if (scsi_opcode == 0x4D) {
        /* SCSI LOG SENSE (10-byte CDB): 4d 00 4d 00 00 00 00 00 20 00 (exact match to log line 223608)
         * Translated to NVMe Admin Get Log Page (opcode 0x02, nsid=0xFFFFFFFF, cdw10=0x007f0002) */
        cmd_out->cdb[0]      = 0x4D;
        cmd_out->cdb[2]      = 0x4D;
        cmd_out->cdb[8]      = 0x20;
        cmd_out->cdb_len     = 10;
        cmd_out->nvme_opcode = 0x02; /* NVMe Admin Get Log Page */
        cmd_out->is_admin    = true;
        cmd_out->nsid        = 0xFFFFFFFFU;
        cmd_out->cdw10       = 0x007F0002U; /* LID=0x02 SMART/Health, NUMDL=0x007F (512B) */
        cmd_out->data_len    = 512;
        cmd_out->timeout_ms  = 30000;
    } else if (scsi_opcode == 0x91) {
        /* SCSI SYNCHRONIZE CACHE(16): 91 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
         * Translated to NVMe Admin Get Features (Number of Queues FID=0x07) to verify I/O queues ready */
        cmd_out->cdb[0]      = 0x91;
        cmd_out->cdb_len     = 16;
        cmd_out->nvme_opcode = 0x0A; /* NVMe Admin Get Features */
        cmd_out->is_admin    = true;
        cmd_out->nsid        = 0;
        cmd_out->cdw10       = 0x00000007U; /* FID = 0x07 (Number of Queues) */
        cmd_out->data_len    = 0;
        cmd_out->timeout_ms  = 30000;
    } else {
        /* SCSI TEST UNIT READY (6-byte CDB): 00 00 00 00 00 00
         * Translated to NVMe NVM Flush (opcode 0x00) on I/O Queue */
        cmd_out->cdb[0]      = 0x00;
        cmd_out->cdb_len     = 6;
        cmd_out->nvme_opcode = 0x00; /* NVMe I/O Flush */
        cmd_out->is_admin    = false;
        cmd_out->nsid        = (nsid > 0) ? nsid : 1;
        cmd_out->data_len    = 0;
        cmd_out->timeout_ms  = 30000;
    }

    char *p = cmd_out->cdb_hex;
    size_t rem = sizeof(cmd_out->cdb_hex);
    for (uint8_t i = 0; i < cmd_out->cdb_len && rem > 3; i++) {
        int n = snprintf(p, rem, "%s%02x", (i > 0) ? " " : "", cmd_out->cdb[i]);
        if (n < 0 || (size_t)n >= rem) break;
        p   += n;
        rem -= (size_t)n;
    }
}

static const char *cdb_scsi_op_name(uint8_t scsi_op) {
    switch (scsi_op) {
        case 0x88: return "READ(16)";
        case 0x8A: return "WRITE(16)";
        case 0x42: return "UNMAP";
        case 0x1B: return "START_STOP_UNIT";
        case 0xEC: return "POWER_STATE_CYCLE";
        case 0x12: return "INQUIRY";
        case 0x4D: return "LOG_SENSE";
        case 0x91: return "SYNCHRONIZE_CACHE(16)";
        case 0x00: return "TEST_UNIT_READY";
        default:   return "SCSI_CDB";
    }
}

static const char *cdb_nvme_op_name(uint8_t nvme_op, bool is_admin) {
    if (is_admin) {
        switch (nvme_op) {
            case 0x02: return "Admin_Get_Log_Page";
            case 0x06: return "Admin_Identify";
            case 0x09: return "Admin_Set_Features";
            case 0x0A: return "Admin_Get_Features";
            default:   return "Admin_Cmd";
        }
    } else {
        switch (nvme_op) {
            case 0x00: return "NVM_Flush";
            case 0x01: return "NVM_Write";
            case 0x02: return "NVM_Read";
            case 0x09: return "NVM_DSM";
            default:   return "NVM_IO_Cmd";
        }
    }
}

int nvme_cdb_do_sync_command(nvme_device_t *dev, const nvme_cdb_cmd_t *cdb_cmd,
                             void *data_buf, uint32_t timeout_ms) {
    if (!dev || !cdb_cmd) return -EINVAL;
    atomic_fetch_add_explicit(&dev->cdb_cmds_issued, 1, memory_order_relaxed);
    uint64_t t_start_us = nvme_now_us();

    if (dev->is_block_dev || dev->is_char_dev || dev->is_nvme_dev) {
        struct nvme_passthru_cmd nvme_cmd;
        memset(&nvme_cmd, 0, sizeof(nvme_cmd));
        nvme_cmd.opcode     = cdb_cmd->nvme_opcode;
        nvme_cmd.flags      = 0x00;
        nvme_cmd.nsid       = cdb_cmd->nsid;
        nvme_cmd.addr       = (uint64_t)(uintptr_t)data_buf;
        nvme_cmd.data_len   = cdb_cmd->data_len;
        nvme_cmd.cdw10      = cdb_cmd->cdw10;
        nvme_cmd.cdw11      = cdb_cmd->cdw11;
        nvme_cmd.cdw12      = cdb_cmd->cdw12;
        nvme_cmd.timeout_ms = timeout_ms ? timeout_ms : cdb_cmd->timeout_ms;

        int target_fd = (cdb_cmd->is_admin && dev->ctrl_fd >= 0) ? dev->ctrl_fd : dev->fd;
        const char *target_dev = (cdb_cmd->is_admin && dev->ctrl_fd >= 0 && dev->nvme_ctrl_dev[0]) ?
                                 dev->nvme_ctrl_dev : dev->path;
        unsigned long req = cdb_cmd->is_admin ? NVME_IOCTL_ADMIN_CMD : NVME_IOCTL_IO_CMD;
        const char *ioctl_name = cdb_cmd->is_admin ? "NVME_IOCTL_ADMIN_CMD" : "NVME_IOCTL_IO_CMD";

        int rc = ioctl(target_fd, req, &nvme_cmd);
        if (rc < 0 && cdb_cmd->is_admin && target_fd != dev->fd && dev->fd >= 0) {
            /* Fallback to namespace fd if controller char device rejected or was reopened */
            target_dev = dev->path;
            rc = ioctl(dev->fd, req, &nvme_cmd);
        }
        uint64_t lat_us = nvme_now_us() - t_start_us;
        if (rc < 0) {
            int err = -errno;
            fprintf(stderr,
                    "[CDB-CMD] %-12s (SN=%-16s via %-10s) | ioctl=%-20s | scsi=%-21s CDB=[%s] -> "
                    "nvme_op=0x%02x (%s) nsid=0x%x cdw10=0x%08x cdw11=0x%08x cdw12=0x%08x len=%u | "
                    "rc=%d errno=%d (%s) result=0x%08x lat=%lluus\n",
                    dev->path, dev->serial_number, target_dev, ioctl_name,
                    cdb_scsi_op_name(cdb_cmd->cdb[0]), cdb_cmd->cdb_hex,
                    cdb_cmd->nvme_opcode, cdb_nvme_op_name(cdb_cmd->nvme_opcode, cdb_cmd->is_admin),
                    cdb_cmd->nsid, cdb_cmd->cdw10, cdb_cmd->cdw11, cdb_cmd->cdw12, cdb_cmd->data_len,
                    rc, -err, strerror(-err), nvme_cmd.result, (unsigned long long)lat_us);
            fflush(stderr);
            atomic_fetch_add_explicit(&dev->cdb_ioctl_errors, 1, memory_order_relaxed);
            pthread_mutex_lock(&dev->last_cdb_lock);
            dev->last_error_cdb = *cdb_cmd;
            dev->last_error_cdb.status = err;
            pthread_mutex_unlock(&dev->last_cdb_lock);
            return err;
        }
        fprintf(stderr,
                "[CDB-CMD] %-12s (SN=%-16s via %-10s) | ioctl=%-20s | scsi=%-21s CDB=[%s] -> "
                "nvme_op=0x%02x (%s) nsid=0x%x cdw10=0x%08x cdw11=0x%08x cdw12=0x%08x len=%u | "
                "rc=%d result=0x%08x lat=%lluus [OK]\n",
                dev->path, dev->serial_number, target_dev, ioctl_name,
                cdb_scsi_op_name(cdb_cmd->cdb[0]), cdb_cmd->cdb_hex,
                cdb_cmd->nvme_opcode, cdb_nvme_op_name(cdb_cmd->nvme_opcode, cdb_cmd->is_admin),
                cdb_cmd->nsid, cdb_cmd->cdw10, cdb_cmd->cdw11, cdb_cmd->cdw12, cdb_cmd->data_len,
                rc, nvme_cmd.result, (unsigned long long)lat_us);
        fflush(stderr);
        return 0;
    }

    /* Simulation backend: emulate synchronous Admin/I/O command execution */
    if (data_buf && cdb_cmd->data_len > 0) {
        memset(data_buf, 0, cdb_cmd->data_len);
    }
    uint64_t lat_us = nvme_now_us() - t_start_us;
    fprintf(stderr,
            "[CDB-CMD] %-12s (SN=%-16s via sim)       | ioctl=%-20s | scsi=%-21s CDB=[%s] -> "
            "nvme_op=0x%02x (%s) nsid=0x%x cdw10=0x%08x cdw11=0x%08x cdw12=0x%08x len=%u | "
            "rc=0 result=0x00000000 lat=%lluus [OK]\n",
            dev->path, dev->serial_number,
            cdb_cmd->is_admin ? "NVME_IOCTL_ADMIN_CMD" : "NVME_IOCTL_IO_CMD",
            cdb_scsi_op_name(cdb_cmd->cdb[0]), cdb_cmd->cdb_hex,
            cdb_cmd->nvme_opcode, cdb_nvme_op_name(cdb_cmd->nvme_opcode, cdb_cmd->is_admin),
            cdb_cmd->nsid, cdb_cmd->cdw10, cdb_cmd->cdw11, cdb_cmd->cdw12, cdb_cmd->data_len,
            (unsigned long long)lat_us);
    fflush(stderr);
    return 0;
}

bool nvme_cdb_wait_queue_ready(nvme_device_t *dev, uint32_t timeout_ms) {
    if (!dev) return false;
    if (atomic_load_explicit(&dev->queues_ready, memory_order_acquire)) {
        return true;
    }
    /* Match nvme_device_control.cpp:4917 (get_cmd_index) / :924 (execute_io)
     * "Queue not ready after 20 seconds" */
    uint64_t deadline_us = nvme_now_us() + (uint64_t)timeout_ms * 1000ULL;
    while (!atomic_load_explicit(&dev->queues_ready, memory_order_acquire)) {
        if (nvme_now_us() >= deadline_us) {
            return false;
        }
        nvme_sleep_us(2000);
    }
    return true;
}

ssize_t nvme_cdb_passthru_io(nvme_device_t *dev, void *buf, size_t io_size,
                             uint64_t offset_bytes, bool is_write, nvme_cdb_cmd_t *cmd_trace_out) {
    uint32_t hw_ssz = (dev && dev->hw_sector_size > 0) ? dev->hw_sector_size : 512;
    uint64_t slba_hw = offset_bytes / hw_ssz;
    uint32_t transfer_blocks_hw = (uint32_t)(io_size / hw_ssz);
    if (transfer_blocks_hw < 1) transfer_blocks_hw = 1;

    nvme_cdb_cmd_t local_cmd;
    nvme_cdb_cmd_t *cptr = cmd_trace_out ? cmd_trace_out : &local_cmd;
    uint8_t scsi_op = is_write ? 0x8A : 0x88; /* WRITE(16)=0x8A, READ(16)=0x88 */

    nvme_build_scsi_cdb16(scsi_op, slba_hw, transfer_blocks_hw,
                          dev ? dev->nsid : 1, (uint32_t)io_size, cptr);

    if (dev) {
        atomic_fetch_add_explicit(&dev->cdb_cmds_issued, 1, memory_order_relaxed);
    }

    /* When running against a real NVMe block or character device (/dev/nvmeXnY or /dev/ngXnY),
     * first wait for I/O queue readiness (up to 20s matching get_cmd_index / execute_io),
     * then submit the 64-byte NVMe command directly via ioctl(fd, NVME_IOCTL_IO_CMD). */
    if (dev && !nvme_cdb_wait_queue_ready(dev, 20000)) {
        cptr->status = -ETIMEDOUT;
        atomic_fetch_add_explicit(&dev->cdb_ioctl_errors, 1, memory_order_relaxed);
        pthread_mutex_lock(&dev->last_cdb_lock);
        dev->last_error_cdb = *cptr;
        pthread_mutex_unlock(&dev->last_cdb_lock);
        errno = ETIMEDOUT;
        return -1;
    }

    if (dev && (dev->is_block_dev || dev->is_char_dev || dev->is_nvme_dev)) {
        struct nvme_passthru_cmd nvme_cmd;
        memset(&nvme_cmd, 0, sizeof(nvme_cmd));
        nvme_cmd.opcode     = cptr->nvme_opcode;
        nvme_cmd.flags      = 0x00;
        nvme_cmd.nsid       = cptr->nsid;
        nvme_cmd.addr       = (uint64_t)(uintptr_t)buf;
        nvme_cmd.data_len   = cptr->data_len;
        nvme_cmd.cdw10      = cptr->cdw10;
        nvme_cmd.cdw11      = cptr->cdw11;
        nvme_cmd.cdw12      = cptr->cdw12;
        nvme_cmd.timeout_ms = cptr->timeout_ms;

        int rc = ioctl(dev->fd, NVME_IOCTL_IO_CMD, &nvme_cmd);
        if (rc < 0) {
            cptr->status = -errno;
            fprintf(stderr,
                    "[CDB-IO-ERR] %-12s | ioctl=NVME_IOCTL_IO_CMD | scsi=%-9s CDB=[%s] -> "
                    "nvme_op=0x%02x nsid=0x%x slba=0x%llx cdw10=0x%08x cdw11=0x%08x cdw12=0x%08x len=%u | "
                    "rc=%d errno=%d (%s) result=0x%08x\n",
                    dev->path, cdb_scsi_op_name(cptr->cdb[0]), cptr->cdb_hex,
                    cptr->nvme_opcode, cptr->nsid, (unsigned long long)cptr->slba,
                    cptr->cdw10, cptr->cdw11, cptr->cdw12, cptr->data_len,
                    rc, -cptr->status, strerror(-cptr->status), nvme_cmd.result);
            fflush(stderr);
            atomic_fetch_add_explicit(&dev->cdb_ioctl_errors, 1, memory_order_relaxed);
            pthread_mutex_lock(&dev->last_cdb_lock);
            dev->last_error_cdb = *cptr;
            pthread_mutex_unlock(&dev->last_cdb_lock);
            return -1;
        }
        if (nvme_cmd.result != 0 && rc > 0) {
            cptr->status = rc;
            fprintf(stderr,
                    "[CDB-IO-ERR] %-12s | ioctl=NVME_IOCTL_IO_CMD | scsi=%-9s CDB=[%s] -> "
                    "nvme_op=0x%02x nsid=0x%x slba=0x%llx cdw10=0x%08x cdw11=0x%08x cdw12=0x%08x len=%u | "
                    "nvme_status=0x%x result=0x%08x\n",
                    dev->path, cdb_scsi_op_name(cptr->cdb[0]), cptr->cdb_hex,
                    cptr->nvme_opcode, cptr->nsid, (unsigned long long)cptr->slba,
                    cptr->cdw10, cptr->cdw11, cptr->cdw12, cptr->data_len,
                    rc, nvme_cmd.result);
            fflush(stderr);
            atomic_fetch_add_explicit(&dev->cdb_ioctl_errors, 1, memory_order_relaxed);
            pthread_mutex_lock(&dev->last_cdb_lock);
            dev->last_error_cdb = *cptr;
            pthread_mutex_unlock(&dev->last_cdb_lock);
            return -1;
        }
        /* Log the first CDB I/O command per drive and periodic samples (every 5000th CDB command) so user sees live I/O CDBs & return values */
        uint64_t issued = atomic_load_explicit(&dev->cdb_cmds_issued, memory_order_relaxed);
        if (issued == 1 || (issued % 5000 == 0)) {
            fprintf(stderr,
                    "[CDB-IO]  %-12s (SN=%-16s) | ioctl=NVME_IOCTL_IO_CMD | scsi=%-9s CDB=[%s] -> "
                    "nvme_op=0x%02x (%s) nsid=0x%x slba=0x%llx cdw10=0x%08x cdw11=0x%08x cdw12=0x%08x len=%u | "
                    "rc=%d result=0x%08x (cmd #%llu)\n",
                    dev->path, dev->serial_number, cdb_scsi_op_name(cptr->cdb[0]), cptr->cdb_hex,
                    cptr->nvme_opcode, cdb_nvme_op_name(cptr->nvme_opcode, false),
                    cptr->nsid, (unsigned long long)cptr->slba,
                    cptr->cdw10, cptr->cdw11, cptr->cdw12, cptr->data_len,
                    rc, nvme_cmd.result, (unsigned long long)issued);
            fflush(stderr);
        }
        return (ssize_t)io_size;
    }

    /* Simulation regular file backend: CDB & NVMe SQE are constructed and traced identically,
     * and the data payload is read/written to the backing file at the translated byte offset. */
    ssize_t res = is_write ?
        pwrite(dev->fd, buf, io_size, (off_t)offset_bytes) :
        pread(dev->fd, buf, io_size, (off_t)offset_bytes);
    if (res != (ssize_t)io_size) {
        cptr->status = (res < 0) ? -errno : -EIO;
        if (dev) {
            atomic_fetch_add_explicit(&dev->cdb_ioctl_errors, 1, memory_order_relaxed);
            pthread_mutex_lock(&dev->last_cdb_lock);
            dev->last_error_cdb = *cptr;
            pthread_mutex_unlock(&dev->last_cdb_lock);
        }
    }
    return res;
}

ssize_t nvme_io_sync(nvme_device_t *dev, void *buf, size_t io_size,
                     uint64_t offset_bytes, bool is_write, nvme_cdb_cmd_t *cmd_trace_out) {
    if (dev && dev->io_mode == IO_MODE_CDB) {
        return nvme_cdb_passthru_io(dev, buf, io_size, offset_bytes, is_write, cmd_trace_out);
    }
    return is_write ?
        pwrite(dev->fd, buf, io_size, (off_t)offset_bytes) :
        pread(dev->fd, buf, io_size, (off_t)offset_bytes);
}

static int write_sysfs_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, val, strlen(val));
    int err = (n < 0) ? -errno : 0;
    close(fd);
    return err;
}

int nvme_cdb_passthru_reset(nvme_device_t *dev, nvme_reset_type_t reset_type,
                            nvme_reset_timing_t *timing_out) {
    if (!dev) return -EINVAL;

    nvme_reset_timing_t timing;
    memset(&timing, 0, sizeof(timing));

    uint64_t t0_us = nvme_now_us();

    /* Step 1: Construct SCSI CDB sequence for Slice 0 nvme_reset (_do_sync_command) */
    nvme_cdb_cmd_t ssu_cdb, pm_cdb, inq_cdb, log_cdb, sync_cdb, tur_cdb;
    nvme_build_scsi_reset_cdb(0x1B, dev->nsid, &ssu_cdb);  /* START STOP UNIT -> Admin Identify Controller (0x06) */
    nvme_build_scsi_reset_cdb(0xEC, dev->nsid, &pm_cdb);   /* Power State Cycle -> Admin Set Features PM (0x09, FID=0x02) */
    nvme_build_scsi_reset_cdb(0x12, dev->nsid, &inq_cdb);  /* INQUIRY -> Admin Identify Namespace (0x06) */
    nvme_build_scsi_reset_cdb(0x4D, dev->nsid, &log_cdb);  /* LOG SENSE -> Admin Get Log Page (0x02, SMART/Health) */
    nvme_build_scsi_reset_cdb(0x91, dev->nsid, &sync_cdb); /* SYNCHRONIZE CACHE(16) -> Admin Get Features Queues (0x0A, FID=0x07) */
    nvme_build_scsi_reset_cdb(0x00, dev->nsid, &tur_cdb);  /* TEST UNIT READY -> NVM I/O Flush (0x00) */
    snprintf(timing.reset_cdb_hex, sizeof(timing.reset_cdb_hex), "%s", ssu_cdb.cdb_hex);

    /* Do NOT call kernel NVME_IOCTL_RESET or sysfs reset_controller in pure CDB mode!
     * Kernel NVME_IOCTL_RESET / reset_controller triggers the Linux nvme driver's
     * "nvme X: resetting controller" workqueue which cleanly drains and recreates queues.
     * Instead, send the CDB -> NVMe Admin/I/O passthrough commands (_do_sync_command)
     * directly through NVME_IOCTL_ADMIN_CMD / NVME_IOCTL_IO_CMD while all 20 I/O slices
     * are concurrently firing READ(16)/WRITE(16) CDBs at high queue depth. */
    void *admin_buf = nvme_alloc_aligned(4096);
    int rc = 0;

    if (dev->is_nvme_dev || dev->is_block_dev || dev->is_char_dev) {
        if (reset_type == RESET_PCIE && dev->pci_bdf[0] != '\0') {
            char remove_path[300];
            snprintf(remove_path, sizeof(remove_path), "/sys/bus/pci/devices/%s/remove", dev->pci_bdf);
            rc = write_sysfs_str(remove_path, "1\n");
            nvme_sleep_us(50000);
            rc = write_sysfs_str("/sys/bus/pci/rescan", "1\n");
        }

        /* Phase A: Pre-reset synchronous I/O Flush CDB (_do_sync_command) */
        int flush_rc = nvme_cdb_do_sync_command(dev, &tur_cdb, NULL, 30000);
        timing.sync_admin_cmds_sent++;
        (void)flush_rc;

        uint64_t t_lost_us = nvme_now_us();
        timing.device_lost_us     = (t_lost_us >= t0_us) ? (t_lost_us - t0_us) : 1;
        timing.device_on_bus_us   = timing.device_lost_us;
        timing.drive_not_ready_us = timing.device_on_bus_us;

        /* Phase B: Synchronous Admin CDB barrage (_do_sync_command at nvme_device_control.cpp:864, timeout=30000ms):
         * 1. START STOP UNIT (1b 00 00 00 01 00) -> Admin Identify Controller (opcode 0x06, CNS=1)
         * 2. INQUIRY         (12 00 00 00 24 00) -> Admin Identify Namespace  (opcode 0x06, CNS=0)
         * 3. LOG SENSE       (4d 00 4d 00 00 00 00 00 20 00) -> Admin Get Log Page (opcode 0x02, SMART/Error) */
        int ssu_rc = nvme_cdb_do_sync_command(dev, &ssu_cdb, admin_buf, 30000);
        timing.sync_admin_cmds_sent++;
        int inq_rc = nvme_cdb_do_sync_command(dev, &inq_cdb, admin_buf, 30000);
        timing.sync_admin_cmds_sent++;
        int log_rc = nvme_cdb_do_sync_command(dev, &log_cdb, admin_buf, 30000);
        timing.sync_admin_cmds_sent++;

        uint64_t t_drv_ready_us = nvme_now_us();
        timing.drive_ready_us = (t_drv_ready_us >= t0_us) ? (t_drv_ready_us - t0_us) : timing.drive_not_ready_us;

        if (ssu_rc < 0 || inq_rc < 0 || log_rc < 0) {
            int err_code = (ssu_rc < 0) ? ssu_rc : ((inq_rc < 0) ? inq_rc : log_rc);
            fprintf(stderr,
                    "[ERROR] %s: _do_sync_command failed/timeout (error_code=4000000000010005, err=%d) on CDB [%s]\n",
                    dev->path, err_code, ssu_cdb.cdb_hex);
            timing.sync_cmd_status = err_code;
            atomic_fetch_add(&dev->reset_timeout_errors, 1);
            nvme_free_aligned(admin_buf);
            if (timing_out) *timing_out = timing;
            dev->last_reset_timing = timing;
            return err_code;
        }

        /* Phase C: Synchronous Queue Verification CDBs:
         * 4. SYNCHRONIZE CACHE(16) (91 00 ...) -> Admin Get Features Number of Queues (opcode 0x0A, FID=0x07)
         * 5. TEST UNIT READY       (00 00 ...) -> NVM I/O Flush (opcode 0x00) */
        int q_rc = nvme_cdb_do_sync_command(dev, &sync_cdb, NULL, 20000);
        timing.sync_admin_cmds_sent++;
        int tur2_rc = nvme_cdb_do_sync_command(dev, &tur_cdb, NULL, 20000);
        timing.sync_admin_cmds_sent++;

        uint64_t t_q_ready_us = nvme_now_us();
        timing.queue_ready_us = (t_q_ready_us >= t0_us) ? (t_q_ready_us - t0_us) : timing.drive_ready_us;

        if (q_rc < 0 || tur2_rc < 0) {
            fprintf(stderr, "[ERROR] %s: Queue not ready after 20 seconds following CDB nvme_reset (q_rc=%d, flush_rc=%d)\n",
                    dev->path, q_rc, tur2_rc);
            fflush(stderr);
            timing.sync_cmd_status = -ETIMEDOUT;
            atomic_fetch_add(&dev->reset_timeout_errors, 1);
            rc = -ETIMEDOUT;
        } else {
            atomic_store_explicit(&dev->queues_ready, true, memory_order_release);
            timing.sync_cmd_status = 0;
            uint64_t reset_num = atomic_load(&dev->cdb_reset_count) + 1;
            fprintf(stderr,
                    "[CDB-RESET] %-12s (SN=%-16s) | reset #%llu completed | CDB=[%s] | sync_admin_cmds=%u | "
                    "lost=%lluus on_bus=%lluus drv_ready=%lluus queue_ready=%lluus | status=OK\n",
                    dev->path, dev->serial_number, (unsigned long long)reset_num, timing.reset_cdb_hex,
                    timing.sync_admin_cmds_sent,
                    (unsigned long long)timing.device_lost_us,
                    (unsigned long long)timing.device_on_bus_us,
                    (unsigned long long)timing.drive_ready_us,
                    (unsigned long long)timing.queue_ready_us);
            fflush(stderr);
        }
    } else {
        /* Simulation backend: execute full CDB translator reset sequence and record realistic timing telemetry */
        timing.device_lost_us = 135;
        nvme_sleep_us(200);
        timing.device_on_bus_us   = nvme_now_us() - t0_us;
        timing.drive_not_ready_us = timing.device_on_bus_us;

        /* Execute translator sync CDB commands (_do_sync_command) */
        nvme_cdb_do_sync_command(dev, &tur_cdb,  NULL,      30000);
        nvme_cdb_do_sync_command(dev, &ssu_cdb,  admin_buf, 30000);
        nvme_cdb_do_sync_command(dev, &inq_cdb,  admin_buf, 30000);
        nvme_cdb_do_sync_command(dev, &log_cdb,  admin_buf, 30000);
        timing.sync_admin_cmds_sent += 4;
        nvme_sleep_us(4000);
        timing.drive_ready_us = nvme_now_us() - t0_us;

        nvme_cdb_do_sync_command(dev, &sync_cdb, NULL, 10000);
        nvme_cdb_do_sync_command(dev, &tur_cdb,  NULL, 10000);
        timing.sync_admin_cmds_sent += 2;
        nvme_sleep_us(6000);
        timing.queue_ready_us  = nvme_now_us() - t0_us;
        timing.sync_cmd_status = 0;
        atomic_store_explicit(&dev->queues_ready, true, memory_order_release);
        uint64_t reset_num = atomic_load(&dev->cdb_reset_count) + 1;
        fprintf(stderr,
                "[CDB-RESET] %-12s (SN=%-16s) | reset #%llu completed | CDB=[%s] | sync_admin_cmds=%u | "
                "lost=%lluus on_bus=%lluus drv_ready=%lluus queue_ready=%lluus | status=OK\n",
                dev->path, dev->serial_number, (unsigned long long)reset_num, timing.reset_cdb_hex,
                timing.sync_admin_cmds_sent,
                (unsigned long long)timing.device_lost_us,
                (unsigned long long)timing.device_on_bus_us,
                (unsigned long long)timing.drive_ready_us,
                (unsigned long long)timing.queue_ready_us);
        fflush(stderr);
        rc = 0;
    }

    nvme_free_aligned(admin_buf);
    atomic_fetch_add(&dev->cdb_reset_count, 1);
    dev->last_reset_timing = timing;
    if (timing_out) *timing_out = timing;
    return rc;
}

int nvme_device_trigger_reset(nvme_device_t *dev, nvme_reset_type_t reset_type) {
    if (reset_type == RESET_NONE) return 0;

    pthread_mutex_lock(&dev->reset_lock);
    uint64_t start_us = nvme_now_us();
    atomic_store(&dev->reset_in_progress, true);
    /* Grace window of 500ms after reset completion for in-flight completions */
    atomic_store(&dev->reset_window_until_ns, nvme_now_ns() + 2000000000ULL);

    int rc = 0;
    if (dev->io_mode == IO_MODE_CDB || reset_type == RESET_CDB) {
        /* Execute pure CDB / _do_sync_command translator reset sequence (NO kernel reset_controller) */
        rc = nvme_cdb_passthru_reset(dev, reset_type, NULL);
    } else if (dev->is_nvme_dev && dev->nvme_ctrl_path[0] != '\0') {
        if (reset_type == RESET_NVME) {
            char reset_path[300], state_path[300], state_buf[64];
            snprintf(reset_path, sizeof(reset_path), "%s/reset_controller", dev->nvme_ctrl_path);
            snprintf(state_path, sizeof(state_path), "%s/state", dev->nvme_ctrl_path);

            /* In CDB passthrough mode (or when controller char device /dev/nvmeX is open),
             * issue direct NVME_IOCTL_RESET matching Chameleon's _do_sync_command, falling back to sysfs */
            int reset_fd = (dev->ctrl_fd >= 0) ? dev->ctrl_fd : dev->fd;
            if (dev->io_mode == IO_MODE_CDB && reset_fd >= 0) {
                if (ioctl(reset_fd, NVME_IOCTL_RESET) < 0) {
                    rc = write_sysfs_str(reset_path, "1\n");
                }
            } else {
                rc = write_sysfs_str(reset_path, "1\n");
            }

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

        /* Also stamp 512-byte sub-sectors (sectors 1..7 inside each 4K block) at Merlin's
         * exact offsets (0x10 = sn_stamp, 0x30 = slba_stamp, 0x40 = time_stamp every 0x200 bytes)
         * before computing payload_crc so both 512B hardware sector stamps and 4K CRC verification hold. */
        for (size_t sec = 1; sec < 8; sec++) {
            uint8_t *sec_ptr = blk + sec * 512;
            uint64_t hw_slba_512 = (lba * 8ULL) + sec;
            uint64_t sn_tag = ((uint64_t)drive_id << 48) | ((uint64_t)thread_id << 32) | (seq & 0xFFFFFFFFULL);
            memcpy(sec_ptr + 0x10, &sn_tag, sizeof(uint64_t));
            memcpy(sec_ptr + 0x30, &hw_slba_512, sizeof(uint64_t));
            memcpy(sec_ptr + 0x40, &now, sizeof(uint64_t));
        }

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

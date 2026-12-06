#include "falcon_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>

static void print_usage(const char *prog) {
    printf("Falcon NVMe I/O Workload Suite v1.0\n");
    printf("Usage: %s [OPTIONS] <device_or_file>\n\n", prog);
    printf("Core Options:\n");
    printf("  -d, --device <path>          Target NVMe device (/dev/nvmeXnY) or simulation file\n");
    printf("  -D, --duration <sec>         Test duration in seconds (default: 10)\n");
    printf("  -G, --segments <N>           Number of LBA grid segments (default: 16)\n");
    printf("  -P, --preset <name>          Preset: 'diagram' (default), 'collision', 'overlay-heavy', 'custom'\n");
    printf("  -T, --threads <N>            Worker threads in custom/collision mode (default: 16)\n");
    printf("  --blue-pct <0-100>           %% Fixed transfer/buffer size threads (default: 45)\n");
    printf("  --red-pct <0-100>            %% Random transfer/buffer size threads (default: 35)\n");
    printf("  --green-pct <0-100>          %% Read Overlay threads (default: 20)\n");
    printf("  --async-pct <0-100>          %% Linux AIO vs synchronous threads (default: 60)\n");
    printf("  --qd-range <min:max>         Random queue depth range for async threads (default: 4:32)\n");
    printf("  --xfer-fixed <bytes>         Fixed transfer size for Blue/Green threads (default: 65536)\n");
    printf("  --xfer-range <min:max>       Random transfer size range for Red threads (default: 4096:262144)\n");
    printf("  --dashed-pct <0-100>         %% Threads with random wait states & LBA skips (default: 50)\n");
    printf("  --pause-range <min:max_us>   Random wait state range in microseconds (default: 50:1500)\n");
    printf("  --skip-range <min:max_lba>   Random LBA skip range in 4K blocks (default: 1:64)\n");
    printf("  --rw-mix <0-100>             Write percentage on Blue/Red threads (default: 70)\n");
    printf("  -X, --pattern <0-3>          Write pattern: 0=Random, 1=Checker, 2=Worst-NAND, 3=Compress\n");
    printf("  -V, --verify                 Enable per-block header/CRC data verification (default: on)\n");
    printf("  --no-verify                  Disable data verification\n");
    printf("  --bus-resets <N>             Inject N controller/bus resets during run (default: 0)\n");
    printf("  --reset-type <nvme|pcie>     Bus reset mechanism (default: nvme)\n");
    printf("  --io-mode <block|cdb>        I/O path: 'block' (AIO/pread) or 'cdb' (Direct CDB / NVMe passthru ioctl)\n");
    printf("  --sim-size <MB>              Simulation file size in MiB if path is not a block dev (default: 64)\n");
    printf("  --json-out <file>            Write structured JSON test report & per-segment telemetry\n");
    printf("  --inject-corrupt-test        Inject 1 deliberate bit-flip to self-test miscompare detection\n");
    printf("  -q, --quiet                  Suppress banner output\n");
    printf("  -h, --help                   Show this help message\n");
}

static void parse_pair_u64(const char *arg, uint64_t *a, uint64_t *b) {
    unsigned long long x = 0, y = 0;
    if (sscanf(arg, "%llu:%llu", &x, &y) == 2) {
        *a = (uint64_t)x;
        *b = (uint64_t)y;
    }
}

int main(int argc, char **argv) {
    falcon_config_t cfg;
    falcon_default_config(&cfg);

    enum {
        OPT_BLUE_PCT = 1000,
        OPT_RED_PCT,
        OPT_GREEN_PCT,
        OPT_ASYNC_PCT,
        OPT_QD_RANGE,
        OPT_XFER_FIXED,
        OPT_XFER_RANGE,
        OPT_DASHED_PCT,
        OPT_PAUSE_RANGE,
        OPT_SKIP_RANGE,
        OPT_RW_MIX,
        OPT_NO_VERIFY,
        OPT_BUS_RESETS,
        OPT_RESET_TYPE,
        OPT_IO_MODE,
        OPT_SIM_SIZE,
        OPT_JSON_OUT,
        OPT_INJECT_CORRUPT
    };

    static struct option long_opts[] = {
        {"device",              required_argument, 0, 'd'},
        {"duration",            required_argument, 0, 'D'},
        {"segments",            required_argument, 0, 'G'},
        {"preset",              required_argument, 0, 'P'},
        {"threads",             required_argument, 0, 'T'},
        {"pattern",             required_argument, 0, 'X'},
        {"verify",              no_argument,       0, 'V'},
        {"quiet",               no_argument,       0, 'q'},
        {"help",                no_argument,       0, 'h'},
        {"blue-pct",            required_argument, 0, OPT_BLUE_PCT},
        {"red-pct",             required_argument, 0, OPT_RED_PCT},
        {"green-pct",           required_argument, 0, OPT_GREEN_PCT},
        {"async-pct",           required_argument, 0, OPT_ASYNC_PCT},
        {"qd-range",            required_argument, 0, OPT_QD_RANGE},
        {"xfer-fixed",          required_argument, 0, OPT_XFER_FIXED},
        {"xfer-range",          required_argument, 0, OPT_XFER_RANGE},
        {"dashed-pct",          required_argument, 0, OPT_DASHED_PCT},
        {"pause-range",         required_argument, 0, OPT_PAUSE_RANGE},
        {"skip-range",          required_argument, 0, OPT_SKIP_RANGE},
        {"rw-mix",              required_argument, 0, OPT_RW_MIX},
        {"no-verify",           no_argument,       0, OPT_NO_VERIFY},
        {"bus-resets",          required_argument, 0, OPT_BUS_RESETS},
        {"reset-type",          required_argument, 0, OPT_RESET_TYPE},
        {"io-mode",             required_argument, 0, OPT_IO_MODE},
        {"sim-size",            required_argument, 0, OPT_SIM_SIZE},
        {"json-out",            required_argument, 0, OPT_JSON_OUT},
        {"inject-corrupt-test", no_argument,       0, OPT_INJECT_CORRUPT},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "d:D:G:P:T:X:Vqh", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'd': snprintf(cfg.device_path, sizeof(cfg.device_path), "%s", optarg); break;
            case 'D': cfg.duration_sec = (uint32_t)atoi(optarg); break;
            case 'G': cfg.num_segments = atoi(optarg); break;
            case 'P': snprintf(cfg.preset, sizeof(cfg.preset), "%s", optarg); break;
            case 'T': cfg.num_threads = atoi(optarg); break;
            case 'X': cfg.pattern = (nvme_pattern_t)atoi(optarg); break;
            case 'V': cfg.verify = true; break;
            case 'q': cfg.quiet = true; break;
            case 'h': print_usage(argv[0]); return 0;
            case OPT_BLUE_PCT:   cfg.blue_pct = atoi(optarg); break;
            case OPT_RED_PCT:    cfg.red_pct = atoi(optarg); break;
            case OPT_GREEN_PCT:  cfg.green_pct = atoi(optarg); break;
            case OPT_ASYNC_PCT:  cfg.async_pct = atoi(optarg); break;
            case OPT_QD_RANGE: {
                uint64_t a = 4, b = 32;
                parse_pair_u64(optarg, &a, &b);
                cfg.qd_min = (int)a;
                cfg.qd_max = (int)b;
                break;
            }
            case OPT_XFER_FIXED: cfg.xfer_fixed = (size_t)strtoull(optarg, NULL, 10); break;
            case OPT_XFER_RANGE: {
                uint64_t a = 4096, b = 262144;
                parse_pair_u64(optarg, &a, &b);
                cfg.xfer_min = (size_t)a;
                cfg.xfer_max = (size_t)b;
                break;
            }
            case OPT_DASHED_PCT: cfg.dashed_pct = atoi(optarg); break;
            case OPT_PAUSE_RANGE:
                parse_pair_u64(optarg, &cfg.pause_min_us, &cfg.pause_max_us);
                break;
            case OPT_SKIP_RANGE:
                parse_pair_u64(optarg, &cfg.skip_min_lba, &cfg.skip_max_lba);
                break;
            case OPT_RW_MIX:     cfg.rw_mix_write_pct = atoi(optarg); break;
            case OPT_NO_VERIFY:  cfg.verify = false; break;
            case OPT_BUS_RESETS: cfg.bus_resets = atoi(optarg); break;
            case OPT_RESET_TYPE:
                if (strcmp(optarg, "pcie") == 0) cfg.reset_type = RESET_PCIE;
                else if (strcmp(optarg, "cdb") == 0) cfg.reset_type = RESET_CDB;
                else cfg.reset_type = RESET_NVME;
                break;
            case OPT_IO_MODE:
                cfg.io_mode = (strcmp(optarg, "cdb") == 0 || strcmp(optarg, "passthru") == 0)
                              ? IO_MODE_CDB : IO_MODE_BLOCK;
                break;
            case OPT_SIM_SIZE:   cfg.sim_size_mb = strtoull(optarg, NULL, 10); break;
            case OPT_JSON_OUT:   snprintf(cfg.json_out, sizeof(cfg.json_out), "%s", optarg); break;
            case OPT_INJECT_CORRUPT: cfg.inject_corrupt_test = true; break;
            default:
                print_usage(argv[0]);
                return 2;
        }
    }

    if (cfg.device_path[0] == '\0' && optind < argc) {
        snprintf(cfg.device_path, sizeof(cfg.device_path), "%s", argv[optind]);
    }

    if (cfg.device_path[0] == '\0') {
        fprintf(stderr, "[ERROR] Target device or simulation file path is required.\n\n");
        print_usage(argv[0]);
        return 2;
    }

    if (!cfg.quiet) {
        printf("================================================================================\n");
        printf(" FALCON I/O WORKLOAD SUITE — Multi-Segment Collision & Overlay Stress\n");
        printf("================================================================================\n");
        printf(" Target        : %s (IO Mode: %s)\n",
               cfg.device_path,
               cfg.io_mode == IO_MODE_CDB ? "CDB / NVMe Passthrough [nvme_scsi_implementer]" : "Block / Kernel AIO");
        printf(" Preset        : %s (%d LBA segments, duration=%us)\n",
               cfg.preset, cfg.num_segments, cfg.duration_sec);
        printf(" Verification  : %s (Pattern=%d, Bus Resets=%d)\n",
               cfg.verify ? "ENABLED" : "DISABLED", (int)cfg.pattern, cfg.bus_resets);
        printf("--------------------------------------------------------------------------------\n");
    }

    falcon_results_t res;
    int rc = falcon_run(&cfg, &res);
    if (rc < 0) {
        return 1;
    }

    if (!cfg.quiet) {
        printf(" Elapsed Time  : %.2f s\n", res.elapsed_sec);
        printf(" Throughput    : %.1f IOPS | %.2f MiB/s\n", res.total_iops, res.total_bw_mib_s);
        printf(" Archetypes    : Blue=%llu | Red=%llu | Green(Overlay)=%llu\n",
               (unsigned long long)res.blue_ios,
               (unsigned long long)res.red_ios,
               (unsigned long long)res.green_ios);
        printf(" Engine Mix    : Sync=%llu | Async(AIO)=%llu | Pauses=%llu | Skips=%llu\n",
               (unsigned long long)res.sync_ios,
               (unsigned long long)res.async_ios,
               (unsigned long long)res.pause_events,
               (unsigned long long)res.skip_events);
        printf(" Write Latency : avg=%.1f us | P99=%.1f us | P99.9=%.1f us | max=%.1f us\n",
               res.write_lat.avg_us, res.write_lat.p99_us, res.write_lat.p999_us, res.write_lat.max_us);
        printf(" Read Latency  : avg=%.1f us | P99=%.1f us | P99.9=%.1f us | max=%.1f us\n",
               res.read_lat.avg_us, res.read_lat.p99_us, res.read_lat.p999_us, res.read_lat.max_us);
        printf(" Ovl Latency   : avg=%.1f us | P99=%.1f us | P99.9=%.1f us | max=%.1f us\n",
               res.overlay_lat.avg_us, res.overlay_lat.p99_us, res.overlay_lat.p999_us, res.overlay_lat.max_us);
        printf(" Integrity     : Verified=%llu | TornSkips=%llu | Miscompares=%llu | Stale=%llu | Misdirect=%llu\n",
               (unsigned long long)res.blocks_verified,
               (unsigned long long)res.torn_write_skips,
               (unsigned long long)res.miscompare_errors,
               (unsigned long long)res.stale_errors,
               (unsigned long long)res.misdirect_errors);
        printf(" Bus Resets    : Triggered=%llu (CDB=%llu) | ResetAborts=%llu | LastRecovery=%.2f ms | UnexpectedIOErr=%llu\n",
               (unsigned long long)res.resets_triggered,
               (unsigned long long)res.cdb_resets_triggered,
               (unsigned long long)res.reset_io_errors,
               res.last_reset_recovery_ms,
               (unsigned long long)res.io_errors);
        if (res.cdb_resets_triggered > 0) {
            printf(" Reset Timing  : CDB=[%s] | Lost=%llu us | OnBus=%llu us | DrvReady=%llu us | QueueReady=%llu us\n",
                   res.last_reset_timing.reset_cdb_hex,
                   (unsigned long long)res.last_reset_timing.device_lost_us,
                   (unsigned long long)res.last_reset_timing.device_on_bus_us,
                   (unsigned long long)res.last_reset_timing.drive_ready_us,
                   (unsigned long long)res.last_reset_timing.queue_ready_us);
        }
        printf("--------------------------------------------------------------------------------\n");
        printf(" LBA Segment Activity (0..%d):\n", res.num_segments - 1);
        for (int s = 0; s < res.num_segments; s++) {
            printf("   Seg[%02d]: W=%-7llu R=%-7llu Ovl=%-7llu Collisions=%llu\n",
                   s,
                   (unsigned long long)res.seg_writes[s],
                   (unsigned long long)res.seg_reads[s],
                   (unsigned long long)res.seg_overlays[s],
                   (unsigned long long)res.seg_collisions[s]);
        }
        if (res.first_error_detail[0] != '\0') {
            printf(" First Error   : %s\n", res.first_error_detail);
        }
        printf("================================================================================\n");
        printf(" VERDICT       : %s\n", res.passed ? "PASS (Zero Data Integrity or Unexpected I/O Errors)" : "FAIL");
        printf("================================================================================\n");
    }

    return res.passed ? 0 : 1;
}

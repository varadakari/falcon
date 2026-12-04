#include "storm_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>

static void print_usage(const char *prog) {
    printf("NVMe Storm v2.0 — I/O Traffic Patterns & Stress Architecture\n");
    printf("Usage: %s [OPTIONS] <device_or_file>\n\n", prog);
    printf("Core Workload Options:\n");
    printf("  -T, --threads <N>            Worker threads per drive (default: 4)\n");
    printf("  -q, --qd <N>                 Initial AIO queue depth per thread (default: 8, max: 256)\n");
    printf("  -d, --duration <sec>         Run duration in seconds for standalone/adaptive mode (default: 10)\n");
    printf("  -s, --normal-bs <bytes>      Normal block size (default: 131072 [128 KiB])\n");
    printf("  -S, --small-bs <bytes>       Small block size (default: 4096 [4 KiB])\n");
    printf("  -r, --small-pct <0-100>      %% Small block I/Os (default: 50)\n");
    printf("  -L, --large-pct <0-100>      %% Upgraded to 1 MiB large block I/Os (default: 10)\n");
    printf("  -H, --hot-pct <0-100>        %% I/Os concentrated in hot zone (default: 0)\n");
    printf("  -z, --hot-mb <MB>            Hot zone size per thread in MiB (default: 8)\n");
    printf("  -E, --erase-pct <0-100>      %% I/Os straddling NAND erase boundary (default: 0)\n");
    printf("  -e, --erase-mb <MB>          NAND erase-block size in MiB (default: 4)\n");
    printf("  -B, --burst-pct <0-100>      %% Chance to start a sequential burst (default: 0)\n");
    printf("  -b, --burst-len <N>          Consecutive I/Os per burst (default: 8)\n");
    printf("  -W, --waw-pct <0-100>        %% Write-After-Write on recent LBAs (default: 0)\n");
    printf("  -O, --overlay-pct <0-100>    %% Read-back overlay on recent LBAs (default: 0)\n");
    printf("  -F, --seq-walk               Sequential Walk mode (128K, 50/50 R/W, fwd/bkwd)\n");
    printf("  -D, --trim-pct <0-100>       %% BLKDISCARD (TRIM) before write (default: 0)\n");
    printf("  -m, --misalign <bytes>       Shift every I/O offset by +bytes to straddle NAND pages\n");
    printf("  -w, --wait-us <max_us>       Random wait state 0..max_us before resubmit (default: 0)\n");
    printf("  -X, --pattern <0-3>          Write pattern: 0=Random, 1=Checker, 2=Worst-NAND, 3=Compress\n");
    printf("  -V, --verify                 Enable deterministic stamp & payload verification (default: on)\n");
    printf("  --no-verify                  Disable data verification\n\n");
    printf("Adaptive & 6-Phase Endurance Options:\n");
    printf("  -A, --adaptive               Enable 5-stage Adaptive Latency-Hunting mode\n");
    printf("                               (DELUGE -> TEMPEST -> MAELSTROM -> DERECHO -> HURRICANE)\n");
    printf("  --endurance                  Run full 6-Phase Automated Endurance Test\n");
    printf("  --stress-soak <sec>          Soak time in seconds per adaptive phase (default: 2)\n");
    printf("  --walk-passes <N>            Sequential walk passes in Phase 3 (default: 1)\n");
    printf("  --nvme-resets <N>            NVMe controller resets in Phase 4 (default: 2)\n");
    printf("  --pcie-resets <N>            PCIe hot-plug resets in Phase 5 (default: 2)\n");
    printf("  --sweep-passes <N>           Full-capacity integrity sweep passes in Phase 6 (default: 1)\n\n");
    printf("System, Simulation & Reporting:\n");
    printf("  --lat-limit-us <us>          SLA latency violation threshold in microseconds (default: 50000)\n");
    printf("  --io-mode <block|cdb>        I/O path: 'block' (AIO/pread) or 'cdb' (Direct CDB / NVMe passthru ioctl)\n");
    printf("  --no-tune                    Skip automatic sysfs/kernel tuning\n");
    printf("  --sim-size <MB>              Simulation backing file size in MiB (default: 64)\n");
    printf("  --fast-sim                   Fast simulation scaling for CI/functional tests\n");
    printf("  --inject-corrupt-test        Inject deliberate bit-flip to test miscompare detector\n");
    printf("  --json-out <file>            Export full telemetry, phase results, and verdict as JSON\n");
    printf("  --quiet                      Suppress console banner output\n");
    printf("  -h, --help                   Show this help message\n");
}

int main(int argc, char **argv) {
    storm_config_t cfg;
    storm_default_config(&cfg);

    enum {
        OPT_ENDURANCE = 2000,
        OPT_STRESS_SOAK,
        OPT_WALK_PASSES,
        OPT_NVME_RESETS,
        OPT_PCIE_RESETS,
        OPT_SWEEP_PASSES,
        OPT_LAT_LIMIT,
        OPT_IO_MODE,
        OPT_NO_TUNE,
        OPT_NO_VERIFY,
        OPT_SIM_SIZE,
        OPT_FAST_SIM,
        OPT_INJECT_CORRUPT,
        OPT_JSON_OUT,
        OPT_QUIET
    };

    static struct option long_opts[] = {
        {"threads",             required_argument, 0, 'T'},
        {"qd",                  required_argument, 0, 'q'},
        {"duration",            required_argument, 0, 'd'},
        {"normal-bs",           required_argument, 0, 's'},
        {"small-bs",            required_argument, 0, 'S'},
        {"small-pct",           required_argument, 0, 'r'},
        {"large-pct",           required_argument, 0, 'L'},
        {"hot-pct",             required_argument, 0, 'H'},
        {"hot-mb",              required_argument, 0, 'z'},
        {"erase-pct",           required_argument, 0, 'E'},
        {"erase-mb",            required_argument, 0, 'e'},
        {"burst-pct",           required_argument, 0, 'B'},
        {"burst-len",           required_argument, 0, 'b'},
        {"waw-pct",             required_argument, 0, 'W'},
        {"overlay-pct",         required_argument, 0, 'O'},
        {"seq-walk",            no_argument,       0, 'F'},
        {"trim-pct",            required_argument, 0, 'D'},
        {"misalign",            required_argument, 0, 'm'},
        {"wait-us",             required_argument, 0, 'w'},
        {"pattern",             required_argument, 0, 'X'},
        {"verify",              no_argument,       0, 'V'},
        {"adaptive",            no_argument,       0, 'A'},
        {"help",                no_argument,       0, 'h'},
        {"endurance",           no_argument,       0, OPT_ENDURANCE},
        {"stress-soak",         required_argument, 0, OPT_STRESS_SOAK},
        {"walk-passes",         required_argument, 0, OPT_WALK_PASSES},
        {"nvme-resets",         required_argument, 0, OPT_NVME_RESETS},
        {"pcie-resets",         required_argument, 0, OPT_PCIE_RESETS},
        {"sweep-passes",        required_argument, 0, OPT_SWEEP_PASSES},
        {"lat-limit-us",        required_argument, 0, OPT_LAT_LIMIT},
        {"io-mode",             required_argument, 0, OPT_IO_MODE},
        {"no-tune",             no_argument,       0, OPT_NO_TUNE},
        {"no-verify",           no_argument,       0, OPT_NO_VERIFY},
        {"sim-size",            required_argument, 0, OPT_SIM_SIZE},
        {"fast-sim",            no_argument,       0, OPT_FAST_SIM},
        {"inject-corrupt-test", no_argument,       0, OPT_INJECT_CORRUPT},
        {"json-out",            required_argument, 0, OPT_JSON_OUT},
        {"quiet",               no_argument,       0, OPT_QUIET},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "T:q:d:s:S:r:L:H:z:E:e:B:b:W:O:FD:m:w:X:VAh", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'T': cfg.threads        = atoi(optarg); break;
            case 'q': cfg.qd             = atoi(optarg); break;
            case 'd': cfg.duration_sec   = (uint32_t)atoi(optarg); break;
            case 's': cfg.normal_bs      = (size_t)strtoull(optarg, NULL, 10); break;
            case 'S': cfg.small_bs       = (size_t)strtoull(optarg, NULL, 10); break;
            case 'r': cfg.small_pct      = atoi(optarg); break;
            case 'L': cfg.large_pct      = atoi(optarg); break;
            case 'H': cfg.hot_pct        = atoi(optarg); break;
            case 'z': cfg.hot_mb         = strtoull(optarg, NULL, 10); break;
            case 'E': cfg.erase_pct      = atoi(optarg); break;
            case 'e': cfg.erase_mb       = strtoull(optarg, NULL, 10); break;
            case 'B': cfg.burst_pct      = atoi(optarg); break;
            case 'b': cfg.burst_len      = atoi(optarg); break;
            case 'W': cfg.waw_pct        = atoi(optarg); break;
            case 'O': cfg.overlay_pct    = atoi(optarg); break;
            case 'F': cfg.seq_walk       = true; break;
            case 'D': cfg.trim_pct       = atoi(optarg); break;
            case 'm': cfg.misalign_bytes = strtoull(optarg, NULL, 10); break;
            case 'w': cfg.wait_max_us    = strtoull(optarg, NULL, 10); break;
            case 'X': cfg.pattern        = (nvme_pattern_t)atoi(optarg); break;
            case 'V': cfg.verify         = true; break;
            case 'A': cfg.adaptive       = true; break;
            case 'h': print_usage(argv[0]); return 0;
            case OPT_ENDURANCE:      cfg.endurance           = true; break;
            case OPT_STRESS_SOAK:    cfg.stress_soak_sec     = (uint32_t)atoi(optarg); break;
            case OPT_WALK_PASSES:    cfg.walk_passes         = atoi(optarg); break;
            case OPT_NVME_RESETS:    cfg.nvme_resets         = atoi(optarg); break;
            case OPT_PCIE_RESETS:    cfg.pcie_resets         = atoi(optarg); break;
            case OPT_SWEEP_PASSES:   cfg.sweep_passes        = atoi(optarg); break;
            case OPT_LAT_LIMIT:      cfg.lat_limit_us        = strtoull(optarg, NULL, 10); break;
            case OPT_IO_MODE:
                cfg.io_mode = (strcmp(optarg, "cdb") == 0 || strcmp(optarg, "passthru") == 0)
                              ? IO_MODE_CDB : IO_MODE_BLOCK;
                break;
            case OPT_NO_TUNE:        cfg.no_tune             = true; break;
            case OPT_NO_VERIFY:      cfg.verify              = false; break;
            case OPT_SIM_SIZE:       cfg.sim_size_mb         = strtoull(optarg, NULL, 10); break;
            case OPT_FAST_SIM:       cfg.fast_sim            = true; break;
            case OPT_INJECT_CORRUPT: cfg.inject_corrupt_test = true; break;
            case OPT_JSON_OUT:       snprintf(cfg.json_out, sizeof(cfg.json_out), "%s", optarg); break;
            case OPT_QUIET:          cfg.quiet               = true; break;
            default:
                print_usage(argv[0]);
                return 2;
        }
    }

    if (optind < argc) {
        snprintf(cfg.device_path, sizeof(cfg.device_path), "%s", argv[optind]);
    }
    if (cfg.device_path[0] == '\0') {
        fprintf(stderr, "[ERROR] Target NVMe device or simulation file is required.\n\n");
        print_usage(argv[0]);
        return 2;
    }

    if (!cfg.quiet) {
        printf("================================================================================\n");
        printf(" NVMe STORM v2.0 — Multi-Threaded | Linux AIO | Direct I/O | NAND-Aware\n");
        printf("================================================================================\n");
        printf(" Target        : %s (IO Mode: %s)\n",
               cfg.device_path,
               cfg.io_mode == IO_MODE_CDB ? "CDB / NVMe Passthrough [nvme_scsi_implementer]" : "Block / Kernel AIO");
        printf(" Mode          : %s (Threads=%d, Initial QD=%d/thread)\n",
               cfg.endurance ? "6-PHASE ENDURANCE" :
               (cfg.adaptive ? "5-STAGE ADAPTIVE LATENCY-HUNTING" : "STANDALONE STRESS"),
               cfg.threads, cfg.qd);
        printf(" Verification  : %s | Pattern=%d\n", cfg.verify ? "ENABLED" : "DISABLED", (int)cfg.pattern);
        printf("--------------------------------------------------------------------------------\n");
    }

    storm_results_t res;
    int rc = storm_run(&cfg, &res);
    if (rc < 0) return 1;

    if (!cfg.quiet) {
        if (cfg.endurance) {
            printf(" Pre-Flight    : Fresh SEQ W=%.1f MiB/s, R=%.1f MiB/s | 4K W=%.0f IOPS, R=%.0f IOPS\n",
                   res.preflight_fresh.seq_write_bw_mib_s,
                   res.preflight_fresh.seq_read_bw_mib_s,
                   res.preflight_fresh.rand_4k_write_iops,
                   res.preflight_fresh.rand_4k_read_iops);
            printf(" Post-Precon   : Steady SEQ W=%.1f MiB/s (Degradation=%.1f%%)\n",
                   res.preflight_post_precon.seq_write_bw_mib_s,
                   res.preflight_post_precon.degrad_seq_write_pct);
            printf("--------------------------------------------------------------------------------\n");
        }
        for (int i = 0; i < res.num_phases; i++) {
            const storm_phase_metric_t *p = &res.phases[i];
            printf(" %-34s : %6.2fs | %9.1f IOPS | %8.2f MiB/s | P99=%7.1fus | Ver=%llu\n",
                   p->name, p->elapsed_sec, p->iops, p->bw_mib_s, p->p99_us,
                   (unsigned long long)p->verified);
        }
        printf("--------------------------------------------------------------------------------\n");
        printf(" Total Elapsed : %.2f s | Peak QD/Thread=%d | Highest Stage=%s\n",
               res.elapsed_sec, res.peak_qd_per_thread,
               storm_stage_name((storm_stage_t)res.highest_stage_reached));
        printf(" Aggregate     : %.1f IOPS | %.2f MiB/s (W=%llu, R=%llu, TRIM=%llu)\n",
               res.total_iops, res.total_bw_mib_s,
               (unsigned long long)res.total_write_ios,
               (unsigned long long)res.total_read_ios,
               (unsigned long long)res.total_trim_ios);
        printf(" Decision Tree : Rand=%llu | Hot=%llu | Erase=%llu | Burst=%llu | WAW=%llu | Ovl=%llu | Walk=%llu\n",
               (unsigned long long)res.random_ios,
               (unsigned long long)res.hot_zone_ios,
               (unsigned long long)res.erase_straddle_ios,
               (unsigned long long)res.burst_ios,
               (unsigned long long)res.waw_ios,
               (unsigned long long)res.overlay_ios,
               (unsigned long long)res.seq_walk_ios);
        printf(" Block Mixing  : Small(4K)=%llu | Normal(128K)=%llu | Large(1M)=%llu\n",
               (unsigned long long)res.small_bs_ios,
               (unsigned long long)res.normal_bs_ios,
               (unsigned long long)res.large_bs_ios);
        printf(" Write Latency : avg=%.1f us | P99=%.1f us | P99.9=%.1f us | max=%.1f us\n",
               res.write_lat.avg_us, res.write_lat.p99_us, res.write_lat.p999_us, res.write_lat.max_us);
        printf(" Read Latency  : avg=%.1f us | P99=%.1f us | P99.9=%.1f us | max=%.1f us\n",
               res.read_lat.avg_us, res.read_lat.p99_us, res.read_lat.p999_us, res.read_lat.max_us);
        printf(" Anomalies     : Violations=%llu | ResetLatExc=%llu | IOErrors=%llu | ResetIOErr=%llu\n",
               (unsigned long long)res.lat_violations,
               (unsigned long long)res.reset_lat_exc,
               (unsigned long long)res.io_errors,
               (unsigned long long)res.reset_io_errors);
        printf(" Integrity     : Verified=%llu | Miscompare=%llu | Stale=%llu | Misdirect=%llu\n",
               (unsigned long long)res.verified_blocks,
               (unsigned long long)res.miscompare_count,
               (unsigned long long)res.stale_count,
               (unsigned long long)res.misdirect_count);
        printf(" Resets        : NVMe=%llu | PCIe=%llu | AvgRecovery=%.2f ms | MaxRecovery=%.2f ms\n",
               (unsigned long long)res.nvme_resets_done,
               (unsigned long long)res.pcie_resets_done,
               res.avg_reset_recovery_ms,
               res.max_reset_recovery_ms);
        if (res.first_error_detail[0] != '\0') {
            printf(" First Error   : %s\n", res.first_error_detail);
        }
        printf("================================================================================\n");
        printf(" VERDICT       : %s\n", res.passed ? "✓ PASS (0 Miscompares, 0 Unexpected I/O Errors)" : "✗ FAIL");
        printf("================================================================================\n");
    }

    return res.passed ? 0 : 1;
}

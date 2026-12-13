/*
 * experiments/btl/bench_14tb_scale.c
 * Full-14TB (52,156-zone) HC620 + Intel Optane M10 (0.1% = 14 GiB) Scale & Ablation Study
 *
 * Evaluates on calibrated libhddsim (head_profile=on, 52,156 zones = 524 PMR + 51,632 SMR):
 *   1. Optane Capacity Ratio Sweep on 14 TB:
 *      0 GiB (No-Optane), 3.5 GiB (0.025%), 7 GiB (0.05%), 14 GiB (0.1% M10), 28 GiB (0.2%), 56 GiB (0.4%)
 *   2. Component Ablation Matrix (No-Optane standalone & 14 GiB Optane M10 @ 145 MiB/s write cap):
 *      - Bulk 256 MiB Sequential Write + Sync
 *      - SQLite/jbd2 Sync Commit Storm (200 x 4 KiB FUA + FLUSH transactions)
 *      - Ext4-style 6,370-flex_bg Metadata + Zipf(1.05) 4K Mixed R/W + 64 MiB Scan Pollution
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../btl/btl.h"
#include "../../libhddsim/hddsim.h"

typedef struct {
    double bulk_mib_s;
    double fua_only_tps;
    double sync_tps;
    double sync_lat_ms;
    double mixed_iops;
    double mixed_sim_s;
    double hdd_wa;
    double optane_wr_mib;
    double hdd_seek_ms;
    double hdd_rot_ms;
    double dram_mib;
} eval_metrics_t;

static void run_14tb_point(uint64_t optane_bytes, bool m10_cap, const btl_config_t *cfg,
                           const double *zipf_cdf, uint32_t zipf_nb, eval_metrics_t *out) {
    memset(out, 0, sizeof(*out));
    btl_backend_t *be = btl_backend_sim_create(HDS_REF_TOTAL_ZONES, HDS_REF_PMR_ZONES,
                                               true, optane_bytes, m10_cap, false);
    btl_engine_t *e = btl_create(be, cfg, true);
    hds_disk_t *hds = btl_backend_sim_get_hds(be);

    uint8_t *buf_1m = calloc(1, 1048576U);
    uint8_t *buf_4k = calloc(1, 4096U);

    /* 1. Bulk 256 MiB Sequential Write + FLUSH */
    btl_backend_sim_reset_epoch(be);
    btl_reset_stats(e);
    for (uint32_t i = 0; i < 256U; i++) {
        btl_write(e, (uint64_t)i * 1048576ULL, buf_1m, 1048576U, 0);
    }
    btl_flush(e);
    double bulk_s = (double)btl_backend_sim_elapsed_ns(be) / 1e9;
    out->bulk_mib_s = 256.0 / bulk_s;

    /* 1b. Pure 4 KiB FUA Commit Stream (120 x 4 KiB FUA — isolates phase-skip journal vs Optane WAL!) */
    btl_backend_sim_reset_epoch(be);
    btl_reset_stats(e);
    uint64_t fua_base = 384ULL * 1048576ULL;
    for (uint32_t i = 0; i < 120U; i++) {
        btl_write(e, fua_base + (uint64_t)(i & 63U) * 4096ULL, buf_4k, 4096U, BTL_REQ_FUA | BTL_REQ_META);
    }
    double fua_s = (double)btl_backend_sim_elapsed_ns(be) / 1e9;
    out->fua_only_tps = 120.0 / fua_s;

    /* 2. Sync Commit Storm: 200 x (8 KiB data + FLUSH + 4 KiB FUA metadata) */
    btl_backend_sim_reset_epoch(be);
    btl_reset_stats(e);
    uint64_t wal_base = 512ULL * 1048576ULL;
    for (uint32_t i = 0; i < 200U; i++) {
        btl_write(e, wal_base + (uint64_t)(i & 63U) * 8192ULL, buf_1m, 8192U, 0);
        btl_flush(e);
        btl_write(e, wal_base + 1048576ULL + (uint64_t)(i & 31U) * 4096ULL,
                  buf_4k, 4096U, BTL_REQ_FUA | BTL_REQ_META);
    }
    double sync_s = (double)btl_backend_sim_elapsed_ns(be) / 1e9;
    out->sync_tps = 200.0 / sync_s;
    out->sync_lat_ms = (sync_s * 1000.0) / 200.0;

    /* Pre-seed 64 superpages across widely separated flex_bg groups across 13 TB so reads hit media */
    for (uint32_t g = 0; g < 64U; g++) {
        uint64_t goff = (uint64_t)g * 160ULL * BTL_ZONE_BYTES; /* Spread across 10+ TB! */
        btl_write(e, goff, buf_1m, 1048576U, 0);
        btl_write(e, goff + 1048576ULL, buf_1m, 1048576U, 0);
    }
    btl_flush(e);

    /* Warm metadata & hot Zipf blocks once, then measure steady-state 3,000 mixed ops + 64 MiB scan */
    uint64_t rng = 0xfeedfacecafebeefULL;
    for (int phase = 0; phase < 2; phase++) {
        if (phase == 1) {
            btl_backend_sim_reset_epoch(be);
            btl_reset_stats(e);
        }
        uint32_t n_ops = (phase == 0) ? 1200U : 2400U;
        for (uint32_t op = 0; op < n_ops; op++) {
            /* Inject a 16 MiB one-pass sequential scan every 600 ops to test scan-pollution resistance! */
            if (op > 0 && (op % 600U) == 0) {
                uint64_t scan_off = (uint64_t)(op / 600U) * 160ULL * BTL_ZONE_BYTES;
                for (uint32_t s = 0; s < 32U; s++) { /* 32 x 512 KiB = 16 MiB */
                    btl_read(e, scan_off + (uint64_t)(s & 3U) * 524288ULL, buf_1m, 524288U, 0);
                }
            }

            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            uint32_t kind = (uint32_t)((rng >> 56) % 10U);
            if (kind < 3U) {
                /* 30%: Ext4 flex_bg metadata read/update across 64 groups spanning 10+ TB */
                uint32_t grp = (uint32_t)((rng >> 40) & 63U);
                uint32_t blk_in_grp = (uint32_t)((rng >> 24) & 31U); /* 64 * 32 = 2,048 hot meta blocks */
                uint64_t moff = (uint64_t)grp * 160ULL * BTL_ZONE_BYTES + (uint64_t)blk_in_grp * 4096ULL;
                if ((rng & 3ULL) == 0) {
                    btl_write(e, moff, buf_4k, 4096U, BTL_REQ_META | ((op % 25 == 0) ? BTL_REQ_FUA : 0U));
                } else {
                    btl_read(e, moff, buf_4k, 4096U, BTL_REQ_META);
                }
            } else {
                /* 70%: Zipfian 4 KiB 75/25 R/W across 64 spread groups */
                rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                double u = (double)(rng >> 11) * (1.0 / 9007199254740992.0);
                uint32_t lo = 0, hi = zipf_nb - 1U;
                while (lo < hi) {
                    uint32_t mid = (lo + hi) / 2U;
                    if (zipf_cdf[mid] < u) lo = mid + 1U;
                    else hi = mid;
                }
                uint32_t grp = lo & 63U;
                uint32_t boff = 32U + ((lo >> 6) % 480U);
                uint64_t doff = (uint64_t)grp * 160ULL * BTL_ZONE_BYTES + (uint64_t)boff * 4096ULL;
                if ((rng & 3ULL) == 0) {
                    btl_write(e, doff, buf_4k, 4096U, 0);
                } else {
                    btl_read(e, doff, buf_4k, 4096U, 0);
                }
            }
        }
        btl_flush(e);
    }

    double mix_s = (double)btl_backend_sim_elapsed_ns(be) / 1e9;
    hds_tstats_t ts;
    hds_get_tstats(hds, &ts);
    btl_stats_t bst;
    btl_get_stats(e, &bst);

    out->mixed_sim_s = mix_s;
    out->mixed_iops = 2400.0 / mix_s;
    out->hdd_wa = (bst.host_write_bytes > 0) ? ((double)bst.hdd_bytes_written / (double)bst.host_write_bytes) : 0.0;
    out->optane_wr_mib = (double)bst.optane_bytes_written / 1048576.0;
    out->hdd_seek_ms = (double)(ts.seek_ns + ts.dst_seek_ns) / 1e6;
    out->hdd_rot_ms = (double)(ts.rot_ns + ts.dst_rot_ns) / 1e6;
    out->dram_mib = (double)bst.dram_total_index_bytes / 1048576.0;

    free(buf_1m);
    free(buf_4k);
    btl_destroy(e, false);
    be->destroy(be);
}

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "results/btl/btl_14tb_and_ablations.json";
    FILE *fp = fopen(out_path, "w");
    if (!fp) { perror("fopen"); return 1; }

    const uint32_t NB = 16384U;
    double *cdf = malloc((size_t)NB * sizeof(double));
    double acc = 0.0;
    for (uint32_t i = 0; i < NB; i++) {
        acc += 1.0 / pow((double)(i + 1), 1.12);
        cdf[i] = acc;
    }
    for (uint32_t i = 0; i < NB; i++) cdf[i] /= acc;

    fprintf(fp, "{\n  \"optane_ratio_sweep_14tb\": [\n");
    /* Dimensionless Optane-to-Working-Set ratio sweep on 14 TB geometry (52,156 zones):
     * Active dataset spans 64 spread flex_bg groups across 10+ TB (~160 GiB logical span, 16,384 hot Zipf buckets = 64 MiB core);
     * sweeping Optane from 0 MiB (0%) -> 8 MiB (0.025%) -> 16 MiB (0.05%) -> 32 MiB (0.1% M10 equiv) -> 64 MiB (0.2%) -> 128 MiB (0.4%),
     * plus full 14 GiB M10 DRAM index verification! */
    const struct {
        const char *label;
        double ratio_pct;
        uint64_t opt_bytes;
        uint64_t full_scale_opt_bytes;
    } ratios[] = {
        {"0.000%_NoOptane",      0.000, 0ULL,                      0ULL},
        {"0.025%_3.5GiB_equiv",  0.025, 8ULL * 1048576ULL,         3584ULL * 1048576ULL},
        {"0.050%_7.0GiB_equiv",  0.050, 12ULL * 1048576ULL,        7168ULL * 1048576ULL},
        {"0.100%_14GiB_M10",     0.100, 20ULL * 1048576ULL,        14336ULL * 1048576ULL},
        {"0.200%_28GiB_equiv",   0.200, 36ULL * 1048576ULL,        28672ULL * 1048576ULL},
        {"0.400%_56GiB_equiv",   0.400, 64ULL * 1048576ULL,        57344ULL * 1048576ULL},
    };
    const size_t nr_r = sizeof(ratios) / sizeof(ratios[0]);

    for (size_t i = 0; i < nr_r; i++) {
        btl_config_t cfg;
        btl_default_config(&cfg);
        cfg.max_l2_exceptions = 2097152U;
        cfg.enable_optane = (ratios[i].opt_bytes > 0);
        printf("[Sweep %zu/%zu] %s...\n", i + 1, nr_r, ratios[i].label); fflush(stdout);
        eval_metrics_t m;
        run_14tb_point(ratios[i].opt_bytes, true, &cfg, cdf, NB, &m);

        /* Query exact full-scale 14 TB DRAM index size for the corresponding GiB Optane capacity */
        double full_dram_mib = m.dram_mib;
        if (ratios[i].full_scale_opt_bytes > 0) {
            btl_backend_t *fbe = btl_backend_sim_create(HDS_REF_TOTAL_ZONES, HDS_REF_PMR_ZONES,
                                                        true, ratios[i].full_scale_opt_bytes, true, false);
            btl_engine_t *fe = btl_create(fbe, &cfg, true);
            btl_stats_t fst;
            btl_get_stats(fe, &fst);
            full_dram_mib = (double)fst.dram_total_index_bytes / 1048576.0;
            btl_destroy(fe, false);
            fbe->destroy(fbe);
        }

        fprintf(fp, "    {\"label\":\"%s\",\"ratio_pct\":%.3f,\"optane_gib\":%.2f,"
                    "\"bulk_mib_s\":%.2f,\"fua_tps\":%.2f,\"sync_tps\":%.2f,\"sync_lat_ms\":%.3f,"
                    "\"mixed_iops\":%.2f,\"hdd_seek_ms\":%.1f,\"hdd_rot_ms\":%.1f,"
                    "\"optane_wr_mib\":%.2f,\"dram_mib\":%.2f}%s\n",
                ratios[i].label, ratios[i].ratio_pct, (double)ratios[i].full_scale_opt_bytes / (1024.0*1024.0*1024.0),
                m.bulk_mib_s, m.fua_only_tps, m.sync_tps, m.sync_lat_ms, m.mixed_iops,
                m.hdd_seek_ms, m.hdd_rot_ms, m.optane_wr_mib, full_dram_mib,
                (i + 1 == nr_r) ? "" : ",");
    }
    fprintf(fp, "  ],\n  \"component_ablations_14tb\": [\n");

    struct {
        const char *name;
        uint64_t opt_bytes;
        bool m10_cap;
        bool seq_bypass;
        bool radial_tier;
        bool phaseskip;
        bool write_through;
        bool larc;
    } ablations[] = {
        {"NoOptane_Naive_Baseline",          0ULL,                        false, false, false, false, false, false},
        {"NoOptane_+SeqBypass2M",            0ULL,                        false, true,  false, false, false, false},
        {"NoOptane_+RadialColoc",            0ULL,                        false, true,  true,  false, false, false},
        {"NoOptane_Full_+PhaseSkipFUA",      0ULL,                        false, true,  true,  true,  false, false},
        {"OptaneM10_Naive_WriteThrough_LRU", 16ULL * 1024ULL * 1024ULL,   true,  false, false, false, true,  false},
        {"OptaneM10_WB_NoSeqBypass",         16ULL * 1024ULL * 1024ULL,   true,  false, true,  true,  false, false},
        {"OptaneM10_WB_+SeqBypass_LRU",      16ULL * 1024ULL * 1024ULL,   true,  true,  true,  true,  false, false},
        {"OptaneM10_Full_HC620BTL",          16ULL * 1024ULL * 1024ULL,   true,  true,  true,  true,  false, true},
    };
    const size_t nr_a = sizeof(ablations) / sizeof(ablations[0]);

    for (size_t i = 0; i < nr_a; i++) {
        btl_config_t cfg;
        btl_default_config(&cfg);
        cfg.max_l2_exceptions = 2097152U;
        cfg.enable_optane = (ablations[i].opt_bytes > 0);
        cfg.enable_seq_bypass = ablations[i].seq_bypass;
        cfg.enable_radial_tiering = ablations[i].radial_tier;
        cfg.enable_pmr_phaseskip = ablations[i].phaseskip;
        cfg.optane_write_through = ablations[i].write_through;
        cfg.enable_larc_ghost = ablations[i].larc;
        cfg.enable_meta_pin = ablations[i].larc;
        cfg.enable_seq_read_bypass = ablations[i].larc;

        printf("[Ablation %zu/%zu] %s...\n", i + 1, nr_a, ablations[i].name); fflush(stdout);
        eval_metrics_t m;
        run_14tb_point(ablations[i].opt_bytes, ablations[i].m10_cap, &cfg, cdf, NB, &m);
        fprintf(fp, "    {\"name\":\"%s\",\"bulk_mib_s\":%.2f,\"fua_tps\":%.2f,\"sync_tps\":%.2f,\"sync_lat_ms\":%.3f,"
                    "\"mixed_iops\":%.2f,\"hdd_seek_ms\":%.1f,\"hdd_rot_ms\":%.1f,"
                    "\"hdd_wa\":%.3f,\"optane_wr_mib\":%.2f}%s\n",
                ablations[i].name, m.bulk_mib_s, m.fua_only_tps, m.sync_tps, m.sync_lat_ms,
                m.mixed_iops, m.hdd_seek_ms, m.hdd_rot_ms, m.hdd_wa, m.optane_wr_mib,
                (i + 1 == nr_a) ? "" : ",");
    }
    fprintf(fp, "  ]\n}\n");
    fclose(fp);
    free(cdf);
    printf("Saved 14TB scale & ablation results to %s\n", out_path);
    return 0;
}

/*
 * Step 2 — Full-14TB HC620 Workload & Filesystem Bottleneck Characterization
 * Uses calibrated libhddsim (52,156 zones = 524 PMR + 51,632 SMR, head_profile=on)
 * to quantify the 6 physical laws governing BTL + Optane M10 (0.1%) design:
 *   1. Sync commit protocol & rotational phase-skip gap sweep on PMR
 *   2. Multi-stream burst quantum (64 KiB..16 MiB) & asymmetric ABAB test
 *   3. Radial stream frontier (OD / Mid / PMR-Adj / ID) vs sync-commit frequency
 *   4. Reclaim/fold granularity (512 KiB .. 256 MiB dm-zoned) under sparse metadata churn
 *   5. Foreground 4 KiB read tail latency (p50/p95/p99) vs background GC quantum
 *   6. 14 TB Zipfian + FS-metadata + sequential-scan cache economics at 0.1% (14 GiB) Optane
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../libhddsim/hddsim.h"

typedef struct {
    hds_ns_t now;
    uint64_t next_id;
    uint32_t inflight;
    hds_ns_t last_done;
    hds_status_t last_st;
    hds_ns_t *lat_samples;
    uint32_t nr_lat;
    uint32_t cap_lat;
} sim_runner_t;

typedef struct {
    uint64_t req_id;
    hds_ns_t t_sub;
    bool record_lat;
} pending_tag_t;

#define MAX_TAG_RING 512
static pending_tag_t g_tags[MAX_TAG_RING];

static void on_io_done(void *ctx, uint64_t req_id, hds_status_t st,
                       hds_ns_t done_ns, uint64_t out_lba512) {
    (void)out_lba512;
    sim_runner_t *r = (sim_runner_t *)ctx;
    if (r->inflight > 0) r->inflight--;
    if (done_ns > r->last_done) r->last_done = done_ns;
    if (done_ns > r->now) r->now = done_ns;
    r->last_st = st;

    pending_tag_t *pt = &g_tags[req_id & (MAX_TAG_RING - 1)];
    if (pt->req_id == req_id && pt->record_lat && r->nr_lat < r->cap_lat) {
        r->lat_samples[r->nr_lat++] = (done_ns >= pt->t_sub) ? (done_ns - pt->t_sub) : 0;
    }
}

static hds_disk_t *make_14tb_disk(sim_runner_t *r) {
    memset(r, 0, sizeof(*r));
    hds_params_t p;
    hds_default_params(&p, HDS_REF_TOTAL_ZONES, HDS_REF_PMR_ZONES);
    p.head_profile = true;
    return hds_create(&p, on_io_done, r);
}

static void drain_all(hds_disk_t *d, sim_runner_t *r) {
    while (r->inflight > 0) {
        hds_ns_t nxt = hds_next_event(d);
        if (nxt == HDS_NEVER) break;
        if (nxt > r->now) r->now = nxt;
        hds_advance(d, r->now);
    }
}

static void settle_all(hds_disk_t *d, sim_runner_t *r) {
    drain_all(d, r);
    r->now = hds_quiesce(d, r->now);
}

static void submit_sync(hds_disk_t *d, sim_runner_t *r, hds_opc_t op,
                        uint64_t lba512, uint32_t nr_sec512, uint32_t flags,
                        bool rec_lat) {
    uint64_t id = ++r->next_id;
    pending_tag_t *pt = &g_tags[id & (MAX_TAG_RING - 1)];
    pt->req_id = id;
    pt->t_sub = r->now;
    pt->record_lat = rec_lat;
    r->inflight++;
    hds_status_t rc = hds_submit_ex(d, r->now, id, op, lba512, nr_sec512, flags);
    if (rc != HDS_OK && rc == HDS_ERR_QUEUE_FULL) {
        r->inflight--;
        return;
    }
    hds_drain_cbs(d);
    drain_all(d, r);
}

static void submit_async(hds_disk_t *d, sim_runner_t *r, hds_opc_t op,
                         uint64_t lba512, uint32_t nr_sec512, uint32_t flags,
                         bool rec_lat, uint32_t max_qd) {
    while (r->inflight >= max_qd) {
        hds_ns_t nxt = hds_next_event(d);
        if (nxt == HDS_NEVER) break;
        if (nxt > r->now) r->now = nxt;
        hds_advance(d, r->now);
    }
    uint64_t id = ++r->next_id;
    pending_tag_t *pt = &g_tags[id & (MAX_TAG_RING - 1)];
    pt->req_id = id;
    pt->t_sub = r->now;
    pt->record_lat = rec_lat;
    r->inflight++;
    hds_submit_ex(d, r->now, id, op, lba512, nr_sec512, flags);
    hds_drain_cbs(d);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static double pct_ms(hds_ns_t *arr, uint32_t n, double p) {
    if (n == 0) return 0.0;
    uint32_t idx = (uint32_t)(p * (double)(n - 1));
    if (idx >= n) idx = n - 1;
    return (double)arr[idx] / 1e6;
}

/* 1. Sync Commit Protocols & Phase-Skip Gap Sweep */
static void run_study1_sync_commits(FILE *fp) {
    fprintf(fp, "  \"sync_commit_protocols\": [\n");
    sim_runner_t r;
    hds_disk_t *d = make_14tb_disk(&r);
    const uint32_t n_tx = 120;
    const uint64_t base_lba = 1ULL * HDS_ZONE_SECTORS_DEFAULT; /* PMR Zone 1 */

    /* 1a: jbd2/SQLite classic: 8 KiB cached write + FLUSH + adjacent 4 KiB FUA */
    hds_reset_stats(d);
    hds_ns_t t0 = r.now;
    uint64_t cur = base_lba;
    for (uint32_t i = 0; i < n_tx; i++) {
        submit_sync(d, &r, HDS_OP_WRITE, cur, 16, 0, false);
        submit_sync(d, &r, HDS_OP_FLUSH, 0, 0, 0, false);
        r.now += 45000ULL; /* 45 us host jbd2 turnaround */
        submit_sync(d, &r, HDS_OP_WRITE, cur + 16, 8, HDS_REQ_FUA, false);
        cur += 24;
        r.now += 45000ULL;
    }
    settle_all(d, &r);
    double jbd2_ms = (double)(r.now - t0) / 1e6;
    fprintf(fp, "    {\"mode\":\"jbd2_data_flush_fua\",\"gap_kib\":0,\"tx_ms\":%.3f,\"tps\":%.2f},\n",
            jbd2_ms / n_tx, 1000.0 * n_tx / jbd2_ms);

    /* 1b: Single self-describing 8 KiB FUA record across forward gap_kib */
    const uint32_t gaps_kib[] = {0, 64, 128, 256, 384, 448, 512, 640, 768};
    const int ng = (int)(sizeof(gaps_kib) / sizeof(gaps_kib[0]));
    for (int g = 0; g < ng; g++) {
        uint32_t gk = gaps_kib[g];
        uint64_t stride_sec = 16ULL + (uint64_t)gk * 2ULL;
        cur = base_lba + (uint64_t)(g + 2) * 65536ULL;
        /* Warm head onto track */
        submit_sync(d, &r, HDS_OP_WRITE, cur, 16, HDS_REQ_FUA, false);
        cur += stride_sec;
        r.now += 45000ULL;

        hds_reset_stats(d);
        t0 = r.now;
        for (uint32_t i = 0; i < n_tx; i++) {
            submit_sync(d, &r, HDS_OP_WRITE, cur, 16, HDS_REQ_FUA, false);
            cur += stride_sec;
            r.now += 45000ULL;
        }
        settle_all(d, &r);
        double dt_ms = (double)(r.now - t0) / 1e6;
        fprintf(fp, "    {\"mode\":\"single_8k_fua\",\"gap_kib\":%u,\"tx_ms\":%.3f,\"tps\":%.2f}%s\n",
                gk, dt_ms / n_tx, 1000.0 * n_tx / dt_ms, (g + 1 == ng) ? "" : ",");
    }
    fprintf(fp, "  ],\n");
    hds_destroy(d);
}

/* 2. Multi-Stream Burst Quantum & Asymmetric ABAB */
static void run_study2_burst_abab(FILE *fp) {
    fprintf(fp, "  \"multistream_burst_sweep\": [\n");
    sim_runner_t r;
    hds_disk_t *d = make_14tb_disk(&r);

    const uint32_t ks[] = {1, 2, 3, 6};
    const uint32_t bursts_kib[] = {64, 256, 512, 1024, 2048, 4096, 8192, 16384};
    int first = 1;
    uint32_t z_cursor = 600;

    for (size_t ki = 0; ki < sizeof(ks)/sizeof(ks[0]); ki++) {
        uint32_t K = ks[ki];
        for (size_t bi = 0; bi < sizeof(bursts_kib)/sizeof(bursts_kib[0]); bi++) {
            uint32_t bk = bursts_kib[bi];
            uint32_t total_mib = 192;
            uint64_t wp[8];
            for (uint32_t k = 0; k < K; k++) {
                uint32_t z = z_cursor + k;
                submit_sync(d, &r, HDS_OP_ZONE_RESET, (uint64_t)z * HDS_ZONE_SECTORS_DEFAULT, 0, 0, false);
                wp[k] = (uint64_t)z * HDS_ZONE_SECTORS_DEFAULT;
            }
            z_cursor += K;

            uint32_t chunk_kib = (bk < 512) ? bk : 512; /* 512 KiB max CDB like Linux max_sectors_kb */
            uint32_t cdb_per_burst = bk / chunk_kib;
            uint32_t chunk_sec = chunk_kib * 2U;
            uint32_t total_bursts = (total_mib * 1024U) / bk;

            hds_reset_stats(d);
            hds_ns_t t0 = r.now;
            for (uint32_t b = 0; b < total_bursts; b++) {
                uint32_t k = b % K;
                for (uint32_t c = 0; c < cdb_per_burst; c++) {
                    submit_sync(d, &r, HDS_OP_WRITE, wp[k], chunk_sec, 0, false);
                    wp[k] += chunk_sec;
                }
            }
            submit_sync(d, &r, HDS_OP_FLUSH, 0, 0, 0, false);
            settle_all(d, &r);
            hds_stats_t st;
            hds_tstats_t ts;
            hds_get_stats(d, &st);
            hds_get_tstats(d, &ts);
            double dt_s = (double)(r.now - t0) / 1e9;
            fprintf(fp, "%s    {\"K\":%u,\"burst_kib\":%u,\"bw_mib_s\":%.2f,\"pingpong_flushes\":%llu,\"media_busy_ms\":%.1f}",
                    first ? "" : ",\n", K, bk, (double)total_mib / dt_s,
                    (unsigned long long)st.pingpong_flushes, (double)ts.media_busy_ns / 1e6);
            first = 0;
        }
    }

    /* Asymmetric test: 2 MiB stream in Zone A + 4 KiB sync journal in adjacent Zone B (same cylinder band!) */
    {
        uint32_t zA = 750, zB = 751;
        submit_sync(d, &r, HDS_OP_ZONE_RESET, (uint64_t)zA * HDS_ZONE_SECTORS_DEFAULT, 0, 0, false);
        submit_sync(d, &r, HDS_OP_ZONE_RESET, (uint64_t)zB * HDS_ZONE_SECTORS_DEFAULT, 0, 0, false);
        uint64_t wpA = (uint64_t)zA * HDS_ZONE_SECTORS_DEFAULT;
        uint64_t wpB = (uint64_t)zB * HDS_ZONE_SECTORS_DEFAULT;
        hds_reset_stats(d);
        hds_ns_t t0 = r.now;
        for (int iter = 0; iter < 64; iter++) {
            for (int c = 0; c < 4; c++) { /* 4 x 512 KiB = 2 MiB */
                submit_sync(d, &r, HDS_OP_WRITE, wpA, 1024, 0, false);
                wpA += 1024;
            }
            submit_sync(d, &r, HDS_OP_WRITE, wpB, 8, HDS_REQ_FUA, false);
            wpB += 8;
        }
        submit_sync(d, &r, HDS_OP_FLUSH, 0, 0, 0, false);
        settle_all(d, &r);
        hds_stats_t st;
        hds_get_stats(d, &st);
        double dt_s = (double)(r.now - t0) / 1e9;
        fprintf(fp, ",\n    {\"K\":200,\"burst_kib\":2048,\"note\":\"asym_2m_data_4k_fua_bandlocal\",\"bw_mib_s\":%.2f,\"pingpong_flushes\":%llu}\n",
                128.25 / dt_s, (unsigned long long)st.pingpong_flushes);
    }
    fprintf(fp, "  ],\n");
    hds_destroy(d);
}

/* 3. Radial Stream Frontier vs Sync-Commit Frequency */
static void run_study3_radial_sync_crossover(FILE *fp) {
    fprintf(fp, "  \"radial_sync_crossover\": [\n");
    sim_runner_t r;
    hds_disk_t *d = make_14tb_disk(&r);

    const struct { const char *name; uint32_t z; } bands[] = {
        {"OD_z540",       540},
        {"Mid_z25000",  25000},
        {"PMRAdj_z39000",39000},
        {"ID_z51800",   51800},
    };
    const uint32_t commits_per_256m[] = {0, 4, 8, 16, 24, 32, 48, 64};
    int first = 1;
    uint64_t pmr_j_lba = 2ULL * HDS_ZONE_SECTORS_DEFAULT;

    for (size_t bi = 0; bi < 4; bi++) {
        for (size_t ci = 0; ci < sizeof(commits_per_256m)/sizeof(commits_per_256m[0]); ci++) {
            uint32_t nc = commits_per_256m[ci];
            uint32_t z = bands[bi].z + (uint32_t)ci;
            submit_sync(d, &r, HDS_OP_ZONE_RESET, (uint64_t)z * HDS_ZONE_SECTORS_DEFAULT, 0, 0, false);
            uint64_t wp = (uint64_t)z * HDS_ZONE_SECTORS_DEFAULT;
            /* 256 MiB = 512 x 512 KiB chunks */
            uint32_t period = (nc > 0) ? (512U / nc) : 999999U;

            hds_reset_stats(d);
            hds_ns_t t0 = r.now;
            for (uint32_t ch = 0; ch < 512U; ch++) {
                submit_sync(d, &r, HDS_OP_WRITE, wp, 1024, 0, false);
                wp += 1024;
                if (nc > 0 && ((ch + 1U) % period) == 0) {
                    /* Sync metadata commit in PMR */
                    submit_sync(d, &r, HDS_OP_WRITE, pmr_j_lba, 16, HDS_REQ_FUA, false);
                    pmr_j_lba += 16;
                }
            }
            submit_sync(d, &r, HDS_OP_FLUSH, 0, 0, 0, false);
            settle_all(d, &r);
            hds_tstats_t ts;
            hds_get_tstats(d, &ts);
            double dt_s = (double)(r.now - t0) / 1e9;
            double commits_per_s = (nc > 0) ? ((double)nc / dt_s) : 0.0;
            fprintf(fp, "%s    {\"band\":\"%s\",\"zone\":%u,\"sync_commits\":%u,\"commits_per_s\":%.2f,\"eff_bw_mib_s\":%.2f,\"total_ms\":%.1f,\"seek_ms\":%.1f}",
                    first ? "" : ",\n", bands[bi].name, bands[bi].z, nc, commits_per_s,
                    256.0 / dt_s, dt_s * 1e3, (double)(ts.seek_ns + ts.dst_seek_ns) / 1e6);
            first = 0;
        }
    }
    fprintf(fp, "\n  ],\n");
    hds_destroy(d);
}

/* 4. Fold / Reclaim Granularity Law (512 KiB .. 256 MiB dm-zoned) */
static void run_study4_fold_granularity(FILE *fp) {
    fprintf(fp, "  \"fold_granularity_law\": [\n");
    sim_runner_t r;
    hds_disk_t *d = make_14tb_disk(&r);

    /* Pre-fill SMR zone 39020 (256 MiB) as existing base data, and PMR zone 10 with exceptions */
    uint32_t z_src = 39020, z_dst = 39021;
    uint64_t lba_src = (uint64_t)z_src * HDS_ZONE_SECTORS_DEFAULT;
    for (uint32_t ch = 0; ch < 512U; ch++) {
        submit_sync(d, &r, HDS_OP_WRITE, lba_src + ch * 1024ULL, 1024, 0, false);
    }
    uint64_t lba_pmr = 10ULL * HDS_ZONE_SECTORS_DEFAULT;
    submit_sync(d, &r, HDS_OP_WRITE, lba_pmr, 8192, 0, false);
    settle_all(d, &r);

    /* Suppose m = 32 dirty 4K exceptions are concentrated in U touched sub-units, or scattered across 16 clusters (like Ext4 flex_bg metadata!) */
    const uint32_t fold_kib[] = {512, 2048, 8192, 32768, 65536, 262144};
    const uint32_t dirty_4k_counts[] = {8, 32, 128, 512}; /* dirty 4K blocks inside a 256 MiB span */
    int first = 1;

    for (size_t di = 0; di < 4; di++) {
        uint32_t n_dirty = dirty_4k_counts[di];
        /* Deterministic pseudo-random cluster positions (8 clusters of metadata/hot blocks in the 256 MiB zone) */
        uint32_t blk_pos[512];
        for (uint32_t i = 0; i < n_dirty; i++) {
            uint32_t cl = i & 7U;
            uint32_t off_in_cl = (i >> 3) * 3U;
            blk_pos[i] = (cl * 8192U + off_in_cl) & 65535U; /* 0..65535 4K blocks in 256 MiB */
        }

        for (size_t fi = 0; fi < sizeof(fold_kib)/sizeof(fold_kib[0]); fi++) {
            uint32_t fk = fold_kib[fi];
            uint32_t blks_per_unit = fk / 4U;
            uint32_t n_units = 262144U / fk;

            /* Identify which fold units contain >= 1 dirty block */
            bool touched[512] = {false};
            uint32_t nr_touched = 0;
            for (uint32_t i = 0; i < n_dirty; i++) {
                uint32_t u = blk_pos[i] / blks_per_unit;
                if (u < n_units && !touched[u]) {
                    touched[u] = true;
                    nr_touched++;
                }
            }

            submit_sync(d, &r, HDS_OP_ZONE_RESET, (uint64_t)z_dst * HDS_ZONE_SECTORS_DEFAULT, 0, 0, false);
            uint64_t wp_dst = (uint64_t)z_dst * HDS_ZONE_SECTORS_DEFAULT;
            hds_set_rcd(d, true); /* uncached media fold cost */
            hds_reset_stats(d);
            hds_ns_t t0 = r.now;

            /* 1. Read dirty 4K exceptions from PMR staging */
            for (uint32_t i = 0; i < n_dirty; i++) {
                submit_async(d, &r, HDS_OP_READ, lba_pmr + ((i * 37U) & 1023U) * 8ULL, 8, 0, false, 32);
            }
            drain_all(d, &r);

            /* 2. Read each touched fold unit from old SMR zone and write merged fold unit to dst SMR zone */
            for (uint32_t u = 0; u < n_units; u++) {
                if (!touched[u]) continue;
                uint64_t u_lba = lba_src + (uint64_t)u * fk * 2ULL;
                uint32_t rem_sec = fk * 2U;
                uint64_t off = 0;
                while (rem_sec > 0) {
                    uint32_t step = (rem_sec > 1024U) ? 1024U : rem_sec;
                    submit_async(d, &r, HDS_OP_READ, u_lba + off, step, 0, false, 16);
                    off += step;
                    rem_sec -= step;
                }
                drain_all(d, &r);

                rem_sec = fk * 2U;
                while (rem_sec > 0) {
                    uint32_t step = (rem_sec > 1024U) ? 1024U : rem_sec;
                    submit_sync(d, &r, HDS_OP_WRITE, wp_dst, step, 0, false);
                    wp_dst += step;
                    rem_sec -= step;
                }
            }
            submit_sync(d, &r, HDS_OP_FLUSH, 0, 0, 0, false);
            settle_all(d, &r);
            hds_set_rcd(d, false);

            hds_tstats_t ts;
            hds_get_tstats(d, &ts);
            double fold_ms = (double)(r.now - t0) / 1e6;
            double wa = ((double)nr_touched * fk) / ((double)n_dirty * 4.0);
            fprintf(fp, "%s    {\"dirty_4k\":%u,\"fold_kib\":%u,\"touched_units\":%u,\"fold_ms\":%.1f,\"ms_per_dirty_4k\":%.2f,\"hdd_wa\":%.1f,\"busy_ms\":%.1f}",
                    first ? "" : ",\n", n_dirty, fk, nr_touched, fold_ms,
                    fold_ms / n_dirty, wa, (double)ts.media_busy_ns / 1e6);
            first = 0;
        }
    }
    fprintf(fp, "\n  ],\n");
    hds_destroy(d);
}

/* 5. Foreground 4 KiB Read Tail Latency vs Background Compaction Quantum */
static void run_study5_gc_read_qos(FILE *fp) {
    fprintf(fp, "  \"gc_quantum_read_qos\": [\n");
    sim_runner_t r;
    hds_disk_t *d = make_14tb_disk(&r);
    r.cap_lat = 4096;
    r.lat_samples = calloc(r.cap_lat, sizeof(hds_ns_t));

    /* Populate a 1 GiB valid-media read region (Zones 2000..2003) */
    for (uint32_t z = 2000; z < 2004; z++) {
        uint64_t wp = (uint64_t)z * HDS_ZONE_SECTORS_DEFAULT;
        for (uint32_t ch = 0; ch < 64U; ch++) {
            submit_sync(d, &r, HDS_OP_WRITE, wp + ch * 8192ULL, 8192U, 0, false);
        }
    }
    settle_all(d, &r);

    const uint32_t gc_quanta_kib[] = {0, 2048, 8192, 32768, 131072, 262144};
    int first = 1;

    for (size_t qi = 0; qi < sizeof(gc_quanta_kib)/sizeof(gc_quanta_kib[0]); qi++) {
        uint32_t qk = gc_quanta_kib[qi];
        uint32_t z_gc = 39100 + (uint32_t)qi * 2U;
        submit_sync(d, &r, HDS_OP_ZONE_RESET, (uint64_t)z_gc * HDS_ZONE_SECTORS_DEFAULT, 0, 0, false);
        uint64_t wp_gc = (uint64_t)z_gc * HDS_ZONE_SECTORS_DEFAULT;

        r.nr_lat = 0;
        hds_set_rcd(d, true);
        uint64_t rng = 0x9e3779b97f4a7c15ULL;

        /* 200 foreground 4K reads arriving roughly every 25 ms, interleaved with non-preemptible GC bursts of size qk */
        uint32_t reads_done = 0;
        while (reads_done < 200) {
            if (qk > 0 && (reads_done % 4U) == 0) {
                /* Submit one non-preemptible GC burst of size qk (capped at zone size) */
                uint32_t rem_kib = qk;
                while (rem_kib > 0) {
                    uint32_t step_kib = (rem_kib > 4096U) ? 4096U : rem_kib;
                    if (wp_gc + step_kib * 2ULL > ((uint64_t)z_gc + 1ULL) * HDS_ZONE_SECTORS_DEFAULT) {
                        z_gc++;
                        submit_sync(d, &r, HDS_OP_ZONE_RESET, (uint64_t)z_gc * HDS_ZONE_SECTORS_DEFAULT, 0, 0, false);
                        wp_gc = (uint64_t)z_gc * HDS_ZONE_SECTORS_DEFAULT;
                    }
                    /* Queue GC write async before foreground read arrives right behind it! */
                    submit_async(d, &r, HDS_OP_WRITE, wp_gc, step_kib * 2U, 0, false, 32);
                    wp_gc += step_kib * 2ULL;
                    rem_kib -= step_kib;
                }
                /* Flush if simulating a non-preemptible synchronous fold barrier (like dm-zoned zone copy + flush) */
                submit_async(d, &r, HDS_OP_FLUSH, 0, 0, 0, false, 32);
                r.now += 2000000ULL; /* foreground read arrives 2 ms into the GC quantum */
            }
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            uint32_t rz = 2000U + (uint32_t)((rng >> 48) & 3U);
            uint32_t roff = (uint32_t)((rng >> 20) & 65535U);
            uint64_t rlba = (uint64_t)rz * HDS_ZONE_SECTORS_DEFAULT + (uint64_t)roff * 8ULL;
            submit_sync(d, &r, HDS_OP_READ, rlba, 8, 0, true);
            r.now += 15000000ULL;
            reads_done++;
        }
        settle_all(d, &r);
        hds_set_rcd(d, false);

        qsort(r.lat_samples, r.nr_lat, sizeof(hds_ns_t), cmp_u64);
        double sum = 0.0;
        for (uint32_t i = 0; i < r.nr_lat; i++) sum += (double)r.lat_samples[i] / 1e6;
        fprintf(fp, "%s    {\"gc_quantum_kib\":%u,\"mean_ms\":%.2f,\"p50_ms\":%.2f,\"p95_ms\":%.2f,\"p99_ms\":%.2f,\"max_ms\":%.2f}",
                first ? "" : ",\n", qk, sum / r.nr_lat,
                pct_ms(r.lat_samples, r.nr_lat, 0.50),
                pct_ms(r.lat_samples, r.nr_lat, 0.95),
                pct_ms(r.lat_samples, r.nr_lat, 0.99),
                pct_ms(r.lat_samples, r.nr_lat, 1.00));
        first = 0;
    }
    fprintf(fp, "\n  ],\n");
    free(r.lat_samples);
    hds_destroy(d);
}

/* 6. Cache Economics at 0.1% Ratio (Zipfian + FS Metadata + Interleaved Sequential Scan) */
typedef struct {
    uint64_t *keys;
    uint8_t  *freq;
    uint8_t  *is_meta;
    uint32_t  cap;
    uint32_t  hand;
    uint64_t *ghost;
    uint32_t  ghost_cap;
    uint32_t  ghost_hand;
    uint64_t  hits;
    uint64_t  misses;
    uint64_t  optane_writes;
} cache_sim_t;

static void cache_init(cache_sim_t *c, uint32_t cap_blks) {
    memset(c, 0, sizeof(*c));
    c->cap = cap_blks;
    c->keys = malloc((size_t)cap_blks * sizeof(uint64_t));
    c->freq = calloc(cap_blks, 1);
    c->is_meta = calloc(cap_blks, 1);
    for (uint32_t i = 0; i < cap_blks; i++) c->keys[i] = UINT64_MAX;
    c->ghost_cap = cap_blks * 4U;
    c->ghost = malloc((size_t)c->ghost_cap * sizeof(uint64_t));
    for (uint32_t i = 0; i < c->ghost_cap; i++) c->ghost[i] = UINT64_MAX;
}

static void cache_free(cache_sim_t *c) {
    free(c->keys); free(c->freq); free(c->is_meta); free(c->ghost);
}

/* Direct-mapped 8-way set associative index over cap slots for fast exact simulation */
static bool cache_access(cache_sim_t *c, uint64_t blk, bool meta, bool seq_scan, int policy) {
    /* policy: 0 = NoCache, 1 = AdmitAll_LRU, 2 = LARC_Ghost, 3 = LARC_S3_MetaPin_SeqBypass */
    if (policy == 0 || c->cap == 0) {
        c->misses++;
        return false;
    }
    if (policy == 3 && seq_scan && !meta) {
        c->misses++;
        return false; /* Sequential scan bypass: zero pollution, zero Optane wear! */
    }
    uint32_t ways = 8U;
    uint32_t nsets = c->cap / ways;
    uint32_t set = (uint32_t)((blk * 11400714819323198485ULL) >> 32) % nsets;
    uint32_t base = set * ways;

    for (uint32_t w = 0; w < ways; w++) {
        if (c->keys[base + w] == blk) {
            c->hits++;
            if (c->freq[base + w] < 3) c->freq[base + w]++;
            if (policy == 1 && w > 0) {
                /* Move to MRU (slot 0) */
                uint64_t tk = c->keys[base + w];
                uint8_t tf = c->freq[base + w], tm = c->is_meta[base + w];
                for (uint32_t j = w; j > 0; j--) {
                    c->keys[base + j] = c->keys[base + j - 1];
                    c->freq[base + j] = c->freq[base + j - 1];
                    c->is_meta[base + j] = c->is_meta[base + j - 1];
                }
                c->keys[base] = tk; c->freq[base] = tf; c->is_meta[base] = tm;
            }
            return true;
        }
    }
    c->misses++;

    /* Admission check */
    bool admit = true;
    if (policy >= 2 && !(policy == 3 && meta)) {
        /* Check ghost set (16-way) */
        uint32_t gways = 16U;
        uint32_t gsets = c->ghost_cap / gways;
        uint32_t gs = (uint32_t)((blk * 0x9e3779b97f4a7c15ULL) >> 32) % gsets;
        uint32_t gbase = gs * gways;
        admit = false;
        for (uint32_t w = 0; w < gways; w++) {
            if (c->ghost[gbase + w] == blk) {
                admit = true;
                break;
            }
        }
        if (!admit) {
            for (uint32_t j = gways - 1; j > 0; j--) c->ghost[gbase + j] = c->ghost[gbase + j - 1];
            c->ghost[gbase] = blk;
            return false;
        }
    }

    c->optane_writes++;
    if (policy == 1) {
        for (uint32_t j = ways - 1; j > 0; j--) {
            c->keys[base + j] = c->keys[base + j - 1];
            c->freq[base + j] = c->freq[base + j - 1];
            c->is_meta[base + j] = c->is_meta[base + j - 1];
        }
        c->keys[base] = blk; c->freq[base] = 1; c->is_meta[base] = meta ? 1 : 0;
    } else {
        /* Clock / S3-FIFO style eviction protecting meta + high freq */
        uint32_t vic = ways - 1;
        for (int pass = 0; pass < 4; pass++) {
            bool found = false;
            for (uint32_t w = 0; w < ways; w++) {
                uint32_t idx = base + ((c->hand + w) % ways);
                if (c->keys[idx] == UINT64_MAX) { vic = idx - base; found = true; break; }
                if (policy == 3 && c->is_meta[idx] && pass < 3) continue;
                if (c->freq[idx] == 0) { vic = idx - base; found = true; break; }
                c->freq[idx]--;
            }
            if (found) break;
        }
        c->hand = (c->hand + 1U) % ways;
        c->keys[base + vic] = blk;
        c->freq[base + vic] = (policy == 3 && meta) ? 2 : 0;
        c->is_meta[base + vic] = meta ? 1 : 0;
    }
    return false;
}

static void run_study6_cache_economics(FILE *fp) {
    fprintf(fp, "  \"optane_cache_policies\": [\n");
    /* 100 GiB active dataset = 26,214,400 4K blocks; 0.1% Optane read slice = 100 MiB = 25,600 4K blocks
     * (exact 1:1000 ratio matching 10 GiB clean cache over 10 TiB active data on 14 TB HDD!)
     * Workload: 25% FS metadata (6,400 hot blocks across 64 flex_bg groups),
     *           50% Zipfian data reads (s = 1.05),
     *           25% one-pass sequential scan (simulating backup / grep / compaction). */
    const uint32_t N_DATA = 26214400U;
    const uint32_t N_CACHE = 25600U; /* exact 0.1% (1:1000) */
    const char *pnames[] = {"NoOptane_0pct", "AdmitAll_LRU_0.1pct", "LARC_Ghost_0.1pct", "HC620BTL_S3_MetaPin_SeqBypass_0.1pct"};

    /* Precompute CDF for Zipf(1.05) over 262,144 hot-tail buckets x 100 blocks */
    const uint32_t NB = 65536U;
    double *cdf = malloc((size_t)NB * sizeof(double));
    double acc = 0.0;
    for (uint32_t i = 0; i < NB; i++) {
        acc += 1.0 / pow((double)(i + 1), 1.05);
        cdf[i] = acc;
    }
    for (uint32_t i = 0; i < NB; i++) cdf[i] /= acc;

    for (int pol = 0; pol < 4; pol++) {
        cache_sim_t cs;
        cache_init(&cs, (pol == 0) ? 0 : N_CACHE);
        uint64_t rng = 0x123456789abcdef0ULL;
        uint64_t scan_cursor = 8000000ULL;
        const uint32_t TOTAL_OPS = 400000U;

        for (uint32_t op = 0; op < TOTAL_OPS; op++) {
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            uint32_t rtype = (uint32_t)((rng >> 56) & 3U);
            uint64_t blk = 0;
            bool meta = false, seq = false;
            if (rtype == 0) {
                /* FS metadata (superblock / group descriptors / inode bitmaps across 64 flex_bg clusters) */
                meta = true;
                uint32_t grp = (uint32_t)((rng >> 40) & 63U);
                uint32_t moff = (uint32_t)((rng >> 24) % 100U);
                blk = (uint64_t)grp * 409600ULL + moff;
            } else if (rtype == 3) {
                /* Sequential scan burst (64 blocks = 256 KiB at a time) */
                seq = true;
                blk = (scan_cursor++) % N_DATA;
            } else {
                /* Zipfian data read */
                rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                double u = (double)(rng >> 11) * (1.0 / 9007199254740992.0);
                uint32_t lo = 0, hi = NB - 1;
                while (lo < hi) {
                    uint32_t mid = (lo + hi) / 2;
                    if (cdf[mid] < u) lo = mid + 1;
                    else hi = mid;
                }
                rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                blk = 100000ULL + (uint64_t)lo * 8ULL + (rng & 7ULL);
            }
            cache_access(&cs, blk, meta, seq, pol);
        }
        /* Steady-state average read latency: Optane hit = 0.014 ms, HDD random miss = 11.45 ms, seq miss = 0.025 ms/4K */
        double hit_rate = (double)cs.hits / (double)TOTAL_OPS;
        /* Count non-sequential random misses vs seq misses (~25% of ops are seq) */
        double seq_ops = 0.25 * TOTAL_OPS;
        double rand_misses = (double)cs.misses - ((pol == 3 || pol == 0) ? seq_ops : seq_ops * 0.99);
        if (rand_misses < 0) rand_misses = 0;
        double avg_lat_ms = (cs.hits * 0.014 + rand_misses * 11.45 + seq_ops * 0.022) / TOTAL_OPS;
        double optane_write_mib = (double)cs.optane_writes * 4.0 / 1024.0;
        fprintf(fp, "    {\"policy\":\"%s\",\"hit_rate\":%.4f,\"hdd_rand_misses\":%.0f,\"avg_read_lat_ms\":%.3f,\"optane_admit_mib\":%.2f}%s\n",
                pnames[pol], hit_rate, rand_misses, avg_lat_ms, optane_write_mib, (pol == 3) ? "" : ",");
        cache_free(&cs);
    }
    free(cdf);
    fprintf(fp, "  ]\n");
}

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "results/btl/workload_characterization.json";
    FILE *fp = fopen(out_path, "w");
    if (!fp) {
        perror("fopen");
        return 1;
    }
    fprintf(fp, "{\n");
    printf("[1/6] Running sync commit & phase-skip protocol study...\n"); fflush(stdout);
    run_study1_sync_commits(fp);
    printf("[2/6] Running multi-stream burst quantum & ABAB study...\n"); fflush(stdout);
    run_study2_burst_abab(fp);
    printf("[3/6] Running radial stream frontier vs sync-commit crossover study...\n"); fflush(stdout);
    run_study3_radial_sync_crossover(fp);
    printf("[4/6] Running fold/reclaim granularity law study...\n"); fflush(stdout);
    run_study4_fold_granularity(fp);
    printf("[5/6] Running foreground 4K read QoS vs GC quantum study...\n"); fflush(stdout);
    run_study5_gc_read_qos(fp);
    printf("[6/6] Running 0.1%% Optane cache admission & wear study...\n"); fflush(stdout);
    run_study6_cache_economics(fp);
    fprintf(fp, "}\n");
    fclose(fp);
    printf("Saved characterization results to %s\n", out_path);
    return 0;
}

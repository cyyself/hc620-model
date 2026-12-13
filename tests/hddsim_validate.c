#include "../libhddsim/hddsim.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool     done[256];
    hds_ns_t done_ns[256];
    hds_status_t st[256];
    uint64_t total_completed;
} sim_harness_t;

static void on_sim_done(void *ctx, uint64_t req_id, hds_status_t status, hds_ns_t done_ns, uint64_t out_lba) {
    (void)out_lba;
    sim_harness_t *h = (sim_harness_t *)ctx;
    uint32_t slot = (uint32_t)(req_id & 0xFFU);
    h->done[slot] = true;
    h->done_ns[slot] = done_ns;
    h->st[slot] = status;
    h->total_completed++;
}

static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return (*s = x);
}

static hds_ns_t run_sync_op(hds_disk_t *d, sim_harness_t *h, hds_ns_t *now,
                            hds_opc_t op, uint64_t lba, uint32_t nr_sec, uint32_t flags, hds_status_t *out_st) {
    h->done[0] = false;
    hds_ns_t t0 = *now;
    hds_submit(d, *now, 0, op, lba, nr_sec, flags);
    while (!h->done[0]) {
        hds_ns_t nxt = hds_next_event(d);
        if (nxt == HDS_NEVER) break;
        *now = nxt;
        hds_advance(d, *now);
    }
    if (out_st) *out_st = h->st[0];
    return h->done_ns[0] - t0;
}

static int cmp_dbl(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

int main(int argc, char **argv) {
    bool use_head_profile = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--head-profile") == 0) {
            use_head_profile = true;
        }
    }
    sim_harness_t h = {0};
    hds_params_t p;
    /* Create 64 GiB compact disk (256 zones: 16 PMR + 240 SMR across 5 radial bands!) */
    hds_default_params(&p, 256U, 16U);
    p.head_profile = use_head_profile;
    hds_disk_t *d = hds_create(&p, on_sim_done, &h);
    hds_ns_t now = 1000000ULL;
    uint64_t rng = 0xCAFE12349876BEEFULL;

    FILE *jout = fopen("results/calibration/hddsim_offline_validation.json", "w");
    if (!jout) { perror("results/calibration/hddsim_offline_validation.json"); return 1; }
    fprintf(jout, "{\n");

    printf("=== 1. ZBR Radial Bandwidth Check (64 GiB Compact Bands: PMR, OD, Q1, Mid, Q3/74%%, ID) ===\n");
    fprintf(jout, "  \"zbr_bands\": [\n");
    const uint32_t test_zones[] = {0, 8, 15, 16, 64, 112, 160, 208, 255};
    const char *band_names[] = {"PMR_0", "PMR_mid", "PMR_end", "SMR_OD", "SMR_Q1", "SMR_Mid", "SMR_74pct", "SMR_ID_start", "SMR_ID_end"};
    for (int zi = 0; zi < 9; zi++) {
        uint32_t z = test_zones[zi];
        if (z >= 16U) run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET, (uint64_t)z * p.zone_sectors, 0, 0, NULL);
        run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);
        now += 100000000ULL;

        hds_ns_t tw0 = now;
        for (int c = 0; c < 256; c++) {
            run_sync_op(d, &h, &now, HDS_OP_WRITE, (uint64_t)z * p.zone_sectors + (uint64_t)c * 2048ULL, 2048U, 0, NULL);
            now += 15000ULL; /* Host syscall turnaround */
        }
        run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);
        double w_mib_s = 256.0 / ((now - tw0) / 1e9);

        run_sync_op(d, &h, &now, HDS_OP_READ, (uint64_t)z * p.zone_sectors, 8U, 0, NULL);
        hds_ns_t tr0 = now;
        for (int c = 0; c < 256; c++) {
            run_sync_op(d, &h, &now, HDS_OP_READ, (uint64_t)z * p.zone_sectors + (uint64_t)c * 2048ULL, 2048U, 0, NULL);
            now += 15000ULL;
        }
        double r_mib_s = 256.0 / ((now - tr0) / 1e9);
        printf("  Zone %3u (%-12s): Read=%6.2f MiB/s | Write=%6.2f MiB/s\n", z, band_names[zi], r_mib_s, w_mib_s);
        fprintf(jout, "    {\"zone\":%u,\"band\":\"%s\",\"read_mib_s\":%.2f,\"write_mib_s\":%.2f}%s\n",
                z, band_names[zi], r_mib_s, w_mib_s, (zi < 8) ? "," : "");
    }
    fprintf(jout, "  ],\n");

    printf("\n=== 2. Uncached Seek & Cross-Band PMR Triangulation Check ===\n");
    /* Ensure target zones 0, 15, 16(OD), 112(Mid), 160(74%), 255(ID) are written */
    const uint32_t pairs[][2] = {{16, 16}, {16, 64}, {16, 112}, {16, 160}, {16, 255}, {0, 16}, {0, 160}, {0, 255}};
    const char *pnames[] = {"OD<->OD", "OD<->Q1", "OD<->Mid", "OD<->74%", "OD<->ID", "PMR<->OD", "PMR<->74%", "PMR<->ID"};
    fprintf(jout, "  \"seek_pairs\": [\n");
    hds_set_rcd(d, true); /* Pure uncached mechanical check */
    for (int pi = 0; pi < 8; pi++) {
        uint32_t za = pairs[pi][0], zb = pairs[pi][1];
        double sum_ms = 0;
        for (int i = 0; i < 200; i++) {
            uint32_t z = (i & 1) ? zb : za;
            uint64_t lba = (uint64_t)z * p.zone_sectors + (xorshift64(&rng) % 65536ULL) * 8ULL;
            now += (xorshift64(&rng) % 2000ULL) * 1000ULL;
            hds_ns_t dt = run_sync_op(d, &h, &now, HDS_OP_READ, lba, 8U, 0, NULL);
            sum_ms += dt / 1e6;
        }
        printf("  %-10s (z=%3u <-> z=%3u): mean=%6.2f ms\n", pnames[pi], za, zb, sum_ms / 200.0);
        fprintf(jout, "    {\"pair\":\"%s\",\"mean_ms\":%.3f}%s\n", pnames[pi], sum_ms / 200.0, (pi < 7) ? "," : "");
    }
    hds_set_rcd(d, false);
    fprintf(jout, "  ],\n");

    printf("\n=== 3. ZBD Edge Cases: Unwritten Read, 512B Alignment, max_open_zones=128, E4 Patterns ===\n");
    run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET, 20ULL * p.zone_sectors, 0, 0, NULL);
    hds_ns_t unwr_ns = run_sync_op(d, &h, &now, HDS_OP_READ, 20ULL * p.zone_sectors + 4096ULL, 8U, 0, NULL);
    hds_status_t st512 = HDS_OK;
    run_sync_op(d, &h, &now, HDS_OP_WRITE, 20ULL * p.zone_sectors, 1U, 0, &st512);

    run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET_ALL, 0, 0, 0, NULL);
    int opened = 0;
    hds_status_t st129 = HDS_OK;
    for (int i = 0; i < 129; i++) {
        hds_status_t st_o = HDS_OK;
        run_sync_op(d, &h, &now, HDS_OP_ZONE_OPEN, (uint64_t)(16 + i) * p.zone_sectors, 0, 0, &st_o);
        if (st_o == HDS_OK) opened++; else { st129 = st_o; break; }
    }
    run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET_ALL, 0, 0, 0, NULL);
    printf("  Unwritten SMR Read=%.2f ms | 512B SWR Write status=%d | Explicit Open ok=%d before err=%d\n",
           unwr_ns / 1e6, st512, opened, st129);

    /* E4 Patterns: ABAB vs AABAAB vs ABAC (192 MiB in 256 KiB chunks) */
    const char *pats[] = {"ABAB", "AABAAB", "ABAC"};
    for (int pi = 0; pi < 3; pi++) {
        const char *pat = pats[pi];
        int plen = (int)strlen(pat);
        for (int j = 0; j < 4; j++) run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET, (uint64_t)(24 + j) * p.zone_sectors, 0, 0, NULL);
        run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);
        now += 200000000ULL;
        uint64_t wps[4];
        for (int j = 0; j < 4; j++) wps[j] = (uint64_t)(24 + j) * p.zone_sectors;
        hds_ns_t t0 = now;
        for (int c = 0; c < 768; c++) {
            int z = pat[c % plen] - 'A';
            run_sync_op(d, &h, &now, HDS_OP_WRITE, wps[z], 512U, 0, NULL);
            wps[z] += 512U;
            now += 15000ULL;
        }
        hds_ns_t tl = now;
        run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);
        printf("  [E4 Pattern %-6s] BW=%6.2f MiB/s (loop=%.1f ms, flush=%.1f ms)\n",
               pat, 192.0 / ((now - t0) / 1e9), (tl - t0) / 1e6, (now - tl) / 1e6);
    }

    printf("\n=== 4. NCQ Read-Combine & PMR Heavy Matrix Validation (QD=1..64, Ratios 100/0..0/100) ===\n");
    const uint32_t smr_z0 = 16U;  /* first SMR zone of the compact disk */
    /* Pre-populate the 32 SMR test zones half-full (128 MiB each) */
    run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET_ALL, 0, 0, 0, NULL);
    for (uint32_t z = smr_z0; z < smr_z0 + 32U; z++) {
        for (int c = 0; c < 128; c++) {
            run_sync_op(d, &h, &now, HDS_OP_WRITE, (uint64_t)z * p.zone_sectors + (uint64_t)c * 2048ULL, 2048U, 0, NULL);
        }
    }
    run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);
    now += 500000000ULL;

    const int ratios[] = {100, 70, 50, 30, 0};
    const uint32_t bss_kb[] = {4, 16, 64, 256, 1024};
    const int qds[] = {1, 4, 16, 32, 64};

    fprintf(jout, "  \"pmr_matrix\": [\n");
    int first_m = 1;
    for (int ri = 0; ri < 5; ri++) {
        int ratio = ratios[ri];
        for (int bi = 0; bi < 5; bi++) {
            uint32_t bs_kb = bss_kb[bi];
            uint32_t bs_sec = bs_kb * 2U;
            for (int qi = 0; qi < 5; qi++) {
                int qd = qds[qi];
                now += 200000000ULL;
                hds_ns_t t_start = now;
                /* Same procedure as experiments/hardware/hc620_heavy_matrix.py: 1.5 s ramp,
                 * 4 s measured, cells back to back with no flush, so each cell starts with
                 * whatever the previous one left in the write cache. */
                hds_ns_t ramp_end = t_start + 1500000000ULL;
                hds_ns_t run_end = ramp_end + 4000000000ULL;

                uint64_t sub_ns[64] = {0};
                bool is_rd[64] = {0};
                bool infl[64] = {0};
                for (int s = 0; s < qd; s++) {
                    h.done[s] = false;
                    infl[s] = true;
                    bool rd = ((int)(xorshift64(&rng) % 100ULL) < ratio);
                    uint64_t max_blks = (16ULL * p.zone_sectors) / bs_sec;
                    uint64_t lba = (xorshift64(&rng) % max_blks) * bs_sec;
                    sub_ns[s] = now;
                    is_rd[s] = rd;
                    hds_submit(d, now, (uint64_t)s, rd ? HDS_OP_READ : HDS_OP_WRITE, lba, bs_sec, 0);
                }

                uint64_t r_ios = 0, w_ios = 0;
                double *r_lats = malloc(sizeof(double) * 200000);
                double *w_lats = malloc(sizeof(double) * 200000);

                while (now < run_end) {
                    hds_ns_t nxt = hds_next_event(d);
                    if (nxt == HDS_NEVER) break;
                    now = nxt;
                    hds_advance(d, now);
                    for (int s = 0; s < qd; s++) {
                        if (h.done[s]) {
                            if (now >= ramp_end) {
                                double lus = (h.done_ns[s] - sub_ns[s]) / 1000.0;
                                if (is_rd[s] && r_ios < 200000) r_lats[r_ios++] = lus;
                                else if (!is_rd[s] && w_ios < 200000) w_lats[w_ios++] = lus;
                            }
                            h.done[s] = false;
                            infl[s] = false;
                            if (now < run_end) {
                                infl[s] = true;
                                bool rd = ((int)(xorshift64(&rng) % 100ULL) < ratio);
                                uint64_t max_blks = (16ULL * p.zone_sectors) / bs_sec;
                                uint64_t lba = (xorshift64(&rng) % max_blks) * bs_sec;
                                sub_ns[s] = now + 8000ULL;
                                is_rd[s] = rd;
                                hds_submit(d, now + 8000ULL, (uint64_t)s, rd ? HDS_OP_READ : HDS_OP_WRITE, lba, bs_sec, 0);
                            }
                        }
                    }
                }
                /* Drain only the commands still in flight; the write cache stays dirty,
                 * as it does between fio runs on the hardware. */
                for (;;) {
                    bool any = false;
                    for (int s = 0; s < qd; s++) if (infl[s] && !h.done[s]) any = true;
                    if (!any) break;
                    hds_ns_t nxt = hds_next_event(d);
                    if (nxt == HDS_NEVER) break;
                    now = nxt;
                    hds_advance(d, now);
                }

                double dur_s = 4.0;
                double tot_iops = (r_ios + w_ios) / dur_s;
                double tot_mib_s = ((r_ios + w_ios) * (double)bs_kb / 1024.0) / dur_s;
                double rp50 = 0, wp50 = 0;
                if (r_ios > 0) { qsort(r_lats, r_ios, sizeof(double), cmp_dbl); rp50 = r_lats[r_ios / 2] / 1000.0; }
                if (w_ios > 0) { qsort(w_lats, w_ios, sizeof(double), cmp_dbl); wp50 = w_lats[w_ios / 2] / 1000.0; }
                free(r_lats); free(w_lats);

                if (bs_kb == 4 || bs_kb == 64 || bs_kb == 256) {
                    if (qd == 1 || qd == 32 || qd == 64) {
                        printf("  [Sim PMR] R/W=%3d/%3d BS=%4uK QD=%2d -> BW=%6.2f MiB/s, IOPS=%6.1f, R_p50=%5.2fms, W_p50=%5.2fms\n",
                               ratio, 100 - ratio, bs_kb, qd, tot_mib_s, tot_iops, rp50, wp50);
                    }
                }
                fprintf(jout, "    %s{\"read_ratio\":%d,\"bs\":\"%uk\",\"qd\":%d,\"total_bw_mib_s\":%.3f,"
                              "\"total_iops\":%.2f,\"r_p50_ms\":%.3f,\"w_p50_ms\":%.3f}\n",
                        first_m ? "" : ",", ratio, bs_kb, qd, tot_mib_s, tot_iops, rp50, wp50);
                first_m = 0;
            }
        }
    }
    fprintf(jout, "  ],\n");

    printf("\n=== 5. SMR ZBD Heavy Matrix Validation (32 OD Zones, max_open_zones=8, Half-Full Preconditioned) ===\n");
    fprintf(jout, "  \"smr_matrix\": [\n");
    int first_smr = 1;
    /* Pre-fill the 32 SMR test zones to 50% (128 MiB = 262144 sec) once, then top up/reset as needed */
    uint64_t z_wps[32];
    /* experiments/hardware/hc620_heavy_matrix.py re-preconditions only once the writes
     * since the last preconditioning exceed 38% of the 8 GiB window; in between, zones
     * fill up and are reset and reused, so many open zones hold little data. */
    const uint64_t precond_budget_sec = (uint64_t)(0.38 * 32.0 * 524288.0);
    uint64_t cum_written_sec = 0;
    for (uint32_t zi = 0; zi < 32; zi++) {
        uint32_t z = smr_z0 + zi;
        run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET, (uint64_t)z * p.zone_sectors, 0, 0, NULL);
        for (int c = 0; c < 64; c++) {
            run_sync_op(d, &h, &now, HDS_OP_WRITE,
                        (uint64_t)z * p.zone_sectors + (uint64_t)c * 4096ULL, 4096U, 0, NULL);
        }
        z_wps[zi] = (uint64_t)z * p.zone_sectors + 262144ULL;
    }
    run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);

    for (int ri = 0; ri < 5; ri++) {
        int ratio = ratios[ri];
        for (int bi = 0; bi < 5; bi++) {
            uint32_t bs_kb = bss_kb[bi];
            uint32_t bs_sec = bs_kb * 2U;
            for (int qi = 0; qi < 5; qi++) {
                int qd = qds[qi];
                bool preconditioned = false;
                bool need_precond = (cum_written_sec > precond_budget_sec && ratio < 100);
                if (need_precond) cum_written_sec = 0;
                for (uint32_t zi = 0; zi < 32 && need_precond; zi++) {
                    uint32_t z = smr_z0 + zi;
                    uint64_t z_base = (uint64_t)z * p.zone_sectors;
                    {
                        run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET, z_base, 0, 0, NULL);
                        for (int c = 0; c < 64; c++) {
                            run_sync_op(d, &h, &now, HDS_OP_WRITE, z_base + (uint64_t)c * 4096ULL, 4096U, 0, NULL);
                        }
                        z_wps[zi] = z_base + 262144ULL;
                        preconditioned = true;
                    }
                }
                if (preconditioned) run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);
                now += 200000000ULL;
                hds_advance(d, now);

                /* Emulate fio zonemode=zbd, max_open_zones=8, libaio, on a kernel with zone
                 * write plugging (the hardware host runs 7.3): fio may have several writes
                 * to one zone in flight; the host keeps one write per zone on the drive and
                 * merges the writes queued behind it (up to max_sectors_kb = 4 MiB) into the
                 * next command. Device commands use request ids 128 + zone index. */
                const uint32_t max_merge_sec = 8192U;
                uint32_t open_pool[8] = {0, 1, 2, 3, 4, 5, 6, 7};
                uint32_t next_repl_z = 8;
                bool plug_busy[32] = {0};
                int plug_cmd_slots[32][64];
                int plug_cmd_n[32] = {0};
                int plug_pend_slots[32][64];
                int plug_pend_n[32] = {0};
                uint32_t plug_pend_sec[32][64];
                uint64_t plug_pend_lba[32][64];
                int slot_state[64];            /* 0 idle, 1 read, 2 write, 3 waiting for a zone */
                uint64_t dev_cmds = 0, dev_sec = 0;
                for (int s = 0; s < 64; s++) slot_state[s] = 0;

                hds_ns_t t_start = now;
                hds_ns_t ramp_end = t_start + 1500000000ULL;
                hds_ns_t run_end = ramp_end + 4000000000ULL;

                uint64_t sub_ns[64] = {0};
                bool is_rd[64] = {0};
                uint64_t r_ios = 0, w_ios = 0;
                double *r_lats = malloc(sizeof(double) * 200000);
                double *w_lats = malloc(sizeof(double) * 200000);

#define PLUG_SUBMIT(zi_, t_) do {                                                              \
                    uint32_t zq = (zi_);                                                         \
                    uint64_t clba = plug_pend_lba[zq][0];                                        \
                    uint32_t csec = 0; int k = 0;                                                \
                    while (k < plug_pend_n[zq] && csec + plug_pend_sec[zq][k] <= max_merge_sec) { \
                        plug_cmd_slots[zq][k] = plug_pend_slots[zq][k];                          \
                        csec += plug_pend_sec[zq][k]; k++;                                       \
                    }                                                                            \
                    plug_cmd_n[zq] = k;                                                          \
                    for (int m = k; m < plug_pend_n[zq]; m++) {                                  \
                        plug_pend_slots[zq][m - k] = plug_pend_slots[zq][m];                     \
                        plug_pend_sec[zq][m - k] = plug_pend_sec[zq][m];                         \
                        plug_pend_lba[zq][m - k] = plug_pend_lba[zq][m];                         \
                    }                                                                            \
                    plug_pend_n[zq] -= k;                                                        \
                    plug_busy[zq] = true;                                                        \
                    dev_cmds++; dev_sec += csec;                                                 \
                    h.done[128U + zq] = false;                                                   \
                    hds_submit(d, (t_), 128ULL + zq, HDS_OP_WRITE, clba, csec, 0);               \
                } while (0)

                /* Issue one fio I/O for slot s at time t. Returns false if it has to wait. */
#define ISSUE(s_, t_, force_wr_) ({                                                            \
                    int s2 = (s_); hds_ns_t tt = (t_); bool ok = true;                           \
                    bool want_wr = (force_wr_) || ((int)(xorshift64(&rng) % 100ULL) >= ratio);   \
                    if (want_wr) {                                                               \
                        int pick_w = -1;                                                         \
                        uint32_t start_k = (uint32_t)(xorshift64(&rng) % 8ULL);                  \
                        uint32_t pk = start_k % 8U, zi0 = open_pool[pk];                         \
                        uint64_t z_end0 = (uint64_t)(smr_z0 + zi0) * p.zone_sectors + p.zone_sectors; \
                        if (z_wps[zi0] + bs_sec <= z_end0) {                                     \
                            pick_w = (int)zi0;                                                   \
                        } else {                                                                 \
                            /* fio closes a full zone and opens another in its place */          \
                            for (uint32_t tries = 0; tries < 32; tries++) {                      \
                                uint32_t cand = (next_repl_z++) % 32U;                           \
                                bool in_pool = false;                                            \
                                for (int q = 0; q < 8; q++) if (open_pool[q] == cand) in_pool = true; \
                                if (!in_pool && !plug_busy[cand] && !plug_pend_n[cand]) {        \
                                    open_pool[pk] = cand;                                        \
                                    uint64_t cbase = (uint64_t)(smr_z0 + cand) * p.zone_sectors;    \
                                    if (z_wps[cand] + bs_sec > cbase + p.zone_sectors) {         \
                                        /* only a full zone is reset before reuse */             \
                                        h.done[250U] = false;                                    \
                                        hds_submit(d, tt, 250ULL, HDS_OP_ZONE_RESET, cbase, 0, 0); \
                                        z_wps[cand] = cbase;                                     \
                                    }                                                            \
                                    pick_w = (int)cand;                                          \
                                    break;                                                       \
                                }                                                                \
                            }                                                                    \
                        }                                                                        \
                        if (pick_w >= 0) {                                                       \
                            uint32_t zi = (uint32_t)pick_w;                                      \
                            int pn = plug_pend_n[zi];                                            \
                            plug_pend_slots[zi][pn] = s2;                                        \
                            plug_pend_sec[zi][pn] = bs_sec;                                      \
                            plug_pend_lba[zi][pn] = z_wps[zi];                                   \
                            plug_pend_n[zi] = pn + 1;                                            \
                            z_wps[zi] += bs_sec;                                                 \
                            slot_state[s2] = 2; sub_ns[s2] = tt; is_rd[s2] = false;              \
                            h.done[s2] = false;                                                  \
                            if (!plug_busy[zi]) PLUG_SUBMIT(zi, tt);                             \
                        } else {                                                                 \
                            slot_state[s2] = 3; ok = false;                                      \
                        }                                                                        \
                    } else {                                                                     \
                        /* fio with max_open_zones reads only from the open zones (hardware      \
                         * per-IO logs: reads land in the same 8-10 zones being written), below  \
                         * fio's write pointer. */                                               \
                        uint32_t rk = (uint32_t)(xorshift64(&rng) % 8ULL), zi = open_pool[rk];   \
                        for (uint32_t k = 0; k < 8; k++) {                                       \
                            uint32_t zc = open_pool[(rk + k) % 8U];                              \
                            if (z_wps[zc] >= (uint64_t)(smr_z0 + zc) * p.zone_sectors + bs_sec) { zi = zc; break; } \
                        }                                                                        \
                        uint64_t z_base = (uint64_t)(smr_z0 + zi) * p.zone_sectors;                 \
                        uint64_t avail_sec = (z_wps[zi] > z_base + bs_sec) ? (z_wps[zi] - z_base) : 262144ULL; \
                        uint64_t nblks = avail_sec / bs_sec;                                     \
                        if (nblks == 0) nblks = 1;                                               \
                        uint64_t lba = z_base + (xorshift64(&rng) % nblks) * bs_sec;             \
                        slot_state[s2] = 1; sub_ns[s2] = tt; is_rd[s2] = true;                   \
                        h.done[s2] = false;                                                      \
                        hds_submit(d, tt, (uint64_t)s2, HDS_OP_READ, lba, bs_sec, 0);            \
                    }                                                                            \
                    ok; })

                for (int s = 0; s < qd; s++) ISSUE(s, now, false);

                for (;;) {
                    bool running = (now < run_end);
                    if (!running) {
                        bool any = false;
                        for (int s = 0; s < qd; s++) if (slot_state[s] == 1 || slot_state[s] == 2) any = true;
                        if (!any) break;
                    }
                    hds_ns_t nxt = hds_next_event(d);
                    if (nxt == HDS_NEVER) break;
                    now = nxt;
                    hds_advance(d, now);
                    /* device write completions -> the fio writes they carried */
                    for (uint32_t zi = 0; zi < 32; zi++) {
                        if (!plug_busy[zi] || !h.done[128U + zi]) continue;
                        h.done[128U + zi] = false;
                        plug_busy[zi] = false;
                        for (int k = 0; k < plug_cmd_n[zi]; k++) {
                            int s = plug_cmd_slots[zi][k];
                            h.done[s] = true;
                            h.done_ns[s] = h.done_ns[128U + zi];
                        }
                        plug_cmd_n[zi] = 0;
                        if (plug_pend_n[zi] > 0) PLUG_SUBMIT(zi, now);
                    }
                    for (int s = 0; s < qd; s++) {
                        bool finished = (slot_state[s] == 1 || slot_state[s] == 2) && h.done[s];
                        if (finished) {
                            if (now >= ramp_end && h.done_ns[s] <= run_end) {
                                double lus = (h.done_ns[s] - sub_ns[s]) / 1000.0;
                                if (is_rd[s] && r_ios < 200000) r_lats[r_ios++] = lus;
                                else if (!is_rd[s] && w_ios < 200000) w_lats[w_ios++] = lus;
                            }
                            h.done[s] = false;
                            slot_state[s] = 0;
                        }
                        if (!running) continue;
                        if (slot_state[s] == 0) ISSUE(s, now + 8000ULL, false);
                        else if (slot_state[s] == 3) ISSUE(s, now + 8000ULL, true);
                    }
                }
#undef ISSUE
#undef PLUG_SUBMIT

                if (getenv("HDS_VALIDATE_DEBUG") && dev_cmds)
                    fprintf(stderr, "smr r%d %uk qd%d: %" PRIu64 " write cmds, avg %.1f KiB\n",
                            ratio, bs_kb, qd, dev_cmds, dev_sec / 2.0 / (double)dev_cmds);
                /* the script's estimate: measured write bytes x (1 + ramp/runtime) */
                cum_written_sec += (uint64_t)((double)w_ios * bs_sec * (1.0 + 1.5 / 4.0));
                double dur_s = 4.0;
                double tot_iops = (r_ios + w_ios) / dur_s;
                double tot_mib_s = ((r_ios + w_ios) * (double)bs_kb / 1024.0) / dur_s;
                double rp50 = 0, wp50 = 0;
                if (r_ios > 0) { qsort(r_lats, r_ios, sizeof(double), cmp_dbl); rp50 = r_lats[r_ios / 2] / 1000.0; }
                if (w_ios > 0) { qsort(w_lats, w_ios, sizeof(double), cmp_dbl); wp50 = w_lats[w_ios / 2] / 1000.0; }
                free(r_lats); free(w_lats);

                if ((bs_kb == 4 || bs_kb == 64 || bs_kb == 256) && (qd == 1 || qd == 32 || qd == 64)) {
                    printf("  [Sim SMR] R/W=%3d/%3d BS=%4uK QD=%2d -> BW=%6.2f MiB/s, IOPS=%6.1f, R_p50=%5.2fms, W_p50=%5.2fms\n",
                           ratio, 100 - ratio, bs_kb, qd, tot_mib_s, tot_iops, rp50, wp50);
                }
                fprintf(jout, "    %s{\"read_ratio\":%d,\"bs\":\"%uk\",\"qd\":%d,\"total_bw_mib_s\":%.3f,"
                              "\"total_iops\":%.2f,\"r_p50_ms\":%.3f,\"w_p50_ms\":%.3f}\n",
                        first_smr ? "" : ",", ratio, bs_kb, qd, tot_mib_s, tot_iops, rp50, wp50);
                first_smr = 0;
            }
        }
    }
    fprintf(jout, "  ]\n}\n");
    fclose(jout);

    hds_destroy(d);
    return 0;
}

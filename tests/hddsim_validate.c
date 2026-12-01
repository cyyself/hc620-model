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
    /* Pre-populate SMR OD zones 16..47 half-full (128 MiB each) */
    run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET_ALL, 0, 0, 0, NULL);
    for (uint32_t z = 16; z < 48; z++) {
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
                hds_ns_t ramp_end = t_start + 1000000000ULL; /* 1s ramp */
                hds_ns_t run_end = ramp_end + 2500000000ULL;  /* 2.5s steady-state */

                uint64_t sub_ns[64] = {0};
                bool is_rd[64] = {0};
                for (int s = 0; s < qd; s++) {
                    h.done[s] = false;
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
                            if (now < run_end) {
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
                /* Drain in-flight */
                for (;;) {
                    bool any = false;
                    for (int s = 0; s < qd; s++) if (!h.done[s]) any = true;
                    if (!any) break;
                    hds_ns_t nxt = hds_next_event(d);
                    if (nxt == HDS_NEVER) break;
                    now = nxt;
                    hds_advance(d, now);
                }
                run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);

                double dur_s = 2.5;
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
    /* Pre-fill 32 SMR OD zones (16..47) to 50% (128 MiB = 262144 sec) once, then top up/reset as needed */
    uint64_t z_wps[32];
    for (uint32_t zi = 0; zi < 32; zi++) {
        uint32_t z = 16U + zi;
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
                /* Ensure each of the 32 SMR OD zones is near 50% full [112 MiB, 192 MiB] */
                for (uint32_t zi = 0; zi < 32; zi++) {
                    uint32_t z = 16U + zi;
                    uint64_t z_base = (uint64_t)z * p.zone_sectors;
                    if (z_wps[zi] < z_base + 229376ULL || z_wps[zi] > z_base + 393216ULL) {
                        run_sync_op(d, &h, &now, HDS_OP_ZONE_RESET, z_base, 0, 0, NULL);
                        for (int c = 0; c < 64; c++) {
                            run_sync_op(d, &h, &now, HDS_OP_WRITE, z_base + (uint64_t)c * 4096ULL, 4096U, 0, NULL);
                        }
                        z_wps[zi] = z_base + 262144ULL;
                    }
                }
                run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);
                now += 200000000ULL;
                hds_advance(d, now);

                /* Emulate fio zonemode=zbd with max_open_zones=8 (8 active write zones, 1 write in-flight per zone lock!) */
                uint32_t open_pool[8] = {0, 1, 2, 3, 4, 5, 6, 7};
                uint32_t next_repl_z = 8;
                bool z_wr_locked[32] = {0};
                int slot_w_zi[64];
                bool slot_pending_wr[64] = {0};
                for (int s = 0; s < 64; s++) slot_w_zi[s] = -1;

                hds_ns_t t_start = now;
                hds_ns_t ramp_end = t_start + 800000000ULL;
                hds_ns_t run_end = ramp_end + 2000000000ULL;

                uint64_t sub_ns[64] = {0};
                bool is_rd[64] = {0};

                for (int s = 0; s < qd; s++) {
                    h.done[s] = false;
                    bool want_wr = ((int)(xorshift64(&rng) % 100ULL) >= ratio);
                    if (want_wr) {
                        int pick_w = -1;
                        uint32_t start_k = (uint32_t)(xorshift64(&rng) % 8ULL);
                        for (uint32_t k = 0; k < 8; k++) {
                            uint32_t zi = open_pool[(start_k + k) % 8U];
                            if (!z_wr_locked[zi]) { pick_w = (int)zi; break; }
                        }
                        if (pick_w >= 0) {
                            uint32_t zi = (uint32_t)pick_w;
                            uint64_t z_end = (uint64_t)(16U + zi) * p.zone_sectors + p.zone_sectors;
                            if (z_wps[zi] + bs_sec > z_end) {
                                hds_submit(d, now, 250ULL, HDS_OP_ZONE_RESET, (uint64_t)(16U + zi) * p.zone_sectors, 0, 0);
                                z_wps[zi] = (uint64_t)(16U + zi) * p.zone_sectors;
                            }
                            z_wr_locked[zi] = true;
                            slot_w_zi[s] = (int)zi;
                            slot_pending_wr[s] = false;
                            uint64_t lba = z_wps[zi];
                            z_wps[zi] += bs_sec;
                            sub_ns[s] = now;
                            is_rd[s] = false;
                            hds_submit(d, now, (uint64_t)s, HDS_OP_WRITE, lba, bs_sec, 0);
                        } else {
                            /* Wait for one of the 8 open zones to unlock (preserves exact R/W ratio!) */
                            h.done[s] = true;
                            slot_w_zi[s] = -2;
                            slot_pending_wr[s] = true;
                        }
                    } else {
                        /* Random read below WP across the 32 SMR zones */
                        uint32_t zi = (uint32_t)(xorshift64(&rng) % 32ULL);
                        uint64_t z_base = (uint64_t)(16U + zi) * p.zone_sectors;
                        uint64_t avail_sec = (z_wps[zi] > z_base + bs_sec) ? (z_wps[zi] - z_base) : 262144ULL;
                        uint64_t nblks = avail_sec / bs_sec;
                        if (nblks == 0) nblks = 1;
                        uint64_t lba = z_base + (xorshift64(&rng) % nblks) * bs_sec;
                        slot_w_zi[s] = -1;
                        slot_pending_wr[s] = false;
                        sub_ns[s] = now;
                        is_rd[s] = true;
                        hds_submit(d, now, (uint64_t)s, HDS_OP_READ, lba, bs_sec, 0);
                    }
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
                        bool need_submit = (slot_w_zi[s] == -2);
                        if (h.done[s] && slot_w_zi[s] != -2) {
                            if (slot_w_zi[s] >= 0) {
                                z_wr_locked[slot_w_zi[s]] = false;
                                slot_w_zi[s] = -1;
                            }
                            if (now >= ramp_end) {
                                double lus = (h.done_ns[s] - sub_ns[s]) / 1000.0;
                                if (is_rd[s] && r_ios < 200000) r_lats[r_ios++] = lus;
                                else if (!is_rd[s] && w_ios < 200000) w_lats[w_ios++] = lus;
                            }
                            h.done[s] = false;
                            need_submit = true;
                        }
                        if (!need_submit) continue;
                        if (now >= run_end) { h.done[s] = true; slot_w_zi[s] = -2; continue; }

                        bool want_wr = slot_pending_wr[s] ? true : ((int)(xorshift64(&rng) % 100ULL) >= ratio);
                        if (want_wr) {
                            int pick_w = -1;
                            uint32_t start_k = (uint32_t)(xorshift64(&rng) % 8ULL);
                            for (uint32_t k = 0; k < 8; k++) {
                                uint32_t zi = open_pool[(start_k + k) % 8U];
                                if (!z_wr_locked[zi]) { pick_w = (int)zi; break; }
                            }
                            if (pick_w >= 0) {
                                uint32_t zi = (uint32_t)pick_w;
                                uint64_t z_end = (uint64_t)(16U + zi) * p.zone_sectors + p.zone_sectors;
                                if (z_wps[zi] + bs_sec > z_end) {
                                    for (uint32_t tries = 0; tries < 32; tries++) {
                                        uint32_t cand = (next_repl_z++) % 32U;
                                        bool in_pool = false;
                                        for (int k = 0; k < 8; k++) if (open_pool[k] == cand) in_pool = true;
                                        if (!in_pool && !z_wr_locked[cand]) {
                                            for (int k = 0; k < 8; k++) if (open_pool[k] == zi) open_pool[k] = cand;
                                            zi = cand;
                                            break;
                                        }
                                    }
                                    hds_submit(d, now, 250ULL, HDS_OP_ZONE_RESET, (uint64_t)(16U + zi) * p.zone_sectors, 0, 0);
                                    z_wps[zi] = (uint64_t)(16U + zi) * p.zone_sectors;
                                }
                                z_wr_locked[zi] = true;
                                slot_w_zi[s] = (int)zi;
                                slot_pending_wr[s] = false;
                                h.done[s] = false;
                                uint64_t lba = z_wps[zi];
                                z_wps[zi] += bs_sec;
                                sub_ns[s] = now + 8000ULL;
                                is_rd[s] = false;
                                hds_submit(d, now + 8000ULL, (uint64_t)s, HDS_OP_WRITE, lba, bs_sec, 0);
                            } else {
                                h.done[s] = true;
                                slot_w_zi[s] = -2;
                                slot_pending_wr[s] = true;
                            }
                        } else {
                            uint32_t zi = (uint32_t)(xorshift64(&rng) % 32ULL);
                            uint64_t z_base = (uint64_t)(16U + zi) * p.zone_sectors;
                            uint64_t avail_sec = (z_wps[zi] > z_base + bs_sec) ? (z_wps[zi] - z_base) : 262144ULL;
                            uint64_t nblks = avail_sec / bs_sec;
                            if (nblks == 0) nblks = 1;
                            uint64_t lba = z_base + (xorshift64(&rng) % nblks) * bs_sec;
                            slot_w_zi[s] = -1;
                            slot_pending_wr[s] = false;
                            h.done[s] = false;
                            sub_ns[s] = now + 8000ULL;
                            is_rd[s] = true;
                            hds_submit(d, now + 8000ULL, (uint64_t)s, HDS_OP_READ, lba, bs_sec, 0);
                        }
                    }
                }
                for (;;) {
                    bool any = false;
                    for (int s = 0; s < qd; s++) if (!h.done[s] && slot_w_zi[s] != -2) any = true;
                    if (!any) break;
                    hds_ns_t nxt = hds_next_event(d);
                    if (nxt == HDS_NEVER) break;
                    now = nxt;
                    hds_advance(d, now);
                }
                run_sync_op(d, &h, &now, HDS_OP_FLUSH, 0, 0, 0, NULL);

                double dur_s = 2.0;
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

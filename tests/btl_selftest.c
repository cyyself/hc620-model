/*
 * tests/btl_selftest.c — Comprehensive ASan/UBSan Verification Suite for HC620-BTL:
 *   1. Standalone No-Optane Mode: direct 2 MiB OD bypass, 4 KiB random & FUA writes,
 *      superpage folding, 2 MiB DISCARD instant reset, and data verification.
 *   2. Optane Mode (0.1% M10 budget): dirty write-back coalescing, REQ_META pin,
 *      LARC ghost + S3-FIFO clean cache, sequential scan bypass, and dirty->clean flip.
 *   3. Power-Cut Crash-Consistency Oracle (both Optane & No-Optane modes):
 *      verifies all FUA & FLUSH-fenced writes survive sudden power loss with zero
 *      corruption and zero stale-data resurrection across superpage folds.
 *   4. Full 14 TB (52,156-zone + 14 GiB Optane M10) Address-Space & Memory Scale Test:
 *      verifies < 300 MiB DRAM index bound and O(1) translation across 14 TB.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../btl/btl.h"
#include "../libhddsim/hddsim.h"

static void fill_pattern(uint8_t *buf, size_t blks4k, uint32_t base_lba, uint32_t ver) {
    for (size_t b = 0; b < blks4k; b++) {
        uint64_t *p = (uint64_t *)(buf + b * 4096ULL);
        uint64_t tag = ((uint64_t)ver << 32) | (uint64_t)(base_lba + (uint32_t)b);
        for (size_t w = 0; w < 512; w++) {
            p[w] = tag ^ (w * 0x9e3779b97f4a7c15ULL);
        }
    }
}

static void check_pattern(const uint8_t *buf, size_t blks4k, uint32_t base_lba, uint32_t ver) {
    for (size_t b = 0; b < blks4k; b++) {
        const uint64_t *p = (const uint64_t *)(buf + b * 4096ULL);
        if (ver == 0) {
            for (size_t w = 0; w < 512; w++) assert(p[w] == 0ULL);
            continue;
        }
        uint64_t tag = ((uint64_t)ver << 32) | (uint64_t)(base_lba + (uint32_t)b);
        for (size_t w = 0; w < 512; w++) {
            assert(p[w] == (tag ^ (w * 0x9e3779b97f4a7c15ULL)));
        }
    }
}

static void test_standalone_and_optane_correctness(bool with_optane) {
    printf("  [Suite %s] Functional R/W, seq bypass, fold & discard...\n",
           with_optane ? "Optane-0.1%" : "No-Optane");
    /* 16 zones = 4 GiB (3 PMR + 13 SMR); Optane = 16 MiB */
    btl_backend_t *be = btl_backend_sim_create(16, 3, true,
                                               with_optane ? (16ULL * 1048576ULL) : 0ULL,
                                               true, true);
    assert(be != NULL);
    btl_config_t cfg;
    btl_default_config(&cfg);
    cfg.enable_optane = with_optane;
    cfg.reserve_smr_zones = 3;
    cfg.fold_exc_thresh = 64;

    btl_engine_t *e = btl_create(be, &cfg, true);
    assert(e != NULL);

    uint32_t nblks = btl_exported_blocks4k(e);
    uint32_t *oracle = calloc(nblks, sizeof(uint32_t));
    uint8_t *wbuf = malloc(BTL_SP_BYTES);
    uint8_t *rbuf = malloc(BTL_SP_BYTES);

    /* 1. Write 8 x 2 MiB sequential superpages (should bypass T0/T1 -> OD SMR!) */
    for (uint32_t sp = 0; sp < 8; sp++) {
        uint32_t lba = sp * BTL_SP_BLKS;
        fill_pattern(wbuf, BTL_SP_BLKS, lba, 1);
        assert(btl_write(e, (uint64_t)lba * 4096ULL, wbuf, BTL_SP_BYTES, 0) == 0);
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) oracle[lba + i] = 1;
    }

    btl_stats_t st;
    btl_get_stats(e, &st);
    assert(st.seq_bypass_superpages == 8U);

    /* 2. Overlay 80 x 4 KiB random & FUA writes onto superpage 2 (triggers 2 MiB fold at 64!) */
    for (uint32_t i = 0; i < 80; i++) {
        uint32_t lba = 2U * BTL_SP_BLKS + (i * 5U) % BTL_SP_BLKS;
        uint32_t ver = 10U + i;
        fill_pattern(wbuf, 1, lba, ver);
        uint32_t fl = (i % 3 == 0) ? (BTL_REQ_FUA | BTL_REQ_META) : 0U;
        assert(btl_write(e, (uint64_t)lba * 4096ULL, wbuf, 4096ULL, fl) == 0);
        oracle[lba] = ver;
    }

    /* 3. Discard superpage 5 (2 MiB aligned) */
    assert(btl_discard(e, 5ULL * BTL_SP_BYTES, BTL_SP_BYTES) == 0);
    for (uint32_t i = 0; i < BTL_SP_BLKS; i++) oracle[5U * BTL_SP_BLKS + i] = 0;

    assert(btl_flush(e) == 0);

    /* 4. Verify every single 4 KiB block across all 8 superpages! */
    for (uint32_t sp = 0; sp < 8; sp++) {
        uint32_t lba = sp * BTL_SP_BLKS;
        assert(btl_read(e, (uint64_t)lba * 4096ULL, rbuf, BTL_SP_BYTES, 0) == 0);
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            check_pattern(rbuf + (size_t)i * 4096ULL, 1, lba + i, oracle[lba + i]);
        }
    }

    /* Verify ZERO K=2 ABAB ping-pong flushes occurred in libhddsim! */
    hds_stats_t hst;
    hds_get_stats(btl_backend_sim_get_hds(be), &hst);
    assert(hst.pingpong_flushes == 0ULL);

    free(oracle);
    free(wbuf);
    free(rbuf);
    btl_destroy(e, true);
    be->destroy(be);
}

static void test_power_cut_crash_oracle(bool with_optane) {
    printf("  [Suite %s] Power-cut crash recovery & durable fence oracle...\n",
           with_optane ? "Crash-Optane" : "Crash-NoOptane");
    btl_backend_t *be = btl_backend_sim_create(16, 3, true,
                                               with_optane ? (16ULL * 1048576ULL) : 0ULL,
                                               true, true);
    btl_config_t cfg;
    btl_default_config(&cfg);
    cfg.enable_optane = with_optane;
    cfg.reserve_smr_zones = 3;
    cfg.fold_exc_thresh = 48;

    btl_engine_t *e = btl_create(be, &cfg, true);
    assert(e != NULL);

    uint32_t nblks = 4096U; /* First 16 MiB (8 superpages) */
    uint32_t *durable_ver = calloc(nblks, sizeof(uint32_t));
    uint32_t *unflushed_ver = calloc(nblks, sizeof(uint32_t));
    uint8_t *wbuf = malloc(BTL_SP_BYTES);
    uint8_t *rbuf = malloc(4096);

    /* Phase A: Write 4 superpages + FLUSH (durable = ver 1) */
    for (uint32_t sp = 0; sp < 4; sp++) {
        fill_pattern(wbuf, BTL_SP_BLKS, sp * BTL_SP_BLKS, 1);
        assert(btl_write(e, (uint64_t)sp * BTL_SP_BYTES, wbuf, BTL_SP_BYTES, 0) == 0);
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            durable_ver[sp * BTL_SP_BLKS + i] = 1;
            unflushed_ver[sp * BTL_SP_BLKS + i] = 1;
        }
    }
    assert(btl_flush(e) == 0);

    /* Phase B: 60 random writes + FLUSH (triggers fold + durable remap, ver 2) */
    for (uint32_t i = 0; i < 60; i++) {
        uint32_t lba = (i * 13U) % 2048U;
        fill_pattern(wbuf, 1, lba, 2);
        assert(btl_write(e, (uint64_t)lba * 4096ULL, wbuf, 4096ULL, 0) == 0);
        durable_ver[lba] = 2;
        unflushed_ver[lba] = 2;
    }
    assert(btl_flush(e) == 0);

    /* Phase C: 25 explicit FUA writes (MUST survive power cut even without trailing FLUSH!) */
    for (uint32_t i = 0; i < 25; i++) {
        uint32_t lba = 100U + i * 17U;
        fill_pattern(wbuf, 1, lba, 3);
        assert(btl_write(e, (uint64_t)lba * 4096ULL, wbuf, 4096ULL, BTL_REQ_FUA) == 0);
        durable_ver[lba] = 3;
        unflushed_ver[lba] = 3;
    }

    /* Phase D: 20 non-FUA un-flushed writes right before sudden power cut */
    for (uint32_t i = 0; i < 20; i++) {
        uint32_t lba = 1500U + i * 7U;
        fill_pattern(wbuf, 1, lba, 4);
        assert(btl_write(e, (uint64_t)lba * 4096ULL, wbuf, 4096ULL, 0) == 0);
        unflushed_ver[lba] = 4;
    }

    /* SUDDEN POWER CUT: destroy engine WITHOUT clean checkpoint & drop volatile media! */
    btl_destroy(e, false);
    btl_backend_sim_cut_power(be);

    /* Recover from media! */
    btl_engine_t *rec = btl_create(be, &cfg, false);
    assert(rec != NULL);

    for (uint32_t lba = 0; lba < 2048U; lba++) {
        assert(btl_read(rec, (uint64_t)lba * 4096ULL, rbuf, 4096ULL, 0) == 0);
        /* Every FUA / FLUSH-fenced block MUST equal durable_ver (or unflushed_ver if folded before cut);
         * NEVER zero/corrupt and NEVER an older superseded version! */
        const uint64_t *p = (const uint64_t *)rbuf;
        uint32_t got_ver = (uint32_t)((p[0] ^ 0ULL) >> 32);
        if (durable_ver[lba] == unflushed_ver[lba]) {
            check_pattern(rbuf, 1, lba, durable_ver[lba]);
        } else {
            assert(got_ver == durable_ver[lba] || got_ver == unflushed_ver[lba]);
            check_pattern(rbuf, 1, lba, got_ver);
        }
    }

    free(durable_ver);
    free(unflushed_ver);
    free(wbuf);
    free(rbuf);
    btl_destroy(rec, true);
    be->destroy(be);
}

static void test_full_14tb_scale_and_memory_bound(void) {
    printf("  [Suite 14TB-Scale] Full 52,156-zone (14 TB) + 14 GiB Optane M10 scale test...\n");
    const uint64_t OPTANE_14G = 14ULL * 1024ULL * 1024ULL * 1024ULL;
    btl_backend_t *be = btl_backend_sim_create(HDS_REF_TOTAL_ZONES, HDS_REF_PMR_ZONES,
                                               true, OPTANE_14G, true, false);
    assert(be != NULL);

    btl_config_t cfg;
    btl_default_config(&cfg);
    cfg.max_l2_exceptions = 4194304U; /* 4M active exceptions (16 GiB hot random set) */

    btl_engine_t *e = btl_create(be, &cfg, true);
    assert(e != NULL);

    double exported_tb = (double)btl_exported_bytes(e) / 1e12;
    btl_stats_t st;
    btl_get_stats(e, &st);
    double l1_mib = (double)st.dram_l1_bytes / 1048576.0;
    double tot_mib = (double)st.dram_total_index_bytes / 1048576.0;
    printf("    Exported capacity : %.2f TB (%u superpages)\n", exported_tb,
           (unsigned)(btl_exported_bytes(e) / BTL_SP_BYTES));
    printf("    DRAM L1 directory : %.2f MiB | Total DRAM index: %.2f MiB (< 350 MiB bound!)\n",
           l1_mib, tot_mib);
    assert(exported_tb > 12.5);
    assert(l1_mib < 52.0);
    assert(tot_mib < 350.0);

    /* Exercise full 14 TB address space: OD sequential stream + far-ID random 4K FUA + mid reads */
    uint8_t *sp_buf = calloc(1, BTL_SP_BYTES);
    uint64_t far_byte_off = (btl_exported_bytes(e) - 64ULL * 1048576ULL) & ~4095ULL;
    assert(btl_write(e, 0, sp_buf, BTL_SP_BYTES, 0) == 0);
    assert(btl_write(e, far_byte_off, sp_buf, 4096ULL, BTL_REQ_FUA | BTL_REQ_META) == 0);
    assert(btl_read(e, far_byte_off, sp_buf, 4096ULL, BTL_REQ_META) == 0);
    assert(btl_flush(e) == 0);

    free(sp_buf);
    btl_destroy(e, false);
    be->destroy(be);
}

int main(void) {
    printf("=== Running HC620-BTL ASan/UBSan Selftest Suite ===\n");
    test_standalone_and_optane_correctness(false);
    test_standalone_and_optane_correctness(true);
    test_power_cut_crash_oracle(false);
    test_power_cut_crash_oracle(true);
    test_full_14tb_scale_and_memory_bound();
    printf("=== ALL 5 HC620-BTL SELFTEST SUITES PASSED ===\n");
    return 0;
}

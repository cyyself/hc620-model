#include "../libhddsim/hddsim.h"

#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    uint32_t count;
    uint64_t ids[2048];
    hds_status_t sts[2048];
    hds_ns_t ts[2048];
} cb_log_t;

static void on_cb(void *ctx, uint64_t req_id, hds_status_t status, hds_ns_t done_ns, uint64_t out_lba) {
    (void)out_lba;
    cb_log_t *l = (cb_log_t *)ctx;
    uint32_t idx = l->count % 2048U;
    l->ids[idx] = req_id;
    l->sts[idx] = status;
    l->ts[idx] = done_ns;
    l->count++;
}

static bool find_cb(const cb_log_t *l, uint64_t id, hds_status_t *st, hds_ns_t *t) {
    uint32_t n = (l->count < 2048U) ? l->count : 2048U;
    for (uint32_t i = 0; i < n; i++) {
        if (l->ids[i] == id) {
            if (st) *st = l->sts[i];
            if (t) *t = l->ts[i];
            return true;
        }
    }
    return false;
}

typedef struct {
    hds_ns_t dt_ns;
    hds_opc_t op;
    uint64_t lba;
    uint32_t sec;
    uint32_t flags;
} trace_op_t;

static void run_timestamped_trace(bool tick_paced, hds_tstats_t *out_ts, hds_ns_t *out_makespan) {
    cb_log_t log = {0};
    hds_params_t p;
    hds_default_params(&p, 256U, 16U);
    hds_disk_t *d = hds_create(&p, on_cb, &log);
    assert(d != NULL);

    trace_op_t trace[120];
    uint32_t n = 0;
    uint64_t z_swr0 = 20ULL * p.zone_sectors;
    uint64_t z_swr1 = 21ULL * p.zone_sectors;
    for (uint32_t i = 0; i < 30; i++) {
        trace[n++] = (trace_op_t){ 200000ULL, HDS_OP_WRITE, z_swr0 + i * 64ULL, 64U, (i % 7 == 6) ? HDS_REQ_FUA : 0U };
        trace[n++] = (trace_op_t){ 150000ULL, HDS_OP_WRITE, z_swr1 + i * 64ULL, 64U, 0U };
        trace[n++] = (trace_op_t){ 300000ULL, HDS_OP_WRITE, (i * 128ULL) % (16ULL * p.zone_sectors), 32U, 0U };
        trace[n++] = (trace_op_t){ 250000ULL, HDS_OP_READ,  ((i * 256ULL) % (8ULL * p.zone_sectors)), 64U, 0U };
    }

    hds_ns_t t0 = 1000000ULL;
    hds_ns_t cur = t0;
    for (uint32_t i = 0; i < n; i++) {
        hds_ns_t target_arr = cur + trace[i].dt_ns;
        if (tick_paced) {
            while (cur + 10000ULL < target_arr) {
                cur += 10000ULL;
                hds_advance(d, cur);
            }
            cur = target_arr;
            hds_advance(d, cur);
        } else {
            for (;;) {
                hds_ns_t nx = hds_next_event(d);
                if (nx == HDS_NEVER || nx > target_arr) break;
                cur = nx;
                hds_advance(d, cur);
            }
            cur = target_arr;
            hds_advance(d, cur);
        }
        assert(hds_submit_ex(d, cur, 10000ULL + i, trace[i].op,
                             trace[i].lba, trace[i].sec, trace[i].flags) == HDS_OK);
        hds_drain_cbs(d);
    }
    /* Final barrier flush */
    assert(hds_submit_ex(d, cur, 99999ULL, HDS_OP_FLUSH, 0, 0, 0) == HDS_OK);
    hds_drain_cbs(d);
    if (tick_paced) {
        while (!find_cb(&log, 99999ULL, NULL, NULL)) {
            cur += 10000ULL;
            hds_advance(d, cur);
        }
    } else {
        while (!find_cb(&log, 99999ULL, NULL, NULL)) {
            hds_ns_t nx = hds_next_event(d);
            assert(nx != HDS_NEVER);
            cur = nx;
            hds_advance(d, cur);
        }
    }
    hds_ns_t max_done = t0;
    for (uint32_t i = 0; i < log.count && i < 2048U; i++) {
        if (log.ts[i] > max_done) max_done = log.ts[i];
    }
    /* Idle read-ahead keeps streaming after the last completion and is charged up to
     * the current time, so read both runs' counters at the same instant rather than
     * at the paced run's tick-rounded `cur`. */
    hds_ns_t t_end = max_done + 20000000ULL;
    if (tick_paced) {
        while (cur + 10000ULL < t_end) {
            cur += 10000ULL;
            hds_advance(d, cur);
        }
    }
    hds_advance(d, t_end);
    assert(hds_get_busy_overlap_ns(d) == 0ULL);
    hds_get_tstats(d, out_ts);
    *out_makespan = max_done - t0;
    hds_destroy(d);
}

int main(void) {
    cb_log_t log = {0};
    hds_params_t p;
    hds_default_params(&p, 256U, 16U);
    hds_disk_t *d = hds_create(&p, on_cb, &log);
    assert(d != NULL);
    hds_ns_t now = 1000000ULL;

    printf("1. Testing Split 512 KiB Sequential Reads (OD & ID) + Bounded Cache...\n");
    uint32_t z_od = 16U, z_id = 254U;
    for (int zi = 0; zi < 2; zi++) {
        uint32_t z = zi ? z_id : z_od;
        uint64_t base = (uint64_t)z * p.zone_sectors;
        for (uint32_t c = 0; c < 256; c++) {
            log.count = 0;
            hds_submit(d, now, 1, HDS_OP_WRITE, base + c * 2048ULL, 2048U, 0);
            now = hds_quiesce(d, now);
        }
    }
    for (int zi = 0; zi < 2; zi++) {
        uint32_t z = zi ? z_id : z_od;
        uint64_t base = (uint64_t)z * p.zone_sectors;
        log.count = 0;
        hds_submit(d, now, 2, HDS_OP_READ, base, 8U, 0);
        while (log.count == 0) { now = hds_next_event(d); hds_advance(d, now); }
        hds_ns_t t0 = now;
        for (uint32_t c = 0; c < 512; c++) {
            log.count = 0;
            hds_submit(d, now, 100 + c, HDS_OP_READ, base + c * 1024ULL, 1024U, 0);
            while (log.count == 0) { now = hds_next_event(d); hds_advance(d, now); }
            now += 15000ULL;
        }
        double mib_s = 256.0 / ((now - t0) / 1e9);
        printf("   Zone %3u 512KiB-split Seq Read = %.2f MiB/s\n", z, mib_s);
        if (!zi) assert(mib_s > 220.0 && mib_s < 255.0);
        else     assert(mib_s > 105.0 && mib_s < 125.0);
    }
    /* Verify bounded read cache: re-reading start of Zone 16 after 256 MiB scan misses cache */
    hds_stats_t st_pre_reread, st_post_reread;
    hds_get_stats(d, &st_pre_reread);
    log.count = 0;
    hds_submit(d, now, 991, HDS_OP_READ, (uint64_t)z_od * p.zone_sectors, 64U, 0);
    now = hds_quiesce(d, now);
    hds_get_stats(d, &st_post_reread);
    assert(st_post_reread.read_cache_hits == st_pre_reread.read_cache_hits);

    printf("2. Testing Throttled Sequential Read Platter Busy Time...\n");
    hds_reset_stats(d);
    uint64_t z_throt = (uint64_t)z_od * p.zone_sectors;
    for (uint32_t m = 0; m < 64U; m++) {
        log.count = 0;
        hds_submit(d, now, 3000 + m, HDS_OP_READ, z_throt + (uint64_t)m * 2048ULL, 2048U, 0);
        while (log.count == 0) { now = hds_next_event(d); hds_advance(d, now); }
        now += 10000000ULL; /* 10 ms sleep between 1 MiB reads (> 4.13 ms zone xfer) */
        hds_advance(d, now);
    }
    hds_tstats_t ts_h3;
    hds_get_tstats(d, &ts_h3);
    double min_platter_ms = (64.0 / 242.24) * 1000.0; /* ~264.2 ms pure platter xfer */
    printf("   64 MiB throttled read: media_busy=%.2f ms (media_rd=%.2f ms, rot=%.2f ms; min_xfer=%.2f ms)\n",
           ts_h3.media_busy_ns / 1e6, ts_h3.media_rd_ns / 1e6, ts_h3.rot_ns / 1e6, min_platter_ms);
    assert(ts_h3.media_rd_ns / 1e6 >= min_platter_ms * 0.98);
    assert(ts_h3.rot_ns > 50000000ULL); /* Rotational re-acquire occurred after RA stalled! */

    printf("3. Testing Serialized Non-Overlapping FINISH + Multi-Span Bounds...\n");
    uint64_t z20 = 20ULL * p.zone_sectors;
    hds_submit(d, now, 10, HDS_OP_ZONE_RESET, z20, 0, 0);
    now = hds_quiesce(d, now);
    log.count = 0;
    hds_submit(d, now, 11, HDS_OP_WRITE, z20, 2048U, 0); /* 1 MiB buffered in WCE */
    hds_submit(d, now, 12, HDS_OP_ZONE_FINISH, z20, 0, 0);
    while (!find_cb(&log, 12, NULL, NULL)) {
        hds_ns_t nx = hds_next_event(d);
        assert(nx != HDS_NEVER);
        now = nx;
        hds_advance(d, now);
    }
    /* At the exact moment FINISH completes, dirty prefix MUST already be retired on media! */
    hds_stats_t st_fin;
    hds_get_stats(d, &st_fin);
    assert(st_fin.dirty_bytes_current == 0ULL);
    hds_read_span_t spans[4];
    uint32_t nsp = hds_read_spans(d, z20, 4096U, spans, 4);
    assert(nsp == 2U && spans[0].valid_media && spans[0].nr_sec512 == 2048U &&
           !spans[1].valid_media && spans[1].nr_sec512 == 2048U);
    /* Cross-zone read into 1-element hds_read_valid_sectors */
    uint64_t z21 = 21ULL * p.zone_sectors;
    hds_submit(d, now, 13, HDS_OP_ZONE_RESET, z21, 0, 0);
    hds_submit(d, now, 14, HDS_OP_WRITE, z21, 64U, 0);
    now = hds_quiesce(d, now);
    uint32_t vsec = hds_read_valid_sectors(d, z20, (uint32_t)(p.zone_sectors + 128ULL));
    assert(vsec == 2048U);

    printf("4. Testing 12-Zone Journal-Batch FUA Frontier Persistence & Reset...\n");
    log.count = 0;
    for (uint32_t k = 0; k < 12U; k++) {
        uint64_t zk = (uint64_t)(30U + k) * p.zone_sectors;
        hds_submit(d, now, 400 + k, HDS_OP_ZONE_RESET, zk, 0, 0);
    }
    now = hds_quiesce(d, now);
    log.count = 0;
    for (uint32_t k = 0; k < 12U; k++) {
        uint64_t zk = (uint64_t)(30U + k) * p.zone_sectors;
        assert(hds_submit_ex(d, now, 500 + k, HDS_OP_WRITE, zk, 64U, HDS_REQ_FUA) == HDS_OK);
    }
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    for (uint32_t k = 0; k < 12U; k++) {
        hds_status_t st_k = HDS_ERR_INVALID_FIELD;
        assert(find_cb(&log, 500 + k, &st_k, NULL) && st_k == HDS_OK);
    }
    /* Reset controller and verify WPs do NOT roll back (wp_cache & wp_media advanced!) */
    hds_reset_controller(d, now);
    const char *tmp_zmeta = "/tmp/hddsim_selftest_r2.zmeta";
    assert(hds_save_state(d, tmp_zmeta) == 0);
    hds_disk_t *d_reload = hds_create(&p, on_cb, &log);
    assert(d_reload && hds_load_state(d_reload, tmp_zmeta) == 0);
    for (uint32_t k = 0; k < 12U; k++) {
        hds_zone_desc_t zd;
        uint64_t zk = (uint64_t)(30U + k) * p.zone_sectors;
        assert(hds_report_zones(d_reload, zk, 0, &zd, 1, NULL) == 1U);
        assert(zd.wp_lba == zk + 64ULL);
        assert(hds_read_valid_sectors(d_reload, zk, 64U) == 64U);
    }
    hds_destroy(d_reload);
    unlink(tmp_zmeta);
    printf("   12-zone journal-batch FUA WPs survived controller reset & .zmeta reload!\n");

    printf("5. Testing Deferred Payload Visibility, Cancel Rollback & Snapshot FULL Guard...\n");
    uint64_t z45 = 45ULL * p.zone_sectors;
    hds_submit(d, now, 600, HDS_OP_ZONE_RESET, z45, 0, 0);
    now = hds_quiesce(d, now);
    log.count = 0;
    /* Submit W1 [0..64) and W2 [64..128) with DEFER_PAYLOAD */
    assert(hds_submit_ex(d, now, 601, HDS_OP_WRITE, z45, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    assert(hds_submit_ex(d, now, 602, HDS_OP_WRITE, z45 + 64ULL, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    hds_drain_cbs(d);
    /* Neither committed yet -> valid sectors MUST be 0! */
    assert(hds_read_valid_sectors(d, z45, 128U) == 0U);
    /* Commit W2 out of order BEFORE W1 -> valid_end MUST STILL remain 0! */
    hds_commit_write_payload(d, z45 + 64ULL, 64U, 602);
    assert(hds_read_valid_sectors(d, z45, 128U) == 0U);
    /* Cancel uncommitted W1 -> WP rolls back to z45 and W2 fails with UNALIGNED_WP! */
    assert(hds_cancel(d, 601, now) == true);
    now = hds_quiesce(d, now);
    hds_status_t st602 = HDS_OK;
    assert(find_cb(&log, 602, &st602, NULL) && st602 == HDS_ERR_UNALIGNED_WP);
    hds_zone_desc_t zd45;
    assert(hds_report_zones(d, z45, 0, &zd45, 1, NULL) == 1U);
    assert(zd45.wp_lba == z45 && hds_read_valid_sectors(d, z45, 128U) == 0U);

    /* Public hds_abort_uncommitted_write() terminal ownership test:
     * Abort uncommitted prefix 603 -> accept replacements 605 + 606 -> hds_cancel(603) MUST
     * return false without rolling back replacements, and FLUSH 607 MUST succeed! */
    log.count = 0;
    assert(hds_submit_ex(d, now, 603, HDS_OP_WRITE, z45, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    assert(hds_submit_ex(d, now, 604, HDS_OP_WRITE, z45 + 64ULL, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    hds_abort_uncommitted_write(d, 603, now);
    assert(hds_report_zones(d, z45, 0, &zd45, 1, NULL) == 1U && zd45.wp_lba == z45);
    assert(hds_submit_ex(d, now, 605, HDS_OP_WRITE, z45, 64U, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 606, HDS_OP_WRITE, z45 + 64ULL, 64U, 0) == HDS_OK);
    assert(hds_cancel(d, 603, now) == false); /* Original slot already retired! */
    assert(hds_submit_ex(d, now, 607, HDS_OP_FLUSH, 0, 0, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_status_t st604 = HDS_OK, st605 = HDS_ERR_INVALID_FIELD, st606 = HDS_ERR_INVALID_FIELD, st607 = HDS_ERR_INVALID_FIELD;
    assert(find_cb(&log, 604, &st604, NULL) && st604 == HDS_ERR_UNALIGNED_WP);
    assert(find_cb(&log, 605, &st605, NULL) && st605 == HDS_OK);
    assert(find_cb(&log, 606, &st606, NULL) && st606 == HDS_OK);
    assert(find_cb(&log, 607, &st607, NULL) && st607 == HDS_OK);
    assert(hds_report_zones(d, z45, 0, &zd45, 1, NULL) == 1U && zd45.wp_lba == z45 + 128ULL);
    hds_submit(d, now, 608, HDS_OP_ZONE_RESET, z45, 0, 0);
    now = hds_quiesce(d, now);

    /* Fill z45 reservation to capacity in WCE without flushing: media snapshot must NOT claim FULL at cap! */
    for (uint32_t c = 0; c < 16U; c++) {
        uint64_t off = (uint64_t)c * 32768ULL;
        assert(hds_submit_ex(d, now, 610 + c, HDS_OP_WRITE, z45 + off, 32768U,
                             (c == 15U) ? HDS_REQ_DEFER_PAYLOAD : 0U) == HDS_OK);
    }
    hds_drain_cbs(d);
    assert(hds_report_zones(d, z45, 0, &zd45, 1, NULL) == 1U && zd45.cond == HDS_ZC_FULL);
    assert(hds_save_state(d, tmp_zmeta) == 0);
    d_reload = hds_create(&p, on_cb, &log);
    assert(d_reload && hds_load_state(d_reload, tmp_zmeta) == 0);
    assert(hds_report_zones(d_reload, z45, 0, &zd45, 1, NULL) == 1U);
    assert(zd45.cond != HDS_ZC_FULL && zd45.wp_lba < z45 + p.zone_sectors);
    hds_destroy(d_reload);
    /* Now commit last chunk & quiesce/flush -> snapshot MUST be FULL at cap! */
    hds_commit_write_payload(d, z45 + 15ULL * 32768ULL, 32768U, 625);
    now = hds_quiesce(d, now);
    assert(hds_save_state(d, tmp_zmeta) == 0);
    d_reload = hds_create(&p, on_cb, &log);
    assert(d_reload && hds_load_state(d_reload, tmp_zmeta) == 0);
    assert(hds_report_zones(d_reload, z45, 0, &zd45, 1, NULL) == 1U);
    assert(zd45.cond == HDS_ZC_FULL && zd45.wp_lba == z45 + p.zone_sectors);
    hds_destroy(d_reload);
    unlink(tmp_zmeta);

    printf("6. Testing Continuous CONV Write Stream Extent Retirement...\n");
    now = hds_quiesce(d, now);
    hds_reset_stats(d);
    /* Write 96 MiB at 64 MiB/s (256 sectors = 128 KiB every 2 ms) into CONV Zone 0..1 */
    for (uint32_t i = 0; i < 768U; i++) {
        assert(hds_submit_ex(d, now, 7000 + i, HDS_OP_WRITE, (uint64_t)i * 256ULL, 256U, 0) == HDS_OK);
        hds_drain_cbs(d);
        now += 2000000ULL;
        hds_advance(d, now);
    }
    now = hds_quiesce(d, now);
    hds_stats_t st_h4;
    hds_tstats_t ts_h4;
    hds_get_stats(d, &st_h4);
    hds_get_tstats(d, &ts_h4);
    double dst_xfer_mib = (ts_h4.dst_xfer_ns / 1e9) * 147.8; /* PMR OD write BW ~147.8 MiB/s */
    printf("   96 MiB CONV stream: dirty_peak=%.2f MiB (cap=%.1f MiB), est_destaged=%.2f MiB\n",
           st_h4.dirty_bytes_peak / 1048576.0, p.wce_cap_mib, dst_xfer_mib);
    assert(st_h4.dirty_bytes_current == 0ULL);
    assert(st_h4.dirty_bytes_peak < (uint64_t)(p.wce_cap_mib * 0.90 * 1048576.0));
    assert(dst_xfer_mib >= 92.0 && dst_xfer_mib <= 102.0); /* Retired once, never re-transferred! */

    printf("7. Testing ZONE RESET Racing In-Flight Sync FUA Write & OPEN ALL Limit...\n");
    uint64_t z50 = 50ULL * p.zone_sectors;
    hds_submit(d, now, 8000, HDS_OP_ZONE_RESET, z50, 0, 0);
    now = hds_quiesce(d, now);
    /* Submit sync FUA write to z50, then reset z50 100 us later while FUA pass is mid-seek! */
    assert(hds_submit_ex(d, now, 8001, HDS_OP_WRITE, z50, 64U, HDS_REQ_FUA) == HDS_OK);
    hds_drain_cbs(d);
    now += 100000ULL;
    hds_advance(d, now);
    assert(hds_submit_ex(d, now, 8002, HDS_OP_ZONE_RESET, z50, 0, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_zone_desc_t zd50;
    assert(hds_report_zones(d, z50, 0, &zd50, 1, NULL) == 1U);
    assert(zd50.cond == HDS_ZC_EMPTY && zd50.wp_lba == z50);

    /* Test OPEN ALL with 32 EXP_OPEN + 96 IMP_OPEN + 32 CLOSED = 160 (> max_open_zones = 128) */
    hds_submit(d, now, 8010, HDS_OP_ZONE_RESET_ALL, 0, 0, HDS_REQ_ALL);
    now = hds_quiesce(d, now);
    for (uint32_t k = 0; k < 64U; k++) {
        uint64_t zk = (uint64_t)(16U + k) * p.zone_sectors;
        hds_submit(d, now, 8100 + k, HDS_OP_WRITE, zk, 8U, 0);
        if (k < 32U) hds_submit(d, now, 8200 + k, HDS_OP_ZONE_CLOSE, zk, 0, 0);
        else         hds_submit(d, now, 8200 + k, HDS_OP_ZONE_OPEN, zk, 0, 0);
    }
    for (uint32_t k = 64U; k < 160U; k++) {
        uint64_t zk = (uint64_t)(16U + k) * p.zone_sectors;
        hds_submit(d, now, 8100 + k, HDS_OP_WRITE, zk, 8U, 0);
    }
    now = hds_quiesce(d, now);
    /* Now: 32 CLOSED + 32 EXP_OPEN + 96 IMP_OPEN (total open = 128). Issue OPEN ALL! */
    assert(hds_submit_ex(d, now, 8500, HDS_OP_ZONE_OPEN, 0, 0, HDS_REQ_ALL) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    uint64_t n_exp = 0, n_imp = 0;
    hds_report_zones(d, 0, 0x03, NULL, 0, &n_exp);
    hds_report_zones(d, 0, 0x02, NULL, 0, &n_imp);
    printf("   After OPEN ALL (from 32 EXP + 96 IMP + 32 CLOSED): exp_open=%" PRIu64 ", imp_open=%" PRIu64 " (total=%" PRIu64 " <= %u)\n",
           n_exp, n_imp, n_exp + n_imp, p.max_open_zones);
    assert(n_exp == 64ULL && n_imp == 64ULL && n_exp + n_imp == 128ULL);

    printf("8. Testing ZBC & Cancellation Edge-Case Matrix...\n");
    /* 8a. DEFER_PAYLOAD write + ZONE_RESET + commit + FLUSH */
    uint64_t z60 = 60ULL * p.zone_sectors;
    hds_submit(d, now, 8900, HDS_OP_ZONE_RESET, z60, 0, 0);
    now = hds_quiesce(d, now);
    log.count = 0;
    assert(hds_submit_ex(d, now, 8901, HDS_OP_WRITE, z60, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    assert(hds_submit_ex(d, now, 8902, HDS_OP_ZONE_RESET, z60, 0, 0) == HDS_OK);
    hds_commit_write_payload(d, z60, 64U, 8901);
    assert(hds_submit_ex(d, now, 8903, HDS_OP_FLUSH, 0, 0, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_status_t st8901 = HDS_ERR_INVALID_FIELD, st8903 = HDS_ERR_INVALID_FIELD;
    assert(find_cb(&log, 8901, &st8901, NULL) && st8901 == HDS_OK);
    assert(find_cb(&log, 8903, &st8903, NULL) && st8903 == HDS_OK);
    hds_zone_desc_t zd60;
    assert(hds_report_zones(d, z60, 0, &zd60, 1, NULL) == 1U);
    assert(zd60.cond == HDS_ZC_EMPTY && zd60.wp_lba == z60 && hds_read_valid_sectors(d, z60, 64U) == 0U);

    /* 8b. Pre-reset + post-reset sync writes in same zone must NOT combine */
    log.count = 0;
    assert(hds_submit_ex(d, now, 8910, HDS_OP_WRITE, z60, 64U, HDS_REQ_DEFER_PAYLOAD | HDS_REQ_FUA) == HDS_OK);
    assert(hds_submit_ex(d, now, 8911, HDS_OP_ZONE_RESET, z60, 0, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 8912, HDS_OP_WRITE, z60, 64U, HDS_REQ_DEFER_PAYLOAD | HDS_REQ_FUA) == HDS_OK);
    hds_commit_write_payload(d, z60, 64U, 8910);
    hds_commit_write_payload(d, z60, 64U, 8912);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_status_t st8910 = HDS_ERR_INVALID_FIELD, st8912 = HDS_ERR_INVALID_FIELD;
    assert(find_cb(&log, 8910, &st8910, NULL) && st8910 == HDS_OK);
    assert(find_cb(&log, 8912, &st8912, NULL) && st8912 == HDS_OK);
    assert(hds_report_zones(d, z60, 0, &zd60, 1, NULL) == 1U);
    assert(zd60.wp_lba == z60 + 64ULL && hds_read_valid_sectors(d, z60, 64U) == 64U);

    /* 8c. Cancel a payload_ready write waiting on full WCE without stranding tail */
    uint64_t z61 = 61ULL * p.zone_sectors;
    uint64_t z62 = 62ULL * p.zone_sectors;
    hds_submit(d, now, 8920, HDS_OP_ZONE_RESET, z61, 0, 0);
    hds_submit(d, now, 8921, HDS_OP_ZONE_RESET, z62, 0, 0);
    now = hds_quiesce(d, now);
    /* Fill WCE (104 MiB = 212992 sectors) in z61 using seven 16 MiB (32768-sec) writes */
    for (uint32_t c = 0; c < 7U; c++) {
        assert(hds_submit_ex(d, now, 8922 + c, HDS_OP_WRITE, z61 + (uint64_t)c * 32768ULL, 32768U, 0) == HDS_OK);
    }
    log.count = 0;
    /* Submit W1 [0..64), W_mid [64..128), W_tail [128..192) to z62 while WCE is full -> waiting_wce_space! */
    assert(hds_submit_ex(d, now, 8930, HDS_OP_WRITE, z62,         64U, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 8931, HDS_OP_WRITE, z62 + 64ULL, 64U, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 8932, HDS_OP_WRITE, z62 + 128ULL, 64U, 0) == HDS_OK);
    /* Cancel committed W_mid (8931): callback suppressed, but W_tail (8932) & FLUSH MUST NOT hang! */
    assert(hds_cancel(d, 8931, now) == true);
    assert(hds_submit_ex(d, now, 8933, HDS_OP_FLUSH, 0, 0, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    assert(!find_cb(&log, 8931, NULL, NULL)); /* Host callback suppressed! */
    hds_status_t st8932 = HDS_ERR_INVALID_FIELD, st8933 = HDS_ERR_INVALID_FIELD;
    assert(find_cb(&log, 8932, &st8932, NULL) && st8932 == HDS_OK);
    assert(find_cb(&log, 8933, &st8933, NULL) && st8933 == HDS_OK);
    hds_zone_desc_t zd62;
    assert(hds_report_zones(d, z62, 0, &zd62, 1, NULL) == 1U);
    assert(zd62.wp_lba == z62 + 192ULL && hds_read_valid_sectors(d, z62, 192U) == 192U);

    /* 8d. FINISH + uncommitted cancel & mixed deferred/non-deferred */
    uint64_t z63 = 63ULL * p.zone_sectors;
    hds_submit(d, now, 8940, HDS_OP_ZONE_RESET, z63, 0, 0);
    now = hds_quiesce(d, now);
    log.count = 0;
    assert(hds_submit_ex(d, now, 8941, HDS_OP_WRITE, z63, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    assert(hds_submit_ex(d, now, 8942, HDS_OP_ZONE_FINISH, z63, 0, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 8943, HDS_OP_ZONE_FINISH, z63, 0, 0) == HDS_OK);
    /* Cancel duplicate FINISH 8943 -> 8942 must still own explicit_finish_pending! */
    assert(hds_cancel(d, 8943, now) == true);
    /* Cancel uncommitted W1 (8941) -> valid_end MUST remain 0, and FINISH 8942 completes FULL with 0 valid! */
    assert(hds_cancel(d, 8941, now) == true);
    now = hds_quiesce(d, now);
    assert(!find_cb(&log, 8943, NULL, NULL));
    hds_status_t st8942 = HDS_ERR_INVALID_FIELD;
    assert(find_cb(&log, 8942, &st8942, NULL) && st8942 == HDS_OK);
    hds_zone_desc_t zd63;
    assert(hds_report_zones(d, z63, 0, &zd63, 1, NULL) == 1U);
    assert(zd63.cond == HDS_ZC_FULL && zd63.wp_lba == z63 + p.zone_sectors);
    assert(hds_read_valid_sectors(d, z63, 64U) == 0U);

    /* 8e. Cancel uncommitted W1 THEN cancel last FINISH owner while busy */
    uint64_t z63b = 65ULL * p.zone_sectors;
    hds_submit(d, now, 8944, HDS_OP_ZONE_RESET, z63b, 0, 0);
    now = hds_quiesce(d, now);
    /* Start a foreground sync FUA read on Zone 0 so d->cur_op.busy == true keeps FINISH pending! */
    assert(hds_submit_ex(d, now, 8945, HDS_OP_READ, 0ULL, 64U, HDS_REQ_FUA) == HDS_OK);
    /* Let the read finish decoding so it is on the actuator before the writes arrive. */
    now += (hds_ns_t)(p.read_decode_us * 1000.0) + 1000ULL;
    hds_advance(d, now);
    assert(hds_submit_ex(d, now, 8946, HDS_OP_WRITE, z63b, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    assert(hds_submit_ex(d, now, 8947, HDS_OP_ZONE_FINISH, z63b, 0, 0) == HDS_OK);
    /* Abort uncommitted write 8946 FIRST, THEN cancel the last FINISH owner 8947 while cur_op.busy! */
    assert(hds_cancel(d, 8946, now) == true);
    assert(hds_cancel(d, 8947, now) == true);
    now = hds_quiesce(d, now);
    hds_zone_desc_t zd63b;
    assert(hds_report_zones(d, z63b, 0, &zd63b, 1, NULL) == 1U);
    assert(zd63b.cond == HDS_ZC_EMPTY && zd63b.wp_lba == z63b);
    /* Verify a subsequent cached write at z63b admits to WCE & flushes without hanging! */
    log.count = 0;
    assert(hds_submit_ex(d, now, 8948, HDS_OP_WRITE, z63b, 64U, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 8949, HDS_OP_FLUSH, 0, 0, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_status_t st8948 = HDS_ERR_INVALID_FIELD, st8949 = HDS_ERR_INVALID_FIELD;
    assert(find_cb(&log, 8948, &st8948, NULL) && st8948 == HDS_OK);
    assert(find_cb(&log, 8949, &st8949, NULL) && st8949 == HDS_OK);
    assert(hds_report_zones(d, z63b, 0, &zd63b, 1, NULL) == 1U && zd63b.wp_lba == z63b + 64ULL);

    /* Mixed deferred W1 + non-deferred W2 + slotless cancel + crash-safe initial & dual-slot zmeta recovery */
    uint64_t z64 = 64ULL * p.zone_sectors;
    hds_submit(d, now, 8950, HDS_OP_ZONE_RESET, z64, 0, 0);
    now = hds_quiesce(d, now);
    log.count = 0;
    assert(hds_submit_ex(d, now, 8951, HDS_OP_WRITE, z64, 64U, HDS_REQ_DEFER_PAYLOAD) == HDS_OK);
    assert(hds_submit_ex(d, now, 8952, HDS_OP_WRITE, z64 + 64ULL, 64U, 0) == HDS_OK);
    assert(hds_read_valid_sectors(d, z64, 128U) == 0U); /* Gap at [0..64) blocks [64..128) visibility! */
    hds_commit_write_payload(d, z64, 64U, 8951);
    assert(hds_read_valid_sectors(d, z64, 128U) == 128U); /* Contiguous [0..128) now visible! */
    assert(hds_submit_ex(d, now, 8953, HDS_OP_ZONE_REPORT, 0, 0, 0) == HDS_OK);
    assert(hds_cancel(d, 8953, now) == true);
    now = hds_quiesce(d, now);
    assert(!find_cb(&log, 8953, NULL, NULL));

    /* Crash-safe initial creation (.init.*), stale .tmp.* cleanup, & dual-slot torn-write recovery */
    const char *torn_zmeta = "/tmp/hddsim_selftest_dual.zmeta";
    const char *stale_tmp  = "/tmp/hddsim_selftest_dual.zmeta.tmp.stale1";
    const char *stale_init = "/tmp/hddsim_selftest_dual.zmeta.init.crash0";
    unlink(torn_zmeta);
    FILE *tf = fopen(stale_tmp, "wb");
    assert(tf != NULL);
    fwrite("stale", 1, 5, tf);
    fclose(tf);
    FILE *ifp = fopen(stale_init, "wb");
    assert(ifp != NULL);
    fwrite("\x00\x00\x00\x00", 1, 4, ifp);
    fclose(ifp);
    /* Simulate crash during first-ever creation before atomic rename: ENOENT + orphan .init.* -> fresh boot OK! */
    hds_disk_t *d_pre = hds_create(&p, on_cb, &log);
    assert(d_pre && hds_load_state(d_pre, torn_zmeta) == 0);
    assert(access(stale_tmp, F_OK) != 0 && access(stale_init, F_OK) != 0);
    hds_destroy(d_pre);

    int persist_fd = -1;
    hds_state_snapshot_t sn0 = {0};
    assert(hds_capture_snapshot(d, false, &sn0) == 0);
    assert(hds_write_snapshot_slot(&sn0, torn_zmeta, &persist_fd, 1ULL, 0U) == 0); /* Atomic initial Slot 0! */
    assert(persist_fd >= 0);
    hds_free_snapshot(&sn0);
    hds_disk_t *d_init_chk = hds_create(&p, on_cb, &log);
    uint64_t lseq = 0; uint32_t lslot = 9;
    assert(d_init_chk && hds_load_state_ex(d_init_chk, torn_zmeta, &lseq, &lslot) == 0);
    assert(lseq == 1ULL && lslot == 0U);
    hds_destroy(d_init_chk);

    assert(hds_submit_ex(d, now, 8954, HDS_OP_WRITE, z64 + 128ULL, 64U, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_state_snapshot_t sn1 = {0};
    assert(hds_capture_snapshot(d, false, &sn1) == 0);
    assert(hds_write_snapshot_slot(&sn1, torn_zmeta, &persist_fd, 2ULL, 1U) == 0); /* In-place Slot 1: seq=2, +192s */
    hds_free_snapshot(&sn1);
    close(persist_fd);
    /* Corrupt Slot 1 header/payload to simulate power loss mid-write to Slot 1! */
    FILE *cf = fopen(torn_zmeta, "r+b");
    assert(cf != NULL);
    fseek(cf, 0, SEEK_END);
    long fsz = ftell(cf);
    assert(fsz >= 16384L);
    fseek(cf, fsz / 2 + 64, SEEK_SET);
    fwrite("\xff\xff\xff\xff\xff\xff\xff\xff", 1, 8, cf);
    fclose(cf);
    hds_disk_t *d_torn = hds_create(&p, on_cb, &log);
    assert(d_torn && hds_load_state(d_torn, torn_zmeta) == 0);
    hds_zone_desc_t zd64_rec;
    assert(hds_report_zones(d_torn, z64, 0, &zd64_rec, 1, NULL) == 1U);
    assert(zd64_rec.wp_lba == z64 + 128ULL); /* Recovered intact Slot 0 (seq=1)! */
    hds_destroy(d_torn);
    unlink(torn_zmeta);

    /* Public hds_save_state() multi-slot rotation & short/corrupt-file safety */
    const char *scan_zmeta = "/tmp/hddsim_selftest_scan.zmeta";
    unlink(scan_zmeta);
    for (int sv = 1; sv <= 6; sv++) {
        assert(hds_save_state(d, scan_zmeta) == 0);
    }
    /* After 6 public saves, Slot 0 holds seq=5 and Slot 1 holds seq=6 (WP == z64 + 192) */
    hds_disk_t *d_sc6 = hds_create(&p, on_cb, &log);
    uint64_t sc_seq = 0; uint32_t sc_slot = 9;
    assert(d_sc6 && hds_load_state_ex(d_sc6, scan_zmeta, &sc_seq, &sc_slot) == 0);
    assert(sc_seq == 6ULL && sc_slot == 1U);
    assert(hds_report_zones(d_sc6, z64, 0, &zd64_rec, 1, NULL) == 1U && zd64_rec.wp_lba == z64 + 192ULL);
    hds_destroy(d_sc6);

    FILE *sf_pre = fopen(scan_zmeta, "rb");
    assert(sf_pre != NULL);
    fseek(sf_pre, 0, SEEK_END);
    long scan_sz = ftell(sf_pre);
    assert(scan_sz >= 16384L);
    fclose(sf_pre);

    /* Advance durable WP to z64 + 256 and save cleanly -> must advance to seq=7 in Slot 0! */
    assert(hds_submit_ex(d, now, 8955, HDS_OP_WRITE, z64 + 192ULL, 64U, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    assert(hds_save_state(d, scan_zmeta) == 0);
    hds_disk_t *d_sc7 = hds_create(&p, on_cb, &log);
    assert(d_sc7 && hds_load_state_ex(d_sc7, scan_zmeta, &sc_seq, &sc_slot) == 0);
    assert(sc_seq == 7ULL && sc_slot == 0U);
    assert(hds_report_zones(d_sc7, z64, 0, &zd64_rec, 1, NULL) == 1U && zd64_rec.wp_lba == z64 + 256ULL);
    hds_destroy(d_sc7);

    /* Truncated/short existing sidecar must fail save (-1) AND leave truncated file byte-identical! */
    assert(truncate(scan_zmeta, 4096) == 0);
    uint8_t trunc_pre[4096], trunc_post[4096];
    FILE *tf_pre = fopen(scan_zmeta, "rb");
    assert(tf_pre != NULL && fread(trunc_pre, 1, 4096, tf_pre) == 4096);
    fclose(tf_pre);
    assert(hds_save_state(d, scan_zmeta) == -1);
    FILE *tf_post = fopen(scan_zmeta, "rb");
    assert(tf_post != NULL && fread(trunc_post, 1, 4096, tf_post) == 4096);
    fclose(tf_post);
    assert(memcmp(trunc_pre, trunc_post, 4096) == 0);
    unlink(scan_zmeta);

    /* Single-valid-slot recovery save + near-UINT64_MAX boundary exhaustion */
    const char *max_zmeta = "/tmp/hddsim_selftest_u64max.zmeta";
    unlink(max_zmeta);
    hds_state_snapshot_t sn_max = {0};
    assert(hds_capture_snapshot(d, false, &sn_max) == 0); /* WP == z64 + 256 */
    assert(hds_write_snapshot_slot(&sn_max, max_zmeta, NULL, UINT64_MAX - 1ULL, 0U) == 0);
    hds_free_snapshot(&sn_max);
    /* Corrupt Slot 1 so ONLY Slot 0 (seq == UINT64_MAX - 1) is valid! */
    FILE *mf = fopen(max_zmeta, "r+b");
    assert(mf != NULL);
    fseek(mf, (long)scan_sz / 2L, SEEK_SET);
    fwrite("\xde\xad\xbe\xef", 1, 4, mf);
    fclose(mf);

    /* Advance durable WP to z64 + 320; last representable public save (UINT64_MAX in Slot 1) MUST succeed! */
    assert(hds_submit_ex(d, now, 89550, HDS_OP_WRITE, z64 + 256ULL, 64U, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    assert(hds_save_state(d, max_zmeta) == 0);
    hds_disk_t *d_umax = hds_create(&p, on_cb, &log);
    assert(d_umax && hds_load_state_ex(d_umax, max_zmeta, &sc_seq, &sc_slot) == 0);
    assert(sc_seq == UINT64_MAX && sc_slot == 1U);
    assert(hds_report_zones(d_umax, z64, 0, &zd64_rec, 1, NULL) == 1U && zd64_rec.wp_lba == z64 + 320ULL);
    hds_destroy(d_umax);

    /* Advance WP to z64 + 384; next public save at UINT64_MAX MUST fail (-1) without clobbering! */
    assert(hds_submit_ex(d, now, 89551, HDS_OP_WRITE, z64 + 320ULL, 64U, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    assert(hds_save_state(d, max_zmeta) == -1);
    hds_disk_t *d_umax2 = hds_create(&p, on_cb, &log);
    assert(d_umax2 && hds_load_state_ex(d_umax2, max_zmeta, &sc_seq, &sc_slot) == 0);
    assert(sc_seq == UINT64_MAX && sc_slot == 1U);
    assert(hds_report_zones(d_umax2, z64, 0, &zd64_rec, 1, NULL) == 1U && zd64_rec.wp_lba == z64 + 320ULL);
    hds_destroy(d_umax2);
    unlink(max_zmeta);

    printf("9. Testing Written-Media Mid-Seek Epoch Partition & Conservation...\n");
    /* Explicitly reset BOTH z_od (Zone 16) and z_id (Zone 254), then populate valid media and assert HDS_OK! */
    assert(hds_submit_ex(d, now, 8956, HDS_OP_ZONE_RESET, (uint64_t)z_od * p.zone_sectors, 0, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 8957, HDS_OP_ZONE_RESET, (uint64_t)z_id * p.zone_sectors, 0, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    log.count = 0;
    assert(hds_submit_ex(d, now, 8958, HDS_OP_WRITE, (uint64_t)z_od * p.zone_sectors, 256U, 0) == HDS_OK);
    assert(hds_submit_ex(d, now, 8959, HDS_OP_WRITE, (uint64_t)z_id * p.zone_sectors, 256U, 0) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_status_t st8958 = HDS_ERR_INVALID_FIELD, st8959 = HDS_ERR_INVALID_FIELD;
    assert(find_cb(&log, 8958, &st8958, NULL) && st8958 == HDS_OK);
    assert(find_cb(&log, 8959, &st8959, NULL) && st8959 == HDS_OK);

    /* 9a. Uninterrupted reference full-stroke OD->ID FUA read at exact revolution boundary */
    hds_submit(d, now, 8960, HDS_OP_READ, (uint64_t)z_od * p.zone_sectors, 64U, HDS_REQ_FUA);
    now = hds_quiesce(d, now);
    now = ((now / HDS_T_REV_NS) + 2ULL) * HDS_T_REV_NS;
    hds_advance(d, now);
    hds_reset_stats(d);
    assert(hds_submit_ex(d, now, 8961, HDS_OP_READ, (uint64_t)z_id * p.zone_sectors, 64U, HDS_REQ_FUA) == HDS_OK);
    hds_drain_cbs(d);
    now = hds_quiesce(d, now);
    hds_tstats_t ts_ref;
    hds_get_tstats(d, &ts_ref);
    assert(ts_ref.media_busy_ns > 12000000ULL); /* Real ~15-20 ms full-stroke seek+rot+xfer! */

    /* Now repeat from exact same head & spindle phase, partitioning 3.0 ms mid-seek! */
    hds_submit(d, now, 8962, HDS_OP_READ, (uint64_t)z_od * p.zone_sectors, 64U, HDS_REQ_FUA);
    now = hds_quiesce(d, now);
    now = ((now / HDS_T_REV_NS) + 2ULL) * HDS_T_REV_NS;
    hds_advance(d, now);
    hds_reset_stats(d);
    assert(hds_submit_ex(d, now, 8963, HDS_OP_READ, (uint64_t)z_id * p.zone_sectors, 64U, HDS_REQ_FUA) == HDS_OK);
    hds_drain_cbs(d);
    /* 3.0 ms into the active full-stroke OD->ID seek, which starts once the read is decoded */
    now += (hds_ns_t)(p.read_decode_us * 1000.0) + 3000000ULL;
    hds_advance(d, now);

    hds_tstats_t ts_before;
    hds_get_tstats_at(d, now, &ts_before);
    uint64_t sum_before = ts_before.rearm_ns + ts_before.seek_ns + ts_before.rot_ns +
                          ts_before.media_rd_ns + ts_before.media_wr_ns +
                          ts_before.dst_seek_ns + ts_before.dst_rot_ns + ts_before.dst_xfer_ns;
    assert(ts_before.media_busy_ns == 3000000ULL); /* Unelapsed future legs subtracted! */
    assert(ts_before.media_busy_ns == sum_before);

    hds_reset_stats(d);
    now = hds_quiesce(d, now);
    hds_tstats_t ts_mid_stat;
    hds_get_tstats(d, &ts_mid_stat);
    uint64_t sum_mid_stat = ts_mid_stat.rearm_ns + ts_mid_stat.seek_ns + ts_mid_stat.rot_ns +
                            ts_mid_stat.media_rd_ns + ts_mid_stat.media_wr_ns +
                            ts_mid_stat.dst_seek_ns + ts_mid_stat.dst_rot_ns + ts_mid_stat.dst_xfer_ns;
    printf("   Mid-seek partition: before=%.3f ms + after=%.3f ms == %.3f ms (ref=%.3f ms)\n",
           ts_before.media_busy_ns / 1e6, ts_mid_stat.media_busy_ns / 1e6,
           (ts_before.media_busy_ns + ts_mid_stat.media_busy_ns) / 1e6, ts_ref.media_busy_ns / 1e6);
    assert(ts_mid_stat.media_busy_ns > 9000000ULL);
    assert(ts_mid_stat.media_busy_ns == sum_mid_stat);
    assert(ts_before.media_busy_ns + ts_mid_stat.media_busy_ns == ts_ref.media_busy_ns);
    assert(hds_get_busy_overlap_ns(d) == 0ULL);

    /* 9b. Mid-seek hds_reset_controller refund on valid written media */
    now = ((now / HDS_T_REV_NS) + 2ULL) * HDS_T_REV_NS;
    hds_advance(d, now);
    hds_reset_stats(d);
    assert(hds_submit_ex(d, now, 8964, HDS_OP_READ, (uint64_t)z_od * p.zone_sectors, 64U, HDS_REQ_FUA) == HDS_OK);
    hds_drain_cbs(d);
    now += (hds_ns_t)(p.read_decode_us * 1000.0) + 3000000ULL;
    hds_reset_controller(d, now);
    hds_tstats_t ts_mid_rst;
    hds_get_tstats(d, &ts_mid_rst);
    uint64_t sum_mid_rst = ts_mid_rst.rearm_ns + ts_mid_rst.seek_ns + ts_mid_rst.rot_ns +
                           ts_mid_rst.media_rd_ns + ts_mid_rst.media_wr_ns +
                           ts_mid_rst.dst_seek_ns + ts_mid_rst.dst_rot_ns + ts_mid_rst.dst_xfer_ns;
    assert(ts_mid_rst.media_busy_ns == 3000000ULL);
    assert(ts_mid_rst.media_busy_ns == sum_mid_rst);
    assert(hds_get_busy_overlap_ns(d) == 0ULL);

    printf("10. Testing Non-Overlap Invariant & Paced vs Event-Jump Trace Equivalence...\n");
    assert(hds_get_busy_overlap_ns(d) == 0ULL);
    hds_tstats_t ts;
    hds_get_tstats(d, &ts);
    uint64_t sum_parts = ts.rearm_ns + ts.seek_ns + ts.rot_ns + ts.media_rd_ns + ts.media_wr_ns +
                         ts.dst_seek_ns + ts.dst_rot_ns + ts.dst_xfer_ns;
    assert(ts.media_busy_ns == sum_parts);
    hds_destroy(d);

    hds_tstats_t ts_paced = {0}, ts_jump = {0};
    hds_ns_t mk_paced = 0, mk_jump = 0;
    run_timestamped_trace(true, &ts_paced, &mk_paced);
    run_timestamped_trace(false, &ts_jump, &mk_jump);
    printf("   Timestamped 120-op trace: paced(busy=%.3f ms, makespan=%.3f ms) vs jump(busy=%.3f ms, makespan=%.3f ms)\n",
           ts_paced.media_busy_ns / 1e6, mk_paced / 1e6,
           ts_jump.media_busy_ns / 1e6, mk_jump / 1e6);
    assert(ts_paced.media_busy_ns == ts_jump.media_busy_ns);
    assert(ts_paced.seek_ns == ts_jump.seek_ns);
    assert(ts_paced.rot_ns == ts_jump.rot_ns);
    assert(ts_paced.dst_xfer_ns == ts_jump.dst_xfer_ns);
    assert(mk_paced == mk_jump);

    printf("11. Testing Optional Per-Head BPI Serpentine & Dirty-Flush Precision Mode...\n");
    hds_params_t hp;
    hds_default_params(&hp, HDS_REF_TOTAL_ZONES, HDS_REF_PMR_ZONES);
    assert(hp.head_profile == false);
    hp.head_profile = true;
    hds_disk_t *dh = hds_create(&hp, on_cb, &log);
    assert(dh != NULL);
    hds_ns_t th = 1000000ULL;

    /* Verify Zone 15000 (~178 MiB/s weak head) vs Zone 17500 (~212 MiB/s strong head) sawtooth */
    uint32_t chk_zones[2] = {15000U, 17500U};
    double chk_bw[2] = {0.0, 0.0};
    for (int k = 0; k < 2; k++) {
        uint64_t zb = (uint64_t)chk_zones[k] * hp.zone_sectors;
        for (uint32_t c = 0; c < 32U; c++) {
            hds_submit(dh, th, 1, HDS_OP_WRITE, zb + (uint64_t)c * 2048ULL, 2048U, 0);
            th = hds_quiesce(dh, th);
        }
        log.count = 0;
        hds_submit(dh, th, 2, HDS_OP_READ, zb, 8U, 0);
        while (log.count == 0) { th = hds_next_event(dh); hds_advance(dh, th); }
        hds_ns_t tr0 = th;
        for (uint32_t c = 0; c < 32U; c++) {
            log.count = 0;
            hds_submit(dh, th, 10 + c, HDS_OP_READ, zb + (uint64_t)c * 2048ULL, 2048U, 0);
            while (log.count == 0) { th = hds_next_event(dh); hds_advance(dh, th); }
            th += 5000ULL;
        }
        chk_bw[k] = 32.0 / ((th - tr0) / 1e9);
    }
    printf("   head_profile=on Read BW: Zone 15000 = %.2f MiB/s, Zone 17500 = %.2f MiB/s\n",
           chk_bw[0], chk_bw[1]);
    assert(chk_bw[0] > 170.0 && chk_bw[0] < 186.0);
    assert(chk_bw[1] > 204.0 && chk_bw[1] < 220.0);
    assert(chk_bw[1] > chk_bw[0] + 22.0); /* Captures upward sawtooth step! */

    /* Verify dirty FLUSH charges dirty_flush_ovh_us (1350 us) vs clean FLUSH (880 us) */
    th = hds_quiesce(dh, th);
    hds_ns_t t_clean_sub = th;
    log.count = 0;
    hds_submit(dh, th, 901, HDS_OP_FLUSH, 0, 0, 0);
    hds_ns_t t_clean_done = 0;
    th = hds_quiesce(dh, th);
    assert(find_cb(&log, 901, NULL, &t_clean_done));
    assert(t_clean_done - t_clean_sub == 880000ULL);

    hds_ns_t t_dirty_sub = th;
    log.count = 0;
    hds_submit(dh, th, 902, HDS_OP_WRITE, 0ULL, 16U, 0);
    hds_submit(dh, th, 903, HDS_OP_FLUSH, 0, 0, 0);
    hds_ns_t t_dirty_done = 0;
    th = hds_quiesce(dh, th);
    assert(find_cb(&log, 903, NULL, &t_dirty_done));
    assert(t_dirty_done - t_dirty_sub > 1350000ULL);
    assert(hds_get_busy_overlap_ns(dh) == 0ULL);
    hds_destroy(dh);

    printf("ALL 11 LIBHDDSIM SELFTEST SUITES PASSED WITH ZERO OVERLAP!\n");
    return 0;
}

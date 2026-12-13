/* Drive the real libhddsim at full HC620 geometry and emit JSON used by the explainer page. */
#include "hddsim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZS 524288ULL
static int done_n; static hds_ns_t last_done; static int outstanding;
static void cb(void *c, uint64_t id, hds_status_t st, hds_ns_t t, uint64_t o) {
    (void)c; (void)id; (void)o; (void)st; done_n++; outstanding--; last_done = t;
}
static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t xr(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static uint64_t idc = 1;

static hds_ns_t sync_op(hds_disk_t *d, hds_ns_t *now, hds_opc_t op, uint64_t lba, uint32_t n, uint32_t fl) {
    int target = done_n + 1; hds_ns_t t0 = *now; outstanding++;
    hds_submit(d, *now, idc++, op, lba, n, fl);
    while (done_n < target) { hds_ns_t e = hds_next_event(d); if (e == HDS_NEVER) break; *now = e; hds_advance(d, *now); hds_drain_cbs(d); }
    return last_done - t0;
}
static void fill_zone(hds_disk_t *d, hds_ns_t *now, uint32_t z) {
    if (z >= 524) sync_op(d, now, HDS_OP_ZONE_RESET, z * ZS, 0, 0);
    for (int c = 0; c < 256; c++) { sync_op(d, now, HDS_OP_WRITE, z * ZS + c * 2048ULL, 2048, 0); *now += 15000; }
    sync_op(d, now, HDS_OP_FLUSH, 0, 0, 0);
}
static hds_disk_t *mk(int hp) {
    hds_params_t p; hds_default_params(&p, 52156, 524); p.head_profile = hp;
    return hds_create(&p, cb, NULL);
}
static void tdump(FILE *o, const char *name, hds_tstats_t *a, hds_tstats_t *b, double n) {
    fprintf(o, "\"%s\":{\"n\":%.0f,\"seek_ms\":%.4f,\"rot_ms\":%.4f,\"rearm_ms\":%.4f,\"rd_ms\":%.4f,\"wr_ms\":%.4f,\"dst_seek_ms\":%.4f,\"dst_rot_ms\":%.4f,\"dst_xfer_ms\":%.4f,\"link_ms\":%.4f}",
        name, n, (b->seek_ns - a->seek_ns) / 1e6 / n, (b->rot_ns - a->rot_ns) / 1e6 / n, (b->rearm_ns - a->rearm_ns) / 1e6 / n,
        (b->media_rd_ns - a->media_rd_ns) / 1e6 / n, (b->media_wr_ns - a->media_wr_ns) / 1e6 / n,
        (b->dst_seek_ns - a->dst_seek_ns) / 1e6 / n, (b->dst_rot_ns - a->dst_rot_ns) / 1e6 / n,
        (b->dst_xfer_ns - a->dst_xfer_ns) / 1e6 / n, (b->link_ns - a->link_ns) / 1e6 / n);
}

int main(void) {
    FILE *o = stdout;
    static const uint32_t seqz[] = {0,130,260,390,520,523,524,530,1000,2500,2768,5000,5013,7258,7500,9503,10000,11748,12500,13992,15000,
        16237,17500,18482,20000,20727,22500,22972,25000,25217,27461,27500,29706,30000,31951,32500,34196,35000,36441,37500,38686,40000,
        40930,42500,43175,45000,45420,47500,47665,49910,50000,51500,52150,52155};
    const int nseq = sizeof(seqz) / sizeof(seqz[0]);
    fprintf(o, "{\"seq\":{");
    for (int hp = 0; hp < 2; hp++) {
        hds_disk_t *d = mk(hp); hds_ns_t now = 1000000;
        fprintf(o, "%s\"%s\":[", hp ? "," : "", hp ? "head_profile" : "default");
        for (int i = 0; i < nseq; i++) {
            uint32_t z = seqz[i];
            hds_ns_t t0 = now; fill_zone(d, &now, z); double w = 256.0 / ((now - t0) / 1e9);
            now += 50000000; sync_op(d, &now, HDS_OP_READ, z * ZS, 8, 0);
            hds_ns_t r0 = now;
            for (int c = 0; c < 256; c++) { sync_op(d, &now, HDS_OP_READ, z * ZS + c * 2048ULL, 2048, 0); now += 15000; }
            double r = 256.0 / ((now - r0) / 1e9);
            fprintf(o, "%s[%u,%.2f,%.2f]", i ? "," : "", z, r, w);
            now += 50000000;
        }
        fprintf(o, "]");
        hds_destroy(d);
    }
    fprintf(o, "},");

    /* Uncached seek curve: same pattern as experiments/hardware/hc620_uncached_seek_probe.c */
    hds_disk_t *d = mk(getenv("HP") != NULL); hds_ns_t now = 1000000;
    static const uint32_t z24[] = {524,2768,5013,7258,9503,11748,13992,16237,18482,20727,22972,25217,27461,29706,31951,34196,36441,38686,40930,43175,45420,47665,49910,52155};
    static const uint32_t zb[] = {524,530,1000,2500,5000,7500,10000,12500,15000,17500,20000,22500,25000,27500,30000,35000,40000,45000,50000,52150};
    static const uint32_t xp[][2] = {{0,260},{0,523},{260,523},{0,524},{260,524},{523,524},{0,25000},{260,25000},{523,25000},{0,52150},{260,52150},{523,52150},{25000,52150}};
    static const uint32_t pmrz[] = {0, 260, 523};
    for (int i = 0; i < 3; i++) fill_zone(d, &now, pmrz[i]);
    for (int i = 0; i < 20; i++) fill_zone(d, &now, zb[i]);
    for (int i = 0; i < 24; i++) fill_zone(d, &now, z24[i]);
    hds_set_rcd(d, true);
    fprintf(o, "\"seek\":[");
    hds_tstats_t ta, tb;
    for (int i = 0; i < 20 + 13; i++) {
        uint32_t a = i < 20 ? 524 : xp[i - 20][0], b = i < 20 ? zb[i] : xp[i - 20][1];
        double sum = 0; const int N = 600;
        hds_get_tstats(d, &ta);
        for (int k = 0; k < N; k++) {
            uint32_t z = (k & 1) ? b : a;
            now += 20000 + xr() % 40000;
            sum += sync_op(d, &now, HDS_OP_READ, z * ZS + (xr() % 65536ULL) * 8ULL, 8, 0) / 1e6;
        }
        hds_get_tstats(d, &tb);
        fprintf(o, "%s{\"type\":\"%s\",\"za\":%u,\"zb\":%u,\"mean_ms\":%.3f,", i ? "," : "", i < 20 ? "od" : "xray", a, b, sum / N);
        tdump(o, "parts", &ta, &tb, N);
        fprintf(o, "}");
    }
    fprintf(o, "],");

    /* QD sweep, random 4K read over the 20 written SMR zones + full-stroke: shows SPTF */
    fprintf(o, "\"qd\":[");
    static const int qds[] = {1, 2, 4, 8, 16, 32};
    for (int qi = 0; qi < 6; qi++) {
        int qd = qds[qi]; const int N = 4000; int sub = 0; int start = done_n;
        hds_get_tstats(d, &ta); hds_ns_t t0 = now; outstanding = 0;
        while (done_n - start < N) {
            while (outstanding < qd && sub < N) {
                uint32_t z = z24[xr() % 24]; outstanding++; sub++;
                hds_submit(d, now, idc++, HDS_OP_READ, z * ZS + (xr() % 65536ULL) * 8ULL, 8, 0);
            }
            hds_ns_t e = hds_next_event(d); if (e == HDS_NEVER) break; now = e; hds_advance(d, now); hds_drain_cbs(d);
        }
        hds_get_tstats(d, &tb);
        fprintf(o, "%s{\"qd\":%d,\"iops\":%.1f,", qi ? "," : "", qd, N / ((now - t0) / 1e9));
        tdump(o, "parts", &ta, &tb, N);
        fprintf(o, "}");
        now += 100000000;
    }
    fprintf(o, "],");
    hds_set_rcd(d, false);

    /* CMR random 4K writes, steady state like fio (3 s ramp, then a 15 s window):
     * first 8 GiB at QD1 and QD32, the whole 131 GiB CMR area at QD1, and 8 GiB with a flush after every write. */
    fprintf(o, "\"cmr_rw\":[");
    static const struct { const char *name; uint64_t span; int qd, fsync; } W[] = {
        {"wce_qd1", 8ULL << 21, 1, 0}, {"wce_qd32", 8ULL << 21, 32, 0},
        {"wce_full_qd1", 524ULL * ZS, 1, 0}, {"flush_each", 8ULL << 21, 1, 1}};
    for (int mode = 0; mode < 4; mode++) {
        sync_op(d, &now, HDS_OP_FLUSH, 0, 0, 0); now += 2000000000ULL; hds_advance(d, now);
        hds_ns_t m0 = now + 3000000000ULL, m1 = m0 + 15000000000ULL;
        long cnt = 0; int started = 0; outstanding = 0;
        while (now < m1) {
            if (!started && now >= m0) { hds_get_tstats(d, &ta); started = 1; }
            if (W[mode].fsync) {
                sync_op(d, &now, HDS_OP_WRITE, (xr() % (W[mode].span / 8ULL)) * 8ULL, 8, 0); now += 8000;
                if (now >= m0 && now < m1) cnt++;
                sync_op(d, &now, HDS_OP_FLUSH, 0, 0, 0); now += 8000;
            } else {
                while (outstanding < W[mode].qd) {
                    outstanding++;
                    hds_submit(d, now, idc++, HDS_OP_WRITE, (xr() % (W[mode].span / 8ULL)) * 8ULL, 8, 0);
                }
                hds_ns_t e = hds_next_event(d); if (e == HDS_NEVER) break;
                int before = done_n; now = e; hds_advance(d, now); hds_drain_cbs(d);
                if (now >= m0 && now < m1) cnt += done_n - before;
                if (W[mode].qd == 1 && outstanding == 0) now += 8000;
            }
        }
        while (outstanding > 0) { hds_ns_t e = hds_next_event(d); if (e == HDS_NEVER) break; now = e; hds_advance(d, now); hds_drain_cbs(d); }
        hds_get_tstats(d, &tb);
        fprintf(o, "%s{\"mode\":\"%s\",\"iops\":%.1f,", mode ? "," : "", W[mode].name, cnt / 15.0);
        tdump(o, "parts", &ta, &tb, cnt ? (double)cnt : 1.0);
        fprintf(o, "}");
    }
    fprintf(o, "]}\n");
    hds_destroy(d);
    return 0;
}

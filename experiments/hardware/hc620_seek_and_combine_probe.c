#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libaio.h>
#include <linux/blkzoned.h>
#include <linux/fs.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SECTOR_SIZE 512ULL
#define ZONE_SECTORS 524288ULL
#define ZONE_BYTES (ZONE_SECTORS * SECTOR_SIZE)

static volatile int g_wce_disabled = 0;
static volatile int g_nomerges_changed = 0;
static int g_orig_nomerges = 0;

static void set_wce(int enable) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "sdparm --quiet --set=WCE=%d /dev/sdc", enable ? 1 : 0);
    if (system(cmd) == 0) {
        g_wce_disabled = !enable;
    }
}

static void set_nomerges(int val) {
    FILE *f = fopen("/sys/block/sdc/queue/nomerges", "w");
    if (f) {
        fprintf(f, "%d\n", val);
        fclose(f);
        g_nomerges_changed = (val != g_orig_nomerges);
    }
}

static void cleanup_all(void) {
    if (g_wce_disabled) set_wce(1);
    if (g_nomerges_changed) set_nomerges(g_orig_nomerges);
}

static void sig_handler(int sig) {
    (void)sig;
    cleanup_all();
    _exit(1);
}

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return (*s = x);
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static void print_summary(FILE *out, double *arr, int n) {
    double *c = malloc(sizeof(double) * n);
    memcpy(c, arr, sizeof(double) * n);
    qsort(c, n, sizeof(double), cmp_double);
    double sum = 0;
    for (int i = 0; i < n; i++) sum += c[i];
    fprintf(out,
            "{\"mean_us\":%.2f,\"min_us\":%.2f,\"p10_us\":%.2f,\"p50_us\":%.2f,\"p90_us\":%.2f,\"max_us\":%.2f}",
            sum / n, c[0], c[(int)(0.10*(n-1))], c[(int)(0.50*(n-1))], c[(int)(0.90*(n-1))], c[n-1]);
    free(c);
}

static void verify_sdc(void) {
    char buf[128] = {0};
    FILE *f = fopen("/sys/block/sdc/device/model", "r");
    if (!f || !fgets(buf, sizeof(buf), f) || strncmp(buf, "HSH721414ALE6M0", 15) != 0) {
        fprintf(stderr, "SAFETY ABORT: Not HSH721414ALE6M0\n");
        exit(1);
    }
    fclose(f);
    f = fopen("/sys/block/sdc/queue/nomerges", "r");
    if (f) {
        if (fscanf(f, "%d", &g_orig_nomerges) != 1) g_orig_nomerges = 0;
        fclose(f);
    }
}

static int zone_op(int fd, unsigned long op, uint64_t z, uint64_t cnt) {
    struct blk_zone_range r = { .sector = z * ZONE_SECTORS, .nr_sectors = cnt * ZONE_SECTORS };
    return ioctl(fd, op, &r);
}

/* Evict HDD DRAM read-ahead / multi-segment cache by streaming 320 MiB from distant Zone 25000..25001 */
static void evict_read_cache(int fd, uint8_t *bigbuf) {
    /* Zone 25000 was fully written 256 MiB in physics probe, Zone 0 also 256 MiB! Read 160M from Zone 0 + 160M from Zone 25000 */
    for (int c = 0; c < 40; c++) {
        if (pread(fd, bigbuf, 4 * 1024 * 1024, (uint64_t)c * 4 * 1024 * 1024) < 0) break;
    }
    for (int c = 0; c < 40; c++) {
        if (pread(fd, bigbuf, 4 * 1024 * 1024, 25000ULL * ZONE_BYTES + (uint64_t)c * 4 * 1024 * 1024) < 0) break;
    }
}

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "/root/hc620_seek_and_combine.json";
    verify_sdc();
    atexit(cleanup_all);
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    int fd = open("/dev/sdc", O_RDWR | O_DIRECT);
    if (fd < 0) { perror("open"); return 1; }

    uint8_t *bigbuf = NULL;
    if (posix_memalign((void **)&bigbuf, 4096, 4 * 1024 * 1024) != 0) return 1;
    uint64_t rng = 0xABCDEF0123456789ULL;
    for (size_t i = 0; i < (4 * 1024 * 1024) / 8; i++) ((uint64_t *)bigbuf)[i] = xorshift64(&rng);

    FILE *out = fopen(out_path, "w");
    fprintf(out, "{\n");

    /* =========================================================================
     * PART 1A: Radial-Dependent Write Seek Curve (OD vs Mid vs ID at WCE=0)
     * Equal dZ spans >2x more physical cylinders at ID than at OD!
     * ========================================================================= */
    fprintf(stderr, "=== PART 1A: Radial-Dependent Local Write Seek Curve (OD vs Mid vs ID, WCE=0) ===\n");
    set_wce(0);
    set_nomerges(2);

    const uint64_t anchors[] = {700, 26100, 47000};
    const char *anchor_names[] = {"OD_z700", "MID_z26100", "ID_z47000"};
    const uint64_t local_dz[] = {1, 4, 16, 64, 256, 1024, 2048, 4096};
    const int n_ldz = sizeof(local_dz) / sizeof(local_dz[0]);
    double lat_ab[128], lat_ba[128];

    fprintf(out, "  \"radial_local_write_seek_wce0\": [\n");
    int first_rec = 1;
    for (int ai = 0; ai < 3; ai++) {
        uint64_t za = anchors[ai];
        for (int di = 0; di < n_ldz; di++) {
            uint64_t zb = za + local_dz[di];
            zone_op(fd, BLKRESETZONE, za, 1);
            zone_op(fd, BLKRESETZONE, zb, 1);
            uint64_t wpa = za * ZONE_BYTES, wpb = zb * ZONE_BYTES;
            pwrite(fd, bigbuf, 4096, wpa); wpa += 4096;

            int nab = 0, nba = 0;
            for (int i = 0; i < 60; i++) {
                uint64_t off = (i % 2 == 0) ? wpb : wpa;
                if (i % 2 == 0) wpb += 4096; else wpa += 4096;
                uint64_t t0 = now_ns();
                if (pwrite(fd, bigbuf, 4096, off) != 4096) perror("local wseek");
                double us = (now_ns() - t0) / 1000.0;
                if (i % 2 == 0) lat_ab[nab++] = us; /* za -> zb (inward) */
                else lat_ba[nba++] = us;            /* zb -> za (outward) */
            }
            fprintf(out, "    %s{\"anchor\":\"%s\",\"za\":%" PRIu64 ",\"zb\":%" PRIu64 ",\"dz\":%" PRIu64 ",\"inward\":",
                    first_rec ? "" : ",", anchor_names[ai], za, zb, local_dz[di]);
            print_summary(out, lat_ab, nab);
            fprintf(out, ",\"outward\":");
            print_summary(out, lat_ba, nba);
            fprintf(out, "}\n");
            first_rec = 0;

            qsort(lat_ab, nab, sizeof(double), cmp_double);
            fprintf(stderr, "  [%s] dZ=%4" PRIu64 ": inward min=%6.1f us, p50=%7.1f us\n",
                    anchor_names[ai], local_dz[di], lat_ab[0], lat_ab[nab / 2]);
        }
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * PART 1B: Full 9x9 Directional All-Pairs Write-Seek Matrix (WCE=0)
     * Covers PMR (0, 260, 520) and SMR (700, 13000, 26100, 39000, 46000, 52000)
     * ========================================================================= */
    fprintf(stderr, "=== PART 1B: 9x9 All-Pairs Directional Write-Seek Matrix (WCE=0) ===\n");
    const uint64_t m_zones[] = {5, 260, 520, 710, 13000, 26200, 39000, 46000, 52050};
    const int n_mz = sizeof(m_zones) / sizeof(m_zones[0]);

    fprintf(out, "  \"all_pairs_write_seek_wce0\": [\n");
    first_rec = 1;
    for (int i = 0; i < n_mz; i++) {
        for (int j = i + 1; j < n_mz; j++) {
            uint64_t za = m_zones[i], zb = m_zones[j];
            if (za >= 524) zone_op(fd, BLKRESETZONE, za, 1);
            if (zb >= 524) zone_op(fd, BLKRESETZONE, zb, 1);

            uint64_t wpa = za * ZONE_BYTES, wpb = zb * ZONE_BYTES;
            /* For PMR zones, add random 4K offset across 64 MiB so phase isn't locked!
             * Wait: For SMR zones we MUST write at WP, so vary inter-write pause 0..8333 us
             * uniformly so rotational arrival phase IS truly uniform [0, 1) and NOT phase-locked!! */
            pwrite(fd, bigbuf, 4096, wpa); wpa += 4096;
            int nab = 0, nba = 0;
            for (int k = 0; k < 50; k++) {
                /* Uniform random 0..8333 us micro-jitter decouples spindle phase lock! */
                uint64_t jitter_us = xorshift64(&rng) % 8333ULL;
                uint64_t t_wait = now_ns() + jitter_us * 1000ULL;
                while (now_ns() < t_wait) { __asm__ volatile("pause"); }

                uint64_t off;
                if (k % 2 == 0) { off = wpb; wpb += 4096; }
                else { off = wpa; wpa += 4096; }
                uint64_t t0 = now_ns();
                if (pwrite(fd, bigbuf, 4096, off) != 4096) perror("matrix wseek");
                double us = (now_ns() - t0) / 1000.0;
                if (k % 2 == 0) lat_ab[nab++] = us;
                else lat_ba[nba++] = us;
            }
            fprintf(out, "    %s{\"za\":%" PRIu64 ",\"zb\":%" PRIu64 ",\"a_to_b\":",
                    first_rec ? "" : ",", za, zb);
            print_summary(out, lat_ab, nab);
            fprintf(out, ",\"b_to_a\":");
            print_summary(out, lat_ba, nba);
            fprintf(out, "}\n");
            first_rec = 0;

            double sum_ab = 0, sum_ba = 0;
            for (int x = 0; x < nab; x++) sum_ab += lat_ab[x];
            for (int x = 0; x < nba; x++) sum_ba += lat_ba[x];
            fprintf(stderr, "  [WSeek %5" PRIu64 " <-> %5" PRIu64 "] A->B mean=%7.1f us | B->A mean=%7.1f us\n",
                    za, zb, sum_ab / nab, sum_ba / nba);
        }
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * PART 2A: In-Queue Read-Combine & Gap-Bridging (QD=32, nomerges=2, Cold!)
     * Pre-populate Zones 4500..4502 (768 MiB) first with WCE=1 for fast setup!
     * ========================================================================= */
    fprintf(stderr, "=== PART 2A: Hardware NCQ Read-Combine & Gap-Bridging (QD=32, nomerges=2) ===\n");
    set_wce(1);
    zone_op(fd, BLKRESETZONE, 4500, 3);
    for (int z = 4500; z < 4503; z++) {
        for (int c = 0; c < 64; c++) {
            if (pwrite(fd, bigbuf, 4 * 1024 * 1024, (uint64_t)z * ZONE_BYTES + (uint64_t)c * 4 * 1024 * 1024) < 0)
                perror("prep 4500");
        }
    }
    fsync(fd);

    struct { size_t stride_kb; const char *order; } rcomb_cases[] = {
        {4, "forward"}, {4, "reverse"}, {4, "shuffled"},
        {8, "forward"}, {8, "shuffled"},
        {16, "forward"}, {32, "forward"}, {64, "forward"},
        {128, "forward"}, {256, "forward"}, {512, "forward"},
        {1024, "forward"}, {4096, "forward"}, {16384, "forward"}
    };
    int n_rc = sizeof(rcomb_cases) / sizeof(rcomb_cases[0]);
    const int perm32[32] = {
        19, 3, 27, 11, 0, 30, 14, 7, 23, 16, 5, 29, 9, 21, 2, 25,
        12, 18, 31, 6, 15, 24, 1, 20, 8, 28, 13, 4, 22, 17, 26, 10
    };

    fprintf(out, "  \"ncq_read_combine_qd32_nomerges2\": [\n");
    set_nomerges(2);
    for (int ci = 0; ci < n_rc; ci++) {
        size_t stride = rcomb_cases[ci].stride_kb * 1024ULL;
        const char *ord = rcomb_cases[ci].order;
        double batch_tot_us[8], first_us[8];

        for (int trial = 0; trial < 6; trial++) {
            evict_read_cache(fd, bigbuf);
            /* Pick fresh base offset inside 4500..4502 */
            uint64_t base = 4500ULL * ZONE_BYTES + (uint64_t)trial * (32ULL * 1024 * 1024);
            /* Position head consistently 4 zones before 4500 (Zone 4496 -> let's use Zone 530!) */
            pread(fd, bigbuf, 4096, 530ULL * ZONE_BYTES);

            io_context_t ctx = 0;
            io_setup(64, &ctx);
            struct iocb cbs[32], *ptrs[32];
            uint8_t *sbufs[32];
            for (int s = 0; s < 32; s++) {
                posix_memalign((void **)&sbufs[s], 4096, 4096);
                int idx = s;
                if (strcmp(ord, "reverse") == 0) idx = 31 - s;
                else if (strcmp(ord, "shuffled") == 0) idx = perm32[s];
                io_prep_pread(&cbs[s], fd, sbufs[s], 4096, base + (uint64_t)idx * stride);
                ptrs[s] = &cbs[s];
            }
            uint64_t t0 = now_ns();
            io_submit(ctx, 32, ptrs);
            struct io_event evs[32];
            int done = 0;
            uint64_t t_first = 0, t_last = 0;
            while (done < 32) {
                int g = io_getevents(ctx, 1, 32 - done, evs, NULL);
                uint64_t tn = now_ns();
                if (done == 0 && g > 0) t_first = tn;
                done += g;
                if (done == 32) t_last = tn;
            }
            io_destroy(ctx);
            for (int s = 0; s < 32; s++) free(sbufs[s]);

            first_us[trial] = (t_first - t0) / 1000.0;
            batch_tot_us[trial] = (t_last - t0) / 1000.0;
        }
        qsort(batch_tot_us, 6, sizeof(double), cmp_double);
        qsort(first_us, 6, sizeof(double), cmp_double);
        double span_us = batch_tot_us[3] - first_us[3];
        fprintf(stderr, "  [ReadCombine stride=%5zu KiB %-8s] first_p50=%7.1f us, all32_p50=%7.1f us (31_more_span=%7.1f us)\n",
                rcomb_cases[ci].stride_kb, ord, first_us[3], batch_tot_us[3], span_us);
        fprintf(out, "    {\"stride_kib\":%zu,\"order\":\"%s\",\"first_comp\":", rcomb_cases[ci].stride_kb, ord);
        print_summary(out, first_us, 6);
        fprintf(out, ",\"all32_comp\":");
        print_summary(out, batch_tot_us, 6);
        fprintf(out, "}%s\n", (ci + 1 < n_rc) ? "," : "");
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * PART 2B: In-Queue PMR Write-Combine (QD=32, nomerges=2, WCE=0 vs WCE=1+fsync)
     * ========================================================================= */
    fprintf(stderr, "=== PART 2B: PMR Queue Write-Combine (QD=32, nomerges=2, WCE=0 vs WCE=1) ===\n");
    fprintf(out, "  \"pmr_write_combine_qd32_nomerges2\": [\n");
    struct { int wce; size_t stride_kb; const char *order; } wcomb_cases[] = {
        {0, 4, "forward"}, {0, 4, "reverse"}, {0, 4, "shuffled"},
        {0, 8, "forward"}, {0, 16, "forward"}, {0, 32, "forward"},
        {0, 64, "forward"}, {0, 128, "forward"}, {0, 256, "forward"}, {0, 1024, "forward"},
        {1, 4, "forward"}, {1, 4, "shuffled"},
        {1, 16, "forward"}, {1, 64, "forward"}, {1, 256, "forward"}, {1, 4096, "forward"}
    };
    int n_wc = sizeof(wcomb_cases) / sizeof(wcomb_cases[0]);
    int cur_wce = 1;

    for (int ci = 0; ci < n_wc; ci++) {
        if (wcomb_cases[ci].wce != cur_wce) {
            set_wce(wcomb_cases[ci].wce);
            cur_wce = wcomb_cases[ci].wce;
        }
        size_t stride = wcomb_cases[ci].stride_kb * 1024ULL;
        const char *ord = wcomb_cases[ci].order;
        double submit_comp_us[6], with_flush_us[6];

        for (int trial = 0; trial < 5; trial++) {
            fsync(fd);
            usleep(80000);
            uint64_t base = (20ULL + (uint64_t)trial * 2ULL) * ZONE_BYTES;
            pread(fd, bigbuf, 4096, 0); /* Reference head at Zone 0 */

            io_context_t ctx = 0;
            io_setup(64, &ctx);
            struct iocb cbs[32], *ptrs[32];
            uint8_t *sbufs[32];
            for (int s = 0; s < 32; s++) {
                posix_memalign((void **)&sbufs[s], 4096, 4096);
                memcpy(sbufs[s], bigbuf + s * 4096, 4096);
                int idx = s;
                if (strcmp(ord, "reverse") == 0) idx = 31 - s;
                else if (strcmp(ord, "shuffled") == 0) idx = perm32[s];
                io_prep_pwrite(&cbs[s], fd, sbufs[s], 4096, base + (uint64_t)idx * stride);
                ptrs[s] = &cbs[s];
            }
            uint64_t t0 = now_ns();
            io_submit(ctx, 32, ptrs);
            struct io_event evs[32];
            int done = 0;
            while (done < 32) {
                done += io_getevents(ctx, 1, 32 - done, evs, NULL);
            }
            uint64_t t_ack = now_ns();
            if (cur_wce == 1) fsync(fd);
            uint64_t t_dur = now_ns();

            io_destroy(ctx);
            for (int s = 0; s < 32; s++) free(sbufs[s]);

            submit_comp_us[trial] = (t_ack - t0) / 1000.0;
            with_flush_us[trial] = (t_dur - t0) / 1000.0;
        }
        qsort(submit_comp_us, 5, sizeof(double), cmp_double);
        qsort(with_flush_us, 5, sizeof(double), cmp_double);
        fprintf(stderr, "  [PMR WriteCombine WCE=%d stride=%4zu KiB %-8s] all32_ack_p50=%8.1f us, durable_p50=%8.1f us\n",
                cur_wce, wcomb_cases[ci].stride_kb, ord, submit_comp_us[2], with_flush_us[2]);
        fprintf(out, "    {\"wce\":%d,\"stride_kib\":%zu,\"order\":\"%s\",\"all32_ack\":",
                cur_wce, wcomb_cases[ci].stride_kb, ord);
        print_summary(out, submit_comp_us, 5);
        fprintf(out, ",\"all32_durable\":");
        print_summary(out, with_flush_us, 5);
        fprintf(out, "}%s\n", (ci + 1 < n_wc) ? "," : "");
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * PART 2C: SMR Sequential Zone Write Combining (OS mq-deadline merge vs Drive WCE)
     * Compare (nomerges=0 vs nomerges=2) x (WCE=1 vs WCE=0) x (QD=1 vs QD=32) at BS=4K & 16K
     * ========================================================================= */
    fprintf(stderr, "=== PART 2C: SMR Sequential Zone Write Combining (OS Merge vs Drive WCE) ===\n");
    fprintf(out, "  \"smr_seq_write_combine\": [\n");
    struct { int nomerges; int wce; int qd; size_t bs_kb; size_t tot_mb; } smr_wc[] = {
        {0, 1, 1, 4, 32},  {0, 1, 32, 4, 64},  {2, 1, 32, 4, 64},
        {0, 1, 32, 16, 64},{2, 1, 32, 16, 64},
        {0, 0, 1, 4, 2},   {0, 0, 32, 4, 8},   {2, 0, 32, 4, 2}
    };
    int n_swc = sizeof(smr_wc) / sizeof(smr_wc[0]);

    for (int ci = 0; ci < n_swc; ci++) {
        set_nomerges(smr_wc[ci].nomerges);
        if (smr_wc[ci].wce != cur_wce) {
            set_wce(smr_wc[ci].wce);
            cur_wce = smr_wc[ci].wce;
        }
        int qd = smr_wc[ci].qd;
        size_t bs = smr_wc[ci].bs_kb * 1024ULL;
        size_t tot_bytes = smr_wc[ci].tot_mb * 1024ULL * 1024ULL;
        int n_ios = (int)(tot_bytes / bs);

        zone_op(fd, BLKRESETZONE, 4600, 1);
        fsync(fd);

        io_context_t ctx = 0;
        io_setup(128, &ctx);
        struct iocb *cbs = calloc(qd, sizeof(struct iocb));
        uint8_t **sbufs = calloc(qd, sizeof(uint8_t *));
        for (int s = 0; s < qd; s++) {
            posix_memalign((void **)&sbufs[s], 4096, bs);
            memcpy(sbufs[s], bigbuf, bs);
        }

        uint64_t next_off = 4600ULL * ZONE_BYTES;
        int submitted = 0, completed = 0;
        uint64_t t0 = now_ns();
        for (int s = 0; s < qd && submitted < n_ios; s++) {
            io_prep_pwrite(&cbs[s], fd, sbufs[s], bs, next_off);
            cbs[s].data = (void *)(uintptr_t)s;
            struct iocb *one = &cbs[s];
            io_submit(ctx, 1, &one);
            next_off += bs;
            submitted++;
        }
        struct io_event evs[64];
        while (completed < n_ios) {
            int g = io_getevents(ctx, 1, 64, evs, NULL);
            for (int e = 0; e < g; e++) {
                int slot = (int)(uintptr_t)evs[e].data;
                completed++;
                if (submitted < n_ios) {
                    io_prep_pwrite(&cbs[slot], fd, sbufs[slot], bs, next_off);
                    cbs[slot].data = (void *)(uintptr_t)slot;
                    struct iocb *one = &cbs[slot];
                    io_submit(ctx, 1, &one);
                    next_off += bs;
                    submitted++;
                }
            }
        }
        uint64_t t_ack = now_ns();
        fsync(fd);
        uint64_t t_dur = now_ns();

        io_destroy(ctx);
        for (int s = 0; s < qd; s++) free(sbufs[s]);
        free(sbufs); free(cbs);

        double dur_s = (t_dur - t0) / 1e9;
        double mib_s = smr_wc[ci].tot_mb / dur_s;
        double iops = n_ios / dur_s;
        fprintf(stderr, "  [SMR SeqWC nomerges=%d WCE=%d QD=%2d BS=%2zuK] BW=%6.2f MiB/s (%7.1f IOPS, flush=%.1f ms)\n",
                smr_wc[ci].nomerges, cur_wce, qd, smr_wc[ci].bs_kb, mib_s, iops, (t_dur - t_ack) / 1e6);
        fprintf(out, "    {\"nomerges\":%d,\"wce\":%d,\"qd\":%d,\"bs_kib\":%zu,\"total_mib\":%zu,"
                     "\"bw_mib_s\":%.3f,\"iops\":%.1f,\"ack_ms\":%.2f,\"flush_ms\":%.2f}%s\n",
                smr_wc[ci].nomerges, cur_wce, qd, smr_wc[ci].bs_kb, smr_wc[ci].tot_mb,
                mib_s, iops, (t_ack - t0) / 1e6, (t_dur - t_ack) / 1e6,
                (ci + 1 < n_swc) ? "," : "");
    }
    fprintf(out, "  ]\n}\n");
    fclose(out);

    cleanup_all();
    free(bigbuf);
    close(fd);
    fprintf(stderr, "=== SEEK & COMBINE PROBE COMPLETE -> %s ===\n", out_path);
    return 0;
}

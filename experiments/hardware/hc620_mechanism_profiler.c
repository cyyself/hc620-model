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
#define EXPECTED_SECTORS 27344764928ULL

static volatile int g_wce_disabled = 0;

static void set_wce(int enable) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "sdparm --quiet --set=WCE=%d /dev/sdc", enable ? 1 : 0);
    int rc = system(cmd);
    if (rc != 0) {
        fprintf(stderr, "[WARN] %s returned %d\n", cmd, rc);
    } else {
        g_wce_disabled = !enable;
        fprintf(stderr, "[WCE] Set WCE=%d on /dev/sdc\n", enable ? 1 : 0);
    }
}

static void cleanup_wce(void) {
    if (g_wce_disabled) {
        set_wce(1);
    }
}

static void sig_handler(int sig) {
    (void)sig;
    cleanup_wce();
    _exit(1);
}

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void busy_wait_us(uint64_t delay_us) {
    uint64_t target = now_ns() + delay_us * 1000ULL;
    while (now_ns() < target) {
        __asm__ volatile("pause");
    }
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
    double mean = sum / n;
    fprintf(out,
            "{\"mean_us\":%.2f,\"min_us\":%.2f,\"p05_us\":%.2f,\"p10_us\":%.2f,"
            "\"p50_us\":%.2f,\"p90_us\":%.2f,\"p95_us\":%.2f,\"p99_us\":%.2f,\"max_us\":%.2f}",
            mean, c[0], c[(int)(0.05*(n-1))], c[(int)(0.10*(n-1))],
            c[(int)(0.50*(n-1))], c[(int)(0.90*(n-1))], c[(int)(0.95*(n-1))],
            c[(int)(0.99*(n-1))], c[n-1]);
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
}

static int zone_op(int fd, unsigned long op, uint64_t z, uint64_t cnt) {
    struct blk_zone_range r = { .sector = z * ZONE_SECTORS, .nr_sectors = cnt * ZONE_SECTORS };
    return ioctl(fd, op, &r);
}

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "/root/hc620_mechanism_results.json";
    verify_sdc();
    atexit(cleanup_wce);
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    int fd = open("/dev/sdc", O_RDWR | O_DIRECT);
    if (fd < 0) { perror("open /dev/sdc"); return 1; }

    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, 4096, 4 * 1024 * 1024) != 0) return 1;
    uint64_t rng = 0x13579BDF2468ACE0ULL;
    for (size_t i = 0; i < (4 * 1024 * 1024) / 8; i++) ((uint64_t *)buf)[i] = xorshift64(&rng);

    double *lat = malloc(sizeof(double) * 4096);
    FILE *out = fopen(out_path, "w");
    fprintf(out, "{\n");

    /* =========================================================================
     * STAGE 1: Controller DRAM Cache & SATA Wire Timing + Empty Flush Control
     * ========================================================================= */
    set_wce(1);
    fsync(fd);
    usleep(300000);

    /* Measure empty fsync latency */
    for (int i = 0; i < 30; i++) {
        uint64_t t0 = now_ns();
        fsync(fd);
        lat[i] = (now_ns() - t0) / 1000.0;
    }
    fprintf(out, "  \"empty_fsync\": ");
    print_summary(out, lat, 30);
    fprintf(out, ",\n");

    const size_t wire_sizes_kb[] = {4, 16, 32, 64, 128, 256, 512, 1024};
    const int n_ws = sizeof(wire_sizes_kb) / sizeof(wire_sizes_kb[0]);

    fprintf(stderr, "=== STAGE 1: Controller DRAM & SATA Wire Timing ===\n");
    fprintf(out, "  \"dram_wire_timing\": [\n");
    zone_op(fd, BLKRESETZONE, 530, 2);
    if (pwrite(fd, buf, 2 * 1024 * 1024, 530ULL * ZONE_BYTES) < 0) perror("init 530");
    fsync(fd);
    if (pread(fd, buf, 1024 * 1024, 530ULL * ZONE_BYTES) < 0) perror("warm 530");

    for (int si = 0; si < n_ws; si++) {
        size_t sz = wire_sizes_kb[si] * 1024;
        if (pread(fd, buf, sz, 530ULL * ZONE_BYTES) < 0) perror("pread");
        for (int i = 0; i < 80; i++) {
            uint64_t t0 = now_ns();
            if (pread(fd, buf, sz, 530ULL * ZONE_BYTES) != (ssize_t)sz) perror("wire pread");
            lat[i] = (now_ns() - t0) / 1000.0;
        }
        fprintf(out, "    {\"size_kib\":%zu,\"dram_read\":", wire_sizes_kb[si]);
        print_summary(out, lat, 80);

        zone_op(fd, BLKRESETZONE, 531, 1);
        fsync(fd);
        usleep(100000);
        int nw = (sz <= 256 * 1024) ? 50 : 24;
        for (int i = 0; i < nw; i++) {
            uint64_t t0 = now_ns();
            if (pwrite(fd, buf, sz, 531ULL * ZONE_BYTES + (uint64_t)i * sz) != (ssize_t)sz) perror("wire pwrite");
            lat[i] = (now_ns() - t0) / 1000.0;
        }
        fprintf(out, ",\"dram_write\":");
        print_summary(out, lat, nw);
        fprintf(out, "}%s\n", (si + 1 < n_ws) ? "," : "");
        fsync(fd);
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * STAGE 2: Bare-Platter Track/Head/Cylinder Geometry Scan + Delay Sawtooth (WCE=0)
     * ========================================================================= */
    fprintf(stderr, "=== STAGE 2: Bare-Platter Track/Head Skew & Delay Sawtooth (WCE=0) ===\n");
    set_wce(0);
    const uint64_t scan_zones[] = {10, 532, 25010, 52010};
    const char *scan_names[] = {"PMR_z10", "SMR_OD_z532", "SMR_MID_z25010", "SMR_ID_z52010"};
    const size_t step_sz = 32 * 1024;
    const int n_steps = 320; /* 10 MiB scan */

    fprintf(out, "  \"track_skew_scans\": {\n");
    for (int zi = 0; zi < 4; zi++) {
        uint64_t z = scan_zones[zi];
        if (z >= 524) zone_op(fd, BLKRESETZONE, z, 1);
        if (pwrite(fd, buf, step_sz, z * ZONE_BYTES) < 0) perror("pre-pos");
        fprintf(out, "    \"%s\": [", scan_names[zi]);
        int dips = 0, prev_dip_i = -1;
        for (int i = 1; i < n_steps; i++) {
            uint64_t t0 = now_ns();
            if (pwrite(fd, buf, step_sz, z * ZONE_BYTES + (uint64_t)i * step_sz) != (ssize_t)step_sz) break;
            double us = (now_ns() - t0) / 1000.0;
            fprintf(out, "%s%.1f", (i == 1) ? "" : ",", us);
            if (us < 5500.0) {
                int delta_kb = (prev_dip_i >= 0) ? (i - prev_dip_i) * 32 : i * 32;
                if (dips < 8) {
                    fprintf(stderr, "  [%s] Boundary at %5d KiB (delta=%4d KiB, lat=%.1f us)\n",
                            scan_names[zi], i * 32, delta_kb, us);
                }
                prev_dip_i = i;
                dips++;
            }
        }
        fprintf(out, "]%s\n", (zi < 3) ? "," : "");
    }
    fprintf(out, "  },\n");

    /* Delay-sweep spindle-phase sawtooth: Write(WP, 4K) -> busy_wait(delta_us) -> Write(WP+4K, 4K) */
    const uint64_t delays_us[] = {0, 500, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 7600, 7900, 8100, 8333, 8600, 9500};
    const int n_del = sizeof(delays_us) / sizeof(delays_us[0]);
    zone_op(fd, BLKRESETZONE, 535, 1);
    uint64_t wp535 = 535ULL * ZONE_BYTES;
    fprintf(out, "  \"spindle_phase_sawtooth_wce0\": [\n");
    for (int di = 0; di < n_del; di++) {
        uint64_t d_us = delays_us[di];
        for (int r = 0; r < 12; r++) {
            if (pwrite(fd, buf, 4096, wp535) != 4096) perror("saw1");
            wp535 += 4096;
            if (d_us > 0) busy_wait_us(d_us);
            uint64_t t0 = now_ns();
            if (pwrite(fd, buf, 4096, wp535) != 4096) perror("saw2");
            lat[r] = (now_ns() - t0) / 1000.0;
            wp535 += 4096;
        }
        qsort(lat, 12, sizeof(double), cmp_double);
        fprintf(stderr, "  [Sawtooth WCE=0] delay=%4" PRIu64 " us -> write2 p50=%7.1f us (total_cycle=%7.1f us)\n",
                d_us, lat[6], d_us + lat[6]);
        fprintf(out, "    {\"delay_us\":%" PRIu64 ",\"lat\":", d_us);
        print_summary(out, lat, 12);
        fprintf(out, "}%s\n", (di + 1 < n_del) ? "," : "");
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * STAGE 3: Bare-Platter Write Seek & Settle Curve (WCE=0, NO FLUSH!)
     * ========================================================================= */
    fprintf(stderr, "=== STAGE 3: Bare-Platter Write Seek & Settle Curve (WCE=0) ===\n");
    const uint64_t wseek_dz[] = {0, 1, 8, 64, 512, 2048, 4096, 8192, 16384, 24000, 32768, 42000, 51500};
    const int n_wdz = sizeof(wseek_dz) / sizeof(wseek_dz[0]);
    const uint64_t w_anchor = 540;

    fprintf(out, "  \"bare_write_seek_wce0\": [\n");
    for (int di = 0; di < n_wdz; di++) {
        uint64_t za = w_anchor;
        uint64_t zb = w_anchor + wseek_dz[di];
        if (zb >= 52156) zb = 52155;
        zone_op(fd, BLKRESETZONE, za, 1);
        if (zb != za) zone_op(fd, BLKRESETZONE, zb, 1);
        uint64_t wpa = za * ZONE_BYTES, wpb = zb * ZONE_BYTES;
        const int nw = 80;
        for (int i = 0; i < nw; i++) {
            uint64_t off;
            if (zb == za) { off = wpa; wpa += 4096; }
            else if (i & 1) { off = wpb; wpb += 4096; }
            else { off = wpa; wpa += 4096; }
            uint64_t t0 = now_ns();
            if (pwrite(fd, buf, 4096, off) != 4096) break;
            lat[i] = (now_ns() - t0) / 1000.0;
        }
        fprintf(out, "    {\"dz\":%" PRIu64 ",\"lat\":", zb - za);
        print_summary(out, lat, nw);
        fprintf(out, "}%s\n", (di + 1 < n_wdz) ? "," : "");
        qsort(lat, nw, sizeof(double), cmp_double);
        fprintf(stderr, "  [WCE=0 Write Seek] dZ=%5" PRIu64 ": min=%7.1f us, p10=%7.1f us, p50=%7.1f us, p90=%7.1f us\n",
                zb - za, lat[0], lat[8], lat[40], lat[72]);
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * STAGE 4: Controlled Multi-Zone K Anomaly Dissection (<FULL prefix!)
     * Tests K=1,2,3,4,8,16 with fixed 192 MiB total (<256 MiB so NO zone hits FULL!),
     * pre-opened zones, comparing WCE=0 vs WCE=1, burst b=1 (256KB) vs b=4 (4x256KB),
     * and K=2 distant (dZ=10000).
     * ========================================================================= */
    fprintf(stderr, "=== STAGE 4: Controlled Multi-Zone K Dissection (<FULL Prefix) ===\n");
    fprintf(out, "  \"controlled_k_dissection\": [\n");
    struct { int wce; int K; int burst; uint64_t stride; const char *tag; } k_cases[] = {
        {0, 1, 1, 1, "wce0_K1_b1"},
        {0, 2, 1, 1, "wce0_K2_b1"},
        {0, 4, 1, 1, "wce0_K4_b1"},
        {1, 1, 1, 1, "wce1_K1_b1"},
        {1, 2, 1, 1, "wce1_K2_b1_adj"},
        {1, 2, 1, 10000, "wce1_K2_b1_dist10000"},
        {1, 2, 4, 1, "wce1_K2_b4_adj"},
        {1, 3, 1, 1, "wce1_K3_b1"},
        {1, 4, 1, 1, "wce1_K4_b1"},
        {1, 4, 4, 1, "wce1_K4_b4"},
        {1, 8, 1, 1, "wce1_K8_b1"},
        {1, 16, 1, 1, "wce1_K16_b1"}
    };
    int n_kcases = sizeof(k_cases) / sizeof(k_cases[0]);
    int cur_wce = 0; /* currently 0 from Stage 3 */
    const size_t k_chunk = 256 * 1024;

    for (int ci = 0; ci < n_kcases; ci++) {
        if (k_cases[ci].wce != cur_wce) {
            set_wce(k_cases[ci].wce);
            cur_wce = k_cases[ci].wce;
        }
        int K = k_cases[ci].K;
        int burst = k_cases[ci].burst;
        uint64_t stride = k_cases[ci].stride;
        /* Use 64 MiB total for WCE=0 (fast!) and 192 MiB total for WCE=1 (<256 MiB so even K=1 stays in 1 zone < FULL!) */
        size_t total_bytes = (cur_wce == 0) ? (32ULL * 1024 * 1024) : (192ULL * 1024 * 1024);
        uint64_t zbase = 4000;
        uint64_t wps[16];
        for (int j = 0; j < K; j++) {
            uint64_t zj = zbase + (uint64_t)j * stride;
            zone_op(fd, BLKRESETZONE, zj, 1);
            zone_op(fd, BLKOPENZONE, zj, 1);
            wps[j] = zj * ZONE_BYTES;
        }
        fsync(fd);
        usleep(100000);

        int total_chunks = (int)(total_bytes / k_chunk);
        uint64_t t0 = now_ns();
        int c_done = 0;
        int zslot = 0;
        while (c_done < total_chunks) {
            for (int b = 0; b < burst && c_done < total_chunks; b++) {
                if (pwrite(fd, buf, k_chunk, wps[zslot]) != (ssize_t)k_chunk) perror("k_dissect pwrite");
                wps[zslot] += k_chunk;
                c_done++;
            }
            zslot = (zslot + 1) % K;
        }
        uint64_t t_loop = now_ns();
        fsync(fd);
        uint64_t t_end = now_ns();

        for (int j = 0; j < K; j++) zone_op(fd, BLKCLOSEZONE, zbase + (uint64_t)j * stride, 1);

        double mib = total_bytes / (1024.0 * 1024.0);
        double loop_ms = (t_loop - t0) / 1e6;
        double flush_ms = (t_end - t_loop) / 1e6;
        double total_mib_s = mib / ((t_end - t0) / 1e9);
        fprintf(stderr, "  [K-Dissect %-22s] total=%.1f MiB: BW=%6.2f MiB/s (loop=%.1f ms, flush=%.1f ms)\n",
                k_cases[ci].tag, mib, total_mib_s, loop_ms, flush_ms);
        fprintf(out, "    {\"tag\":\"%s\",\"wce\":%d,\"K\":%d,\"burst\":%d,\"stride\":%" PRIu64
                     ",\"total_mib\":%.1f,\"loop_ms\":%.2f,\"flush_ms\":%.2f,\"sustained_mib_s\":%.3f}%s\n",
                k_cases[ci].tag, cur_wce, K, burst, stride, mib, loop_ms, flush_ms, total_mib_s,
                (ci + 1 < n_kcases) ? "," : "");
    }
    fprintf(out, "  ],\n");

    set_wce(1);

    /* =========================================================================
     * STAGE 5: Write Admission & Dirty Drain Surface L_flush(B, tau, pattern)
     * Patterns: (a) SMR sequential, (b) PMR unique random 128K, (c) PMR overwrite same 4 MiB
     * ========================================================================= */
    fprintf(stderr, "=== STAGE 5: Dirty Write-Cache Drain & Coalescing Surface ===\n");
    fprintf(out, "  \"wce_drain_surface\": [\n");
    struct { const char *pat; int mib; int idle_ms; } drain_cases[] = {
        {"smr_seq", 64, 0}, {"smr_seq", 64, 200}, {"smr_seq", 64, 500},
        {"smr_seq", 112, 0}, {"smr_seq", 112, 300},
        {"pmr_rand_unique", 32, 0}, {"pmr_rand_unique", 64, 0},
        {"pmr_rand_unique", 64, 300}, {"pmr_rand_unique", 64, 800},
        {"pmr_rand_unique", 112, 0}, {"pmr_rand_unique", 112, 500},
        {"pmr_same_4mb_overwrite", 64, 0}, {"pmr_same_4mb_overwrite", 112, 0}
    };
    int n_dc = sizeof(drain_cases) / sizeof(drain_cases[0]);
    for (int di = 0; di < n_dc; di++) {
        int mib = drain_cases[di].mib;
        int idle_ms = drain_cases[di].idle_ms;
        const char *pat = drain_cases[di].pat;
        if (strcmp(pat, "smr_seq") == 0) zone_op(fd, BLKRESETZONE, 4200, 1);
        fsync(fd);
        usleep(250000);

        int n_ios = (mib * 1024) / 128; /* 128 KiB IOs */
        uint64_t t0 = now_ns();
        for (int i = 0; i < n_ios; i++) {
            uint64_t off;
            if (strcmp(pat, "smr_seq") == 0) {
                off = 4200ULL * ZONE_BYTES + (uint64_t)i * (128 * 1024);
            } else if (strcmp(pat, "pmr_rand_unique") == 0) {
                /* Stride across 16 PMR zones uniquely so zero overwrites */
                uint64_t idx = ((uint64_t)i * 7919ULL) % (16ULL * 2048ULL);
                off = idx * (128ULL * 1024ULL);
            } else {
                /* Overwrite same 4 MiB window in PMR Zone 0 repeatedly! */
                off = (uint64_t)(i % 32) * (128ULL * 1024ULL);
            }
            if (pwrite(fd, buf, 128 * 1024, off) != 128 * 1024) perror("drain pwrite");
        }
        uint64_t t_admit = now_ns();
        if (idle_ms > 0) usleep((useconds_t)idle_ms * 1000);
        uint64_t tf0 = now_ns();
        fsync(fd);
        uint64_t tf1 = now_ns();

        double admit_ms = (t_admit - t0) / 1e6;
        double flush_ms = (tf1 - tf0) / 1e6;
        fprintf(stderr, "  [Drain %-22s B=%3d MiB idle=%3d ms] admit=%6.1f ms, flush=%6.1f ms\n",
                pat, mib, idle_ms, admit_ms, flush_ms);
        fprintf(out, "    {\"pattern\":\"%s\",\"burst_mib\":%d,\"idle_ms\":%d,\"admit_ms\":%.2f,\"flush_ms\":%.2f}%s\n",
                pat, mib, idle_ms, admit_ms, flush_ms, (di + 1 < n_dc) ? "," : "");
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * STAGE 6: Hardware NCQ SPTF Inter-Completion + 32-Tag Cold Batch Order
     * ========================================================================= */
    fprintf(stderr, "=== STAGE 6: NCQ SPTF Inter-Completion & 32-Tag Completion Order ===\n");
    /* 6A: Single 32-tag cold batch completion order across PMR Zones 0..15 */
    {
        io_context_t ctx = 0;
        io_setup(64, &ctx);
        struct iocb cbs[32], *ptrs[32];
        uint8_t *sbufs[32];
        uint64_t lbas[32];
        /* Pre-position head at Zone 0 start */
        pread(fd, buf, 4096, 0);
        for (int s = 0; s < 32; s++) {
            posix_memalign((void **)&sbufs[s], 4096, 4096);
            /* Spread 32 requests across 16 PMR zones with randomized rotational offsets */
            uint64_t z = (s * 7) % 16;
            uint64_t blk = 2048 + ((s * 13337ULL) % 60000ULL);
            lbas[s] = (z * ZONE_BYTES + blk * 4096ULL) / 512ULL;
            io_prep_pread(&cbs[s], fd, sbufs[s], 4096, lbas[s] * 512ULL);
            cbs[s].data = (void *)(uintptr_t)s;
            ptrs[s] = &cbs[s];
        }
        uint64_t t_batch = now_ns();
        io_submit(ctx, 32, ptrs);
        fprintf(out, "  \"ncq_32_batch_order\": [\n");
        int completed = 0;
        struct io_event evs[32];
        while (completed < 32) {
            int g = io_getevents(ctx, 1, 1, evs, NULL);
            if (g == 1) {
                uint64_t tc = now_ns();
                int slot = (int)(uintptr_t)evs[0].data;
                fprintf(out, "    {\"rank\":%d,\"tag\":%d,\"lba\":%" PRIu64 ",\"zone\":%" PRIu64 ",\"comp_us\":%.1f}%s\n",
                        completed, slot, lbas[slot], (uint64_t)((lbas[slot] * 512ULL) / ZONE_BYTES),
                        (tc - t_batch) / 1000.0, (completed < 31) ? "," : "");
                completed++;
            }
        }
        fprintf(out, "  ],\n");
        io_destroy(ctx);
        for (int s = 0; s < 32; s++) free(sbufs[s]);
    }

    /* 6B: Steady-state NCQ SPTF inter-completion intervals for QD=1..64 */
    const int qds[] = {1, 2, 4, 8, 16, 32, 64};
    const int n_qds = sizeof(qds) / sizeof(qds[0]);
    const int n_completions = 400;

    fprintf(out, "  \"ncq_sptf_intercompletion\": [\n");
    for (int qi = 0; qi < n_qds; qi++) {
        int qd = qds[qi];
        io_context_t ctx = 0;
        io_setup(128, &ctx);

        struct iocb *cbs = calloc(qd, sizeof(struct iocb));
        struct iocb **cb_ptrs = calloc(qd, sizeof(struct iocb *));
        uint8_t **slot_bufs = calloc(qd, sizeof(uint8_t *));
        uint64_t *submit_ns = calloc(qd, sizeof(uint64_t));

        for (int s = 0; s < qd; s++) {
            posix_memalign((void **)&slot_bufs[s], 4096, 4096);
            uint64_t off = (xorshift64(&rng) % (16ULL * 65536ULL)) * 4096ULL;
            io_prep_pread(&cbs[s], fd, slot_bufs[s], 4096, off);
            cbs[s].data = (void *)(uintptr_t)s;
            cb_ptrs[s] = &cbs[s];
            submit_ns[s] = now_ns();
        }
        io_submit(ctx, qd, cb_ptrs);

        double *dt_arr = malloc(sizeof(double) * n_completions);
        double *clat_arr = malloc(sizeof(double) * n_completions);
        int done = 0, warmup = 64;
        uint64_t prev_comp_ns = now_ns();
        struct io_event evs[64];

        while (done < n_completions + warmup) {
            int got = io_getevents(ctx, 1, 64, evs, NULL);
            uint64_t t_now = now_ns();
            for (int e = 0; e < got; e++) {
                int slot = (int)(uintptr_t)evs[e].data;
                if (done >= warmup) {
                    int idx = done - warmup;
                    dt_arr[idx] = (t_now - prev_comp_ns) / 1000.0;
                    clat_arr[idx] = (t_now - submit_ns[slot]) / 1000.0;
                }
                prev_comp_ns = t_now;
                done++;
                if (done < n_completions + warmup) {
                    uint64_t off = (xorshift64(&rng) % (16ULL * 65536ULL)) * 4096ULL;
                    io_prep_pread(&cbs[slot], fd, slot_bufs[slot], 4096, off);
                    cbs[slot].data = (void *)(uintptr_t)slot;
                    struct iocb *one = &cbs[slot];
                    submit_ns[slot] = now_ns();
                    io_submit(ctx, 1, &one);
                }
            }
        }
        int rem = qd - 1;
        while (rem > 0) {
            int g = io_getevents(ctx, 1, rem, evs, NULL);
            if (g > 0) rem -= g; else break;
        }
        io_destroy(ctx);
        for (int s = 0; s < qd; s++) free(slot_bufs[s]);
        free(slot_bufs); free(submit_ns); free(cb_ptrs); free(cbs);

        fprintf(out, "    {\"qd\":%d,\"inter_comp_dt\":", qd);
        print_summary(out, dt_arr, n_completions);
        fprintf(out, ",\"clat\":");
        print_summary(out, clat_arr, n_completions);
        fprintf(out, "}%s\n", (qi + 1 < n_qds) ? "," : "");

        double sum_dt = 0;
        for (int i = 0; i < n_completions; i++) sum_dt += dt_arr[i];
        qsort(clat_arr, n_completions, sizeof(double), cmp_double);
        fprintf(stderr, "  [NCQ SPTF 4K Read] QD=%2d: mean_step_dt=%6.1f us (%.1f IOPS), clat_p50=%.1f us\n",
                qd, sum_dt / n_completions, 1e6 / (sum_dt / n_completions), clat_arr[n_completions / 2]);
        free(dt_arr);
        free(clat_arr);
    }
    fprintf(out, "  ]\n}\n");
    fclose(out);

    free(lat);
    free(buf);
    close(fd);
    fprintf(stderr, "=== MECHANISM PROFILER COMPLETE -> %s ===\n", out_path);
    return 0;
}

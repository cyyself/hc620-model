#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/blkzoned.h>
#include <linux/fs.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SECTOR_SIZE 512ULL
#define ZONE_SECTORS 524288ULL
#define ZONE_BYTES (ZONE_SECTORS * SECTOR_SIZE) /* 256 MiB */
#define TOTAL_ZONES 52156ULL
#define PMR_ZONES 524ULL
#define EXPECTED_SECTORS 27344764928ULL

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

typedef struct {
    double mean_us;
    double min_us;
    double p10_us;
    double p50_us;
    double p90_us;
    double p99_us;
    double max_us;
    double std_us;
} stats_t;

static stats_t calc_stats(double *vals_us, int n) {
    stats_t s = {0};
    if (n <= 0) return s;
    double *copy = malloc(sizeof(double) * n);
    memcpy(copy, vals_us, sizeof(double) * n);
    qsort(copy, n, sizeof(double), cmp_double);

    double sum = 0.0;
    for (int i = 0; i < n; i++) sum += copy[i];
    s.mean_us = sum / n;

    double var = 0.0;
    for (int i = 0; i < n; i++) {
        double d = copy[i] - s.mean_us;
        var += d * d;
    }
    s.std_us = sqrt(var / n);
    s.min_us = copy[0];
    s.p10_us = copy[(int)(0.10 * (n - 1))];
    s.p50_us = copy[(int)(0.50 * (n - 1))];
    s.p90_us = copy[(int)(0.90 * (n - 1))];
    s.p99_us = copy[(int)(0.99 * (n - 1))];
    s.max_us = copy[n - 1];
    free(copy);
    return s;
}

static void print_stats_json(FILE *out, const stats_t *s) {
    fprintf(out,
            "{\"mean_us\":%.2f,\"std_us\":%.2f,\"min_us\":%.2f,"
            "\"p10_us\":%.2f,\"p50_us\":%.2f,\"p90_us\":%.2f,"
            "\"p99_us\":%.2f,\"max_us\":%.2f}",
            s->mean_us, s->std_us, s->min_us,
            s->p10_us, s->p50_us, s->p90_us, s->p99_us, s->max_us);
}

static void verify_hc620_safety(const char *dev_path) {
    if (strcmp(dev_path, "/dev/sdc") != 0) {
        fprintf(stderr, "SAFETY ABORT: Only /dev/sdc allowed, got %s\n", dev_path);
        exit(1);
    }
    char buf[256] = {0};
    FILE *f = fopen("/sys/block/sdc/device/model", "r");
    if (!f || !fgets(buf, sizeof(buf), f)) {
        fprintf(stderr, "SAFETY ABORT: Cannot read /sys/block/sdc/device/model\n");
        exit(1);
    }
    fclose(f);
    if (strncmp(buf, "HSH721414ALE6M0", 15) != 0) {
        fprintf(stderr, "SAFETY ABORT: Unexpected model '%s'\n", buf);
        exit(1);
    }
    f = fopen("/sys/block/sdc/size", "r");
    if (!f || !fgets(buf, sizeof(buf), f)) {
        fprintf(stderr, "SAFETY ABORT: Cannot read /sys/block/sdc/size\n");
        exit(1);
    }
    fclose(f);
    uint64_t sectors = strtoull(buf, NULL, 10);
    if (sectors != EXPECTED_SECTORS) {
        fprintf(stderr, "SAFETY ABORT: Unexpected sector count %" PRIu64 "\n", sectors);
        exit(1);
    }
    fprintf(stderr, "[OK] Verified /dev/sdc == HSH721414ALE6M0 (%" PRIu64 " sectors)\n", sectors);
}

static int zone_op(int fd, unsigned long ioctl_cmd, uint64_t zone_idx, uint64_t nr_zones, uint64_t *lat_ns) {
    struct blk_zone_range range = {
        .sector = zone_idx * ZONE_SECTORS,
        .nr_sectors = nr_zones * ZONE_SECTORS,
    };
    uint64_t t0 = now_ns();
    int rc = ioctl(fd, ioctl_cmd, &range);
    uint64_t t1 = now_ns();
    if (lat_ns) *lat_ns = t1 - t0;
    return rc;
}

static uint64_t xorshift64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

int main(int argc, char **argv) {
    const char *dev = "/dev/sdc";
    const char *json_path = (argc > 1) ? argv[1] : "/root/hc620_physics_results.json";

    verify_hc620_safety(dev);

    int fd = open(dev, O_RDWR | O_DIRECT);
    if (fd < 0) {
        perror("open /dev/sdc O_DIRECT");
        return 1;
    }
    int fd_dsync = open(dev, O_RDWR | O_DIRECT | O_DSYNC);
    if (fd_dsync < 0) {
        perror("open /dev/sdc O_DIRECT|O_DSYNC");
        return 1;
    }

    size_t buf_sz = 4 * 1024 * 1024; /* 4 MiB aligned buffer */
    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, 4096, buf_sz) != 0) {
        perror("posix_memalign");
        return 1;
    }
    /* Fill buffer with deterministic pseudo-random non-zero pattern (defeats trivial zero compression) */
    uint64_t rng = 0xCAFEBABE12345678ULL;
    uint64_t *buf64 = (uint64_t *)buf;
    for (size_t i = 0; i < buf_sz / 8; i++) {
        buf64[i] = xorshift64(&rng);
    }

    FILE *out = fopen(json_path, "w");
    if (!out) {
        perror("fopen json_path");
        return 1;
    }
    fprintf(out, "{\n");

    /* =========================================================================
     * TEST A: Radial ZBR Profile (Outer Diameter -> Inner Diameter)
     * Full 256 MiB zone sequential write (+ fsync) & 256 MiB sequential read
     * across PMR (0..523) and SMR (524..52155)
     * ========================================================================= */
    const uint64_t zbr_zones[] = {
        0, 130, 260, 390, 520, 523, /* PMR zones */
        524, 530, 1000, 2500, 5000, 7500, 10000, 12500, 15000, 17500,
        20000, 22500, 25000, 27500, 30000, 32500, 35000, 37500, 40000,
        42500, 45000, 47500, 50000, 51500, 52150 /* SMR zones */
    };
    const int n_zbr = sizeof(zbr_zones) / sizeof(zbr_zones[0]);
    const size_t io_1m = 1024 * 1024;
    const int chunks_per_zone = (int)(ZONE_BYTES / io_1m); /* 256 */
    double *lat_arr = malloc(sizeof(double) * 2000);

    fprintf(stderr, "=== TEST A: Radial ZBR Bandwidth & Latency (%d zones x 256 MiB R/W) ===\n", n_zbr);
    fprintf(out, "  \"radial_zbr\": [\n");
    fsync(fd); /* Ensure clean write cache before starting */

    for (int zi = 0; zi < n_zbr; zi++) {
        uint64_t z = zbr_zones[zi];
        int is_smr = (z >= PMR_ZONES);
        uint64_t reset_ns = 0;
        if (is_smr) {
            if (zone_op(fd, BLKRESETZONE, z, 1, &reset_ns) != 0) {
                perror("BLKRESETZONE in ZBR");
                return 1;
            }
        }
        uint64_t base_off = z * ZONE_BYTES;

        /* Ensure head is already positioned at start of zone before timing sustained transfer */
        if (!is_smr) {
            if (pread(fd, buf, 4096, base_off) < 0) perror("pre-seek read");
        }
        fsync(fd);

        uint64_t tw_start = now_ns();
        for (int c = 0; c < chunks_per_zone; c++) {
            uint64_t t0 = now_ns();
            ssize_t w = pwrite(fd, buf, io_1m, base_off + (uint64_t)c * io_1m);
            uint64_t t1 = now_ns();
            if (w != (ssize_t)io_1m) {
                fprintf(stderr, "pwrite failed at zone %" PRIu64 " chunk %d: %s\n", z, c, strerror(errno));
                return 1;
            }
            lat_arr[c] = (t1 - t0) / 1000.0;
        }
        uint64_t tw_before_sync = now_ns();
        fsync(fd);
        uint64_t tw_end = now_ns();

        stats_t w_stats = calc_stats(lat_arr, chunks_per_zone);
        double write_sec = (tw_end - tw_start) / 1e9;
        double write_nosync_sec = (tw_before_sync - tw_start) / 1e9;
        double sync_ms = (tw_end - tw_before_sync) / 1e6;
        double write_mbps = 256.0 / write_sec; /* MiB/s */

        /* Position head at start of zone and read 256 MiB sequentially */
        if (pread(fd, buf, 4096, base_off) < 0) perror("pre-read seek");
        uint64_t tr_start = now_ns();
        for (int c = 0; c < chunks_per_zone; c++) {
            uint64_t t0 = now_ns();
            ssize_t r = pread(fd, buf, io_1m, base_off + (uint64_t)c * io_1m);
            uint64_t t1 = now_ns();
            if (r != (ssize_t)io_1m) {
                fprintf(stderr, "pread failed at zone %" PRIu64 " chunk %d: %s\n", z, c, strerror(errno));
                return 1;
            }
            lat_arr[c] = (t1 - t0) / 1000.0;
        }
        uint64_t tr_end = now_ns();
        stats_t r_stats = calc_stats(lat_arr, chunks_per_zone);
        double read_sec = (tr_end - tr_start) / 1e9;
        double read_mbps = 256.0 / read_sec; /* MiB/s */

        fprintf(stderr,
                "  Zone %5" PRIu64 " (%s, %6.2f TB): Read=%6.2f MiB/s (p50=%.2f ms), Write=%6.2f MiB/s (nosync=%6.2f MiB/s, flush=%.1f ms, reset=%.2f ms)\n",
                z, is_smr ? "SMR" : "PMR", (base_off / 1e12),
                read_mbps, r_stats.p50_us / 1000.0,
                write_mbps, 256.0 / write_nosync_sec, sync_ms, reset_ns / 1e6);

        fprintf(out,
                "    {\"zone\":%" PRIu64 ",\"region\":\"%s\",\"offset_tb\":%.4f,"
                "\"reset_us\":%.2f,\"read_mib_s\":%.3f,\"write_mib_s\":%.3f,"
                "\"write_nosync_mib_s\":%.3f,\"flush_ms\":%.3f,\"read_1m_lat\":",
                z, is_smr ? "SMR" : "PMR", base_off / 1e12,
                reset_ns / 1000.0, read_mbps, write_mbps,
                256.0 / write_nosync_sec, sync_ms);
        print_stats_json(out, &r_stats);
        fprintf(out, ",\"write_1m_lat\":");
        print_stats_json(out, &w_stats);
        fprintf(out, "}%s\n", (zi + 1 < n_zbr) ? "," : "");
        fflush(out);
    }
    fprintf(out, "  ],\n");

    /* =========================================================================
     * TEST B: Unwritten SMR Read (URSWRZ=1) vs Written SMR Read Physics
     * ========================================================================= */
    fprintf(stderr, "=== TEST B: Written vs Unwritten SMR Read Physics ===\n");
    uint64_t test_z_part = 2000, test_z_empty = 2001;
    zone_op(fd, BLKRESETZONE, test_z_part, 2, NULL);
    /* Write 64 MiB to zone 2000 */
    for (int c = 0; c < 64; c++) {
        if (pwrite(fd, buf, io_1m, test_z_part * ZONE_BYTES + (uint64_t)c * io_1m) != (ssize_t)io_1m) {
            perror("write 64M test_z_part");
            return 1;
        }
    }
    fsync(fd);

    const int n_b = 200;
    /* 1. Random 4K reads < WP (0..64 MiB) */
    for (int i = 0; i < n_b; i++) {
        uint64_t blk = (xorshift64(&rng) % (64ULL * 256ULL)) * 4096ULL;
        uint64_t t0 = now_ns();
        if (pread(fd, buf, 4096, test_z_part * ZONE_BYTES + blk) != 4096) perror("pread <wp");
        lat_arr[i] = (now_ns() - t0) / 1000.0;
    }
    stats_t b_below_wp = calc_stats(lat_arr, n_b);

    /* 2. Random 4K reads >= WP in partially written zone (64..256 MiB) */
    for (int i = 0; i < n_b; i++) {
        uint64_t blk = (64ULL * 256ULL + (xorshift64(&rng) % (192ULL * 256ULL))) * 4096ULL;
        uint64_t t0 = now_ns();
        if (pread(fd, buf, 4096, test_z_part * ZONE_BYTES + blk) != 4096) perror("pread >=wp");
        lat_arr[i] = (now_ns() - t0) / 1000.0;
    }
    stats_t b_above_wp = calc_stats(lat_arr, n_b);

    /* 3. Random 4K reads in completely EMPTY SMR zone 2001 */
    for (int i = 0; i < n_b; i++) {
        uint64_t blk = (xorshift64(&rng) % (256ULL * 256ULL)) * 4096ULL;
        uint64_t t0 = now_ns();
        if (pread(fd, buf, 4096, test_z_empty * ZONE_BYTES + blk) != 4096) perror("pread empty");
        lat_arr[i] = (now_ns() - t0) / 1000.0;
    }
    stats_t b_empty_zone = calc_stats(lat_arr, n_b);

    fprintf(stderr, "  SMR Read <WP mean=%.2f us (p50=%.2f us), >=WP mean=%.2f us (p50=%.2f us), EmptyZone mean=%.2f us (p50=%.2f us)\n",
            b_below_wp.mean_us, b_below_wp.p50_us,
            b_above_wp.mean_us, b_above_wp.p50_us,
            b_empty_zone.mean_us, b_empty_zone.p50_us);

    fprintf(out, "  \"smr_unwritten_read\": {\n    \"below_wp\": ");
    print_stats_json(out, &b_below_wp);
    fprintf(out, ",\n    \"above_wp_partial_zone\": ");
    print_stats_json(out, &b_above_wp);
    fprintf(out, ",\n    \"empty_zone\": ");
    print_stats_json(out, &b_empty_zone);
    fprintf(out, "\n  },\n");

    /* =========================================================================
     * TEST C: Rotational & Intra-Zone Locality Span Profile
     * Spans: 256 KiB, 1 MiB, 2 MiB, 4 MiB, 16 MiB, 64 MiB, 256 MiB
     * Tested at OD PMR (Zone 0), OD SMR (Zone 530), Mid SMR (Zone 25000), ID SMR (Zone 52150)
     * (All 4 zones were already fully written 256 MiB in Test A!)
     * ========================================================================= */
    fprintf(stderr, "=== TEST C: Rotational & Track/Cylinder Locality Spans ===\n");
    const uint64_t loc_zones[] = {0, 530, 25000, 52150};
    const uint64_t spans_kb[] = {256, 1024, 2048, 4096, 16384, 65536, 262144};
    const int n_loc_z = 4, n_spans = 7, n_c = 250;

    fprintf(out, "  \"locality_spans\": [\n");
    int first_c = 1;
    for (int zi = 0; zi < n_loc_z; zi++) {
        uint64_t z = loc_zones[zi];
        for (int si = 0; si < n_spans; si++) {
            uint64_t span_bytes = spans_kb[si] * 1024ULL;
            uint64_t n_4k = span_bytes / 4096ULL;
            /* Warm head to zone z */
            pread(fd, buf, 4096, z * ZONE_BYTES);
            for (int i = 0; i < n_c; i++) {
                uint64_t off = z * ZONE_BYTES + (xorshift64(&rng) % n_4k) * 4096ULL;
                uint64_t t0 = now_ns();
                if (pread(fd, buf, 4096, off) != 4096) perror("pread locality");
                lat_arr[i] = (now_ns() - t0) / 1000.0;
            }
            stats_t st = calc_stats(lat_arr, n_c);
            fprintf(stderr, "  Zone %5" PRIu64 " Span %6" PRIu64 " KiB: mean=%7.1f us, p10=%7.1f us, p50=%7.1f us, p90=%7.1f us\n",
                    z, spans_kb[si], st.mean_us, st.p10_us, st.p50_us, st.p90_us);
            fprintf(out, "    %s{\"zone\":%" PRIu64 ",\"span_kib\":%" PRIu64 ",\"lat\":",
                    first_c ? "" : ",", z, spans_kb[si]);
            print_stats_json(out, &st);
            fprintf(out, "}\n");
            first_c = 0;
        }
    }
    fprintf(out, "  ],\n");
    fflush(out);

    /* =========================================================================
     * TEST D: Seek Distance Curves (Read, Cached Write, DSYNC Media Write, RMW)
     * Prepare target zones so every seek-target zone has at least 16 MiB written!
     * ========================================================================= */
    fprintf(stderr, "=== TEST D: Full-Stroke Seek Distance & PMR/SMR R/W Turnaround Curves ===\n");
    const uint64_t seek_dz[] = {
        0, 1, 2, 4, 8, 16, 32, 64, 128, 256, 512,
        1024, 2048, 4096, 8192, 16384, 24000, 32768, 42000, 51500
    };
    const int n_dz = sizeof(seek_dz) / sizeof(seek_dz[0]);
    const uint64_t anchor_smr = 530; /* Near OD of SMR */

    /* Ensure anchor_smr + dZ has 8 MiB of written media so reads NEVER hit unwritten fast-path */
    for (int di = 0; di < n_dz; di++) {
        uint64_t tz = anchor_smr + seek_dz[di];
        if (tz >= TOTAL_ZONES) tz = TOTAL_ZONES - 1;
        zone_op(fd, BLKRESETZONE, tz, 1, NULL);
        for (int c = 0; c < 8; c++) {
            if (pwrite(fd, buf, io_1m, tz * ZONE_BYTES + (uint64_t)c * io_1m) != (ssize_t)io_1m) {
                perror("prep seek target zone");
                return 1;
            }
        }
    }
    /* Also prep Zone 0 and PMR target zones with 8 MiB written */
    const uint64_t pmr_dz[] = {0, 1, 2, 4, 8, 16, 32, 64, 128, 256, 520};
    const int n_pmr_dz = sizeof(pmr_dz) / sizeof(pmr_dz[0]);
    for (int di = 0; di < n_pmr_dz; di++) {
        uint64_t tz = pmr_dz[di];
        for (int c = 0; c < 8; c++) {
            pwrite(fd, buf, io_1m, tz * ZONE_BYTES + (uint64_t)c * io_1m);
        }
    }
    fsync(fd);

    /* D1: Read-to-Read Seek Distance Curve across full disk (anchor=530 <-> 530+dZ) */
    fprintf(out, "  \"read_seek_curve\": [\n");
    const int n_seek_iter = 160;
    for (int di = 0; di < n_dz; di++) {
        uint64_t za = anchor_smr;
        uint64_t zb = anchor_smr + seek_dz[di];
        if (zb >= TOTAL_ZONES) zb = TOTAL_ZONES - 1;
        uint64_t actual_dz = zb - za;

        pread(fd, buf, 4096, za * ZONE_BYTES);
        for (int i = 0; i < n_seek_iter; i++) {
            uint64_t zcur = (i & 1) ? zb : za;
            /* Random 4K within 4 MiB..8 MiB window to defeat controller read cache while staying local to zone start */
            uint64_t off = zcur * ZONE_BYTES + (1024ULL + (xorshift64(&rng) % 1024ULL)) * 4096ULL;
            uint64_t t0 = now_ns();
            if (pread(fd, buf, 4096, off) != 4096) perror("pread seek");
            lat_arr[i] = (now_ns() - t0) / 1000.0;
        }
        stats_t st = calc_stats(lat_arr, n_seek_iter);
        fprintf(stderr, "  [Read Seek] dZ=%5" PRIu64 " (%6.2f TB): mean=%7.1f us, p10=%7.1f us, p50=%7.1f us, p90=%7.1f us\n",
                actual_dz, (actual_dz * ZONE_BYTES) / 1e12, st.mean_us, st.p10_us, st.p50_us, st.p90_us);
        fprintf(out, "    {\"dz\":%" PRIu64 ",\"span_tb\":%.4f,\"lat\":",
                actual_dz, (actual_dz * ZONE_BYTES) / 1e12);
        print_stats_json(out, &st);
        fprintf(out, "}%s\n", (di + 1 < n_dz) ? "," : "");
    }
    fprintf(out, "  ],\n");

    /* D2: SMR Media-Synced Write Seek Distance Curve (O_DSYNC 4K append ping-pong za <-> zb) */
    fprintf(out, "  \"smr_dsync_write_seek_curve\": [\n");
    const int n_wseek_iter = 80;
    /* Reset target zones and track write pointers locally! */
    for (int di = 0; di < n_dz; di++) {
        uint64_t za = anchor_smr;
        uint64_t zb = anchor_smr + seek_dz[di];
        if (zb >= TOTAL_ZONES) zb = TOTAL_ZONES - 1;
        uint64_t actual_dz = zb - za;

        zone_op(fd, BLKRESETZONE, za, 1, NULL);
        if (zb != za) zone_op(fd, BLKRESETZONE, zb, 1, NULL);
        fsync(fd);

        uint64_t wpa = za * ZONE_BYTES;
        uint64_t wpb = zb * ZONE_BYTES;

        for (int i = 0; i < n_wseek_iter; i++) {
            uint64_t off;
            if (zb == za) {
                off = wpa;
                wpa += 4096;
            } else if (i & 1) {
                off = wpb;
                wpb += 4096;
            } else {
                off = wpa;
                wpa += 4096;
            }
            uint64_t t0 = now_ns();
            if (pwrite(fd_dsync, buf, 4096, off) != 4096) {
                perror("pwrite dsync seek");
                return 1;
            }
            lat_arr[i] = (now_ns() - t0) / 1000.0;
        }
        stats_t st = calc_stats(lat_arr, n_wseek_iter);
        fprintf(stderr, "  [SMR DSYNC Write Seek] dZ=%5" PRIu64 ": mean=%7.1f us, p10=%7.1f us, p50=%7.1f us, p90=%7.1f us\n",
                actual_dz, st.mean_us, st.p10_us, st.p50_us, st.p90_us);
        fprintf(out, "    {\"dz\":%" PRIu64 ",\"span_tb\":%.4f,\"lat\":",
                actual_dz, (actual_dz * ZONE_BYTES) / 1e12);
        print_stats_json(out, &st);
        fprintf(out, "}%s\n", (di + 1 < n_dz) ? "," : "");
    }
    fprintf(out, "  ],\n");

    /* D3: PMR Random Write Latency (Cached WCE=1 vs O_DSYNC, 4KiB aligned vs 512B RMW) */
    fprintf(stderr, "=== TEST D3: PMR 4KiB vs 512B Alignment & Write Cache Physics ===\n");
    uint8_t *buf512 = NULL;
    posix_memalign((void **)&buf512, 4096, 4096);
    memcpy(buf512, buf, 4096);

    /* PMR 4K random write cached (WCE=1) across Zone 0..10 */
    fsync(fd);
    for (int i = 0; i < 200; i++) {
        uint64_t off = (xorshift64(&rng) % (10ULL * 65536ULL)) * 4096ULL;
        uint64_t t0 = now_ns();
        if (pwrite(fd, buf, 4096, off) != 4096) perror("pmr 4k wce");
        lat_arr[i] = (now_ns() - t0) / 1000.0;
    }
    stats_t pmr_4k_wce = calc_stats(lat_arr, 200);
    fsync(fd);

    /* PMR 4K random write O_DSYNC across Zone 0..10 */
    for (int i = 0; i < 100; i++) {
        uint64_t off = (xorshift64(&rng) % (10ULL * 65536ULL)) * 4096ULL;
        uint64_t t0 = now_ns();
        if (pwrite(fd_dsync, buf, 4096, off) != 4096) perror("pmr 4k dsync");
        lat_arr[i] = (now_ns() - t0) / 1000.0;
    }
    stats_t pmr_4k_dsync = calc_stats(lat_arr, 100);

    /* PMR 512B unaligned random write cached & O_DSYNC across Zone 0..10 (512e RMW!) */
    for (int i = 0; i < 200; i++) {
        uint64_t off = ((xorshift64(&rng) % (10ULL * 65536ULL)) * 8ULL + 1ULL) * 512ULL;
        uint64_t t0 = now_ns();
        if (pwrite(fd, buf512, 512, off) != 512) perror("pmr 512b wce");
        lat_arr[i] = (now_ns() - t0) / 1000.0;
    }
    stats_t pmr_512_wce = calc_stats(lat_arr, 200);
    fsync(fd);

    for (int i = 0; i < 80; i++) {
        uint64_t off = ((xorshift64(&rng) % (10ULL * 65536ULL)) * 8ULL + 1ULL) * 512ULL;
        uint64_t t0 = now_ns();
        if (pwrite(fd_dsync, buf512, 512, off) != 512) perror("pmr 512b dsync");
        lat_arr[i] = (now_ns() - t0) / 1000.0;
    }
    stats_t pmr_512_dsync = calc_stats(lat_arr, 80);

    /* Verify SMR 512B write rejection (zone_write_granularity = 4096) */
    zone_op(fd, BLKRESETZONE, 600, 1, NULL);
    ssize_t smr_512_rc = pwrite(fd, buf512, 512, 600ULL * ZONE_BYTES);
    int smr_512_errno = (smr_512_rc < 0) ? errno : 0;

    fprintf(stderr, "  PMR 4K WCE p50=%.1f us | PMR 4K DSYNC p50=%.1f us | PMR 512B WCE p50=%.1f us | PMR 512B DSYNC p50=%.1f us | SMR 512B rc=%zd (errno=%d)\n",
            pmr_4k_wce.p50_us, pmr_4k_dsync.p50_us, pmr_512_wce.p50_us, pmr_512_dsync.p50_us, smr_512_rc, smr_512_errno);

    fprintf(out, "  \"pmr_alignment_and_cache\": {\n    \"pmr_4k_wce\": ");
    print_stats_json(out, &pmr_4k_wce);
    fprintf(out, ",\n    \"pmr_4k_dsync\": ");
    print_stats_json(out, &pmr_4k_dsync);
    fprintf(out, ",\n    \"pmr_512b_wce\": ");
    print_stats_json(out, &pmr_512_wce);
    fprintf(out, ",\n    \"pmr_512b_dsync\": ");
    print_stats_json(out, &pmr_512_dsync);
    fprintf(out, ",\n    \"smr_512b_write_rc\": %zd, \"smr_512b_errno\": %d\n  },\n", smr_512_rc, smr_512_errno);

    /* =========================================================================
     * TEST E: Zone Management Latencies & Concurrent Open-Zone Scaling
     * ========================================================================= */
    fprintf(stderr, "=== TEST E: Zone Management Operations & Multi-Open-Zone Scaling ===\n");
    uint64_t z_mgmt_base = 3000;
    zone_op(fd, BLKRESETZONE, z_mgmt_base, 60, NULL);
    fsync(fd);

    /* 1. Reset Empty Zone */
    for (int i = 0; i < 20; i++) {
        uint64_t lns = 0;
        zone_op(fd, BLKRESETZONE, z_mgmt_base + i, 1, &lns);
        lat_arr[i] = lns / 1000.0;
    }
    stats_t z_reset_empty = calc_stats(lat_arr, 20);

    /* 2. Explicit Open Zone */
    for (int i = 0; i < 20; i++) {
        uint64_t lns = 0;
        zone_op(fd, BLKOPENZONE, z_mgmt_base + i, 1, &lns);
        lat_arr[i] = lns / 1000.0;
    }
    stats_t z_open_lat = calc_stats(lat_arr, 20);

    /* Write 4 MiB into those 20 open zones */
    for (int i = 0; i < 20; i++) {
        pwrite(fd, buf, 4 * 1024 * 1024, (z_mgmt_base + i) * ZONE_BYTES);
    }
    fsync(fd);

    /* 3. Explicit Close Zone */
    for (int i = 0; i < 20; i++) {
        uint64_t lns = 0;
        zone_op(fd, BLKCLOSEZONE, z_mgmt_base + i, 1, &lns);
        lat_arr[i] = lns / 1000.0;
    }
    stats_t z_close_lat = calc_stats(lat_arr, 20);

    /* 4. Reset Non-Empty Closed Zone */
    for (int i = 0; i < 10; i++) {
        uint64_t lns = 0;
        zone_op(fd, BLKRESETZONE, z_mgmt_base + i, 1, &lns);
        lat_arr[i] = lns / 1000.0;
    }
    stats_t z_reset_nonempty = calc_stats(lat_arr, 10);

    /* 5. Finish Partially-Written Zone (zones 10..19 still have 4 MiB written!) */
    for (int i = 10; i < 20; i++) {
        uint64_t lns = 0;
        zone_op(fd, BLKFINISHZONE, z_mgmt_base + i, 1, &lns);
        lat_arr[i - 10] = lns / 1000.0;
    }
    stats_t z_finish_lat = calc_stats(lat_arr, 10);

    /* 6. Test max_open_zones = 128 enforcement (open 128 zones, then try 129th!) */
    uint64_t z_open_test = 3100;
    zone_op(fd, BLKRESETZONE, z_open_test, 135, NULL);
    int opened_ok = 0;
    int open_129_rc = 0, open_129_errno = 0;
    for (int i = 0; i < 129; i++) {
        int rc = zone_op(fd, BLKOPENZONE, z_open_test + i, 1, NULL);
        if (rc == 0) {
            opened_ok++;
        } else {
            open_129_rc = rc;
            open_129_errno = errno;
            break;
        }
    }
    zone_op(fd, BLKCLOSEZONE, z_open_test, 135, NULL);
    zone_op(fd, BLKRESETZONE, z_open_test, 135, NULL);

    fprintf(stderr, "  Zone Reset(empty)=%.1f us, Reset(nonempty)=%.1f us, Open=%.1f us, Close=%.1f us, Finish=%.1f us | Opened=%d before err(rc=%d, errno=%d: %s)\n",
            z_reset_empty.p50_us, z_reset_nonempty.p50_us, z_open_lat.p50_us, z_close_lat.p50_us, z_finish_lat.p50_us,
            opened_ok, open_129_rc, open_129_errno, strerror(open_129_errno));

    fprintf(out, "  \"zone_mgmt\": {\n    \"reset_empty\": ");
    print_stats_json(out, &z_reset_empty);
    fprintf(out, ",\n    \"reset_nonempty\": ");
    print_stats_json(out, &z_reset_nonempty);
    fprintf(out, ",\n    \"open\": ");
    print_stats_json(out, &z_open_lat);
    fprintf(out, ",\n    \"close\": ");
    print_stats_json(out, &z_close_lat);
    fprintf(out, ",\n    \"finish_partial\": ");
    print_stats_json(out, &z_finish_lat);
    fprintf(out, ",\n    \"max_open_tested_ok\": %d, \"open_129_errno\": %d\n  },\n", opened_ok, open_129_errno);

    /* 7. Multi-Open-Zone Concurrent Append Throughput (K = 1, 2, 4, 8, 16, 32, 64, 128)
     * Round-robin 256 KiB writes across K contiguous SMR zones (total 512 MiB per K + fsync) */
    const int k_list[] = {1, 2, 4, 8, 16, 32, 64, 128};
    const int n_k = sizeof(k_list) / sizeof(k_list[0]);
    const size_t io_256k = 256 * 1024;
    const size_t total_multi_bytes = 512ULL * 1024ULL * 1024ULL; /* 512 MiB */
    uint64_t z_multi_base = 3500;

    fprintf(out, "  \"multi_open_zone_write\": [\n");
    for (int ki = 0; ki < n_k; ki++) {
        int K = k_list[ki];
        zone_op(fd, BLKRESETZONE, z_multi_base, K + 2, NULL);
        fsync(fd);

        uint64_t *wps = calloc(K, sizeof(uint64_t));
        for (int j = 0; j < K; j++) {
            wps[j] = (z_multi_base + (uint64_t)j) * ZONE_BYTES;
        }

        int total_ios = (int)(total_multi_bytes / io_256k); /* 2048 IOs */
        uint64_t t0 = now_ns();
        for (int io_i = 0; io_i < total_ios; io_i++) {
            int zslot = io_i % K;
            /* If K=1, 512 MiB spans 2 sequential zones */
            if (K == 1 && wps[0] >= (z_multi_base + 1) * ZONE_BYTES && wps[0] == (z_multi_base + 1) * ZONE_BYTES) {
                /* seamless sequential continuation into z_multi_base + 1 */
            }
            if (pwrite(fd, buf, io_256k, wps[zslot]) != (ssize_t)io_256k) {
                perror("multi_zone pwrite");
                return 1;
            }
            wps[zslot] += io_256k;
        }
        uint64_t t_nosync = now_ns();
        fsync(fd);
        uint64_t t_end = now_ns();
        free(wps);

        double mib_s = 512.0 / ((t_end - t0) / 1e9);
        double nosync_mib_s = 512.0 / ((t_nosync - t0) / 1e9);
        fprintf(stderr, "  [Multi-Open-Zone 256K RR] K=%3d open zones: sustained=%6.2f MiB/s (nosync=%6.2f MiB/s)\n",
                K, mib_s, nosync_mib_s);
        fprintf(out, "    {\"open_zones\":%d,\"chunk_kib\":256,\"sustained_mib_s\":%.3f,\"nosync_mib_s\":%.3f}%s\n",
                K, mib_s, nosync_mib_s, (ki + 1 < n_k) ? "," : "");
        fflush(out);
    }
    fprintf(out, "  ]\n}\n");
    fclose(out);

    free(lat_arr);
    free(buf512);
    free(buf);
    close(fd_dsync);
    close(fd);
    fprintf(stderr, "=== ALL PHYSICS PROBES COMPLETE -> %s ===\n", json_path);
    return 0;
}

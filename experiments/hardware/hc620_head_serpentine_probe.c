/*
 * hc620_head_serpentine_probe.c
 * Characterizes consecutive-zone per-head adaptive BPI, serpentine head/cylinder
 * topology, and dirty SYNCHRONIZE CACHE -> adjacent FUA turnaround on /dev/sdc
 * (HGST Ultrastar DC HC620 HSH721414ALE6M0).
 *
 * Resets all probed SMR zones before exit so /dev/sdc is left clean.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/blkzoned.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define SECTOR_SIZE      512ULL
#define ZONE_SECTORS     524288ULL
#define ZONE_BYTES       (ZONE_SECTORS * SECTOR_SIZE)
#define EXPECTED_SECTORS 27344764928ULL
#define PMR_ZONES        524ULL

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

static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static void verify_hc620_safety(const char *dev_path) {
    if (strcmp(dev_path, "/dev/sdc") != 0) {
        fprintf(stderr, "SAFETY ABORT: Only /dev/sdc allowed, got %s\n", dev_path);
        exit(2);
    }
    char buf[256] = {0};
    FILE *f = fopen("/sys/block/sdc/device/model", "r");
    if (!f || !fgets(buf, sizeof(buf), f)) {
        fprintf(stderr, "SAFETY ABORT: Cannot read /sys/block/sdc/device/model\n");
        exit(2);
    }
    fclose(f);
    if (strncmp(buf, "HSH721414ALE6M0", 15) != 0) {
        fprintf(stderr, "SAFETY ABORT: Unexpected model '%s'\n", buf);
        exit(2);
    }
    f = fopen("/sys/block/sdc/size", "r");
    if (!f || !fgets(buf, sizeof(buf), f)) {
        fprintf(stderr, "SAFETY ABORT: Cannot read /sys/block/sdc/size\n");
        exit(2);
    }
    fclose(f);
    if (strtoull(buf, NULL, 10) != EXPECTED_SECTORS) {
        fprintf(stderr, "SAFETY ABORT: Unexpected sector count '%s'\n", buf);
        exit(2);
    }
}

static int reset_zones(int fd, uint64_t z_start, uint64_t nr_zones) {
    struct blk_zone_range zr = {
        .sector = z_start * ZONE_SECTORS,
        .nr_sectors = nr_zones * ZONE_SECTORS,
    };
    return ioctl(fd, BLKRESETZONE, &zr);
}

typedef struct {
    double read_steady_mib_s;
    double write_steady_mib_s;
    double read_p50_us;
    double write_p50_us;
} zone_bw_t;

static zone_bw_t probe_zone_32m(int fd, uint8_t *buf, uint64_t z) {
    const size_t io_sz = 1024 * 1024;
    const int n_chunks = 32; /* 32 MiB (~16-24 physical tracks) */
    double w_us[32], r_us[32];
    uint64_t base = z * ZONE_BYTES;

    if (z >= PMR_ZONES) {
        if (reset_zones(fd, z, 1) != 0) {
            perror("BLKRESETZONE");
            exit(1);
        }
    } else {
        if (pread(fd, buf, 4096, (off_t)base) < 0) perror("pmr pre-seek");
    }
    fsync(fd);

    for (int c = 0; c < n_chunks; c++) {
        uint64_t t0 = now_ns();
        if (pwrite(fd, buf, io_sz, (off_t)(base + (uint64_t)c * io_sz)) != (ssize_t)io_sz) {
            perror("pwrite 1m");
            exit(1);
        }
        w_us[c] = (now_ns() - t0) / 1000.0;
    }
    fsync(fd);

    if (pread(fd, buf, 4096, (off_t)base) < 0) perror("pre-read seek");
    for (int c = 0; c < n_chunks; c++) {
        uint64_t t0 = now_ns();
        if (pread(fd, buf, io_sz, (off_t)(base + (uint64_t)c * io_sz)) != (ssize_t)io_sz) {
            perror("pread 1m");
            exit(1);
        }
        r_us[c] = (now_ns() - t0) / 1000.0;
    }

    /* Steady-state window chunks [6..29] (24 MiB) excludes initial seek & WCE burst */
    double r_sum_us = 0.0, w_sum_us = 0.0;
    double r_sub[24], w_sub[24];
    for (int i = 0; i < 24; i++) {
        r_sub[i] = r_us[6 + i];
        w_sub[i] = w_us[6 + i];
        r_sum_us += r_sub[i];
        w_sum_us += w_sub[i];
    }
    qsort(r_sub, 24, sizeof(double), cmp_double);
    qsort(w_sub, 24, sizeof(double), cmp_double);

    zone_bw_t out = {
        .read_steady_mib_s  = 24.0 / (r_sum_us / 1e6),
        .write_steady_mib_s = 24.0 / (w_sum_us / 1e6),
        .read_p50_us        = r_sub[12],
        .write_p50_us       = w_sub[12],
    };
    return out;
}

int main(int argc, char **argv) {
    const char *dev = "/dev/sdc";
    const char *out_path = (argc > 1) ? argv[1] : "/tmp/hc620_head_serpentine.json";
    verify_hc620_safety(dev);

    int fd = open(dev, O_RDWR | O_DIRECT);
    if (fd < 0) {
        perror("open /dev/sdc");
        return 1;
    }

    size_t buf_sz = 2 * 1024 * 1024;
    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, 4096, buf_sz) != 0) abort();
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < buf_sz / 8; i++) {
        ((uint64_t *)buf)[i] = xorshift64(&rng);
    }

    FILE *out = fopen(out_path, "w");
    if (!out) { perror(out_path); return 1; }
    fprintf(out, "{\n");

    /* 1. Intra-zone uniformity check across all 256 MiB of Zone 15000 (8 x 32 MiB sub-windows) */
    fprintf(stderr, "=== 1. Intra-zone 256 MiB sub-window BPI check (Zone 15000) ===\n");
    if (reset_zones(fd, 15000, 1) != 0) { perror("reset 15000"); return 1; }
    fsync(fd);
    uint64_t z15k_base = 15000ULL * ZONE_BYTES;
    for (int c = 0; c < 256; c++) {
        if (pwrite(fd, buf, 1048576, (off_t)(z15k_base + (uint64_t)c * 1048576ULL)) != 1048576) {
            perror("z15k pwrite"); return 1;
        }
    }
    fsync(fd);
    if (pread(fd, buf, 4096, (off_t)z15k_base) < 0) perror("z15k pread0");
    fprintf(out, "  \"intrazone_15000_sub32m_mib_s\": [");
    for (int w = 0; w < 8; w++) {
        uint64_t t0 = now_ns();
        for (int c = 0; c < 32; c++) {
            int idx = w * 32 + c;
            if (pread(fd, buf, 1048576, (off_t)(z15k_base + (uint64_t)idx * 1048576ULL)) != 1048576) {
                perror("z15k pread"); return 1;
            }
        }
        double mib_s = 32.0 / ((now_ns() - t0) / 1e9);
        fprintf(out, "%s%.3f", w ? ", " : "", mib_s);
        fprintf(stderr, "  sub32m[%d] = %.2f MiB/s\n", w, mib_s);
    }
    fprintf(out, "],\n");
    reset_zones(fd, 15000, 1);

    /* 2. Consecutive-zone sweeps at OD (524..571), Mid-Outer (14984..15031), and 74% (38984..39015) */
    struct { const char *name; uint64_t start; uint32_t count; } windows[3] = {
        {"od_524_571",       524,   48},
        {"mid_14984_15031",  14984, 48},
        {"coloc_38984_39015",38984, 32},
    };
    fprintf(out, "  \"consecutive_windows\": {\n");
    for (int wi = 0; wi < 3; wi++) {
        fprintf(stderr, "=== 2.%d Consecutive sweep %s (%u zones) ===\n",
                wi + 1, windows[wi].name, windows[wi].count);
        fprintf(out, "    \"%s\": [\n", windows[wi].name);
        for (uint32_t j = 0; j < windows[wi].count; j++) {
            uint64_t z = windows[wi].start + j;
            zone_bw_t zb = probe_zone_32m(fd, buf, z);
            fprintf(out,
                    "      {\"zone\":%" PRIu64 ",\"read_mib_s\":%.3f,\"write_mib_s\":%.3f,"
                    "\"read_p50_us\":%.2f,\"write_p50_us\":%.2f}%s\n",
                    z, zb.read_steady_mib_s, zb.write_steady_mib_s,
                    zb.read_p50_us, zb.write_p50_us,
                    (j + 1 < windows[wi].count) ? "," : "");
            fprintf(stderr, "  z=%5" PRIu64 ": R=%6.2f MiB/s (p50=%.1f us)  W=%6.2f MiB/s\n",
                    z, zb.read_steady_mib_s, zb.read_p50_us, zb.write_steady_mib_s);
        }
        fprintf(out, "    ]%s\n", (wi < 2) ? "," : "");
    }
    fprintf(out, "  },\n");

    /* 3. Adjacent-zone uncached 4K positioning curve: Zone 14984 <-> Zone (14984 + dz) for dz = 1..36 */
    fprintf(stderr, "=== 3. Adjacent-zone uncached 4K positioning (14984 <-> 14984+dz, dz=1..36) ===\n");
    fprintf(out, "  \"adjacent_zone_seeks_14984\": [\n");
    for (uint32_t dz = 1; dz <= 36; dz++) {
        const int n_pairs = 40;
        double lats[80];
        /* Evict read cache once before each dz, then step backward by 512 KiB so forward RA never hits */
        for (int e = 0; e < 36; e++) {
            uint64_t elba = (uint64_t)(10 + e) * ZONE_BYTES + (uint64_t)dz * 65536ULL;
            if (pread(fd, buf, 4096, (off_t)elba) < 0) { /* ignore */ }
        }
        for (int p = 0; p < n_pairs; p++) {
            uint64_t off_a = (28ULL * 1048576ULL) - (uint64_t)p * 524288ULL + ((xorshift64(&rng) % 64ULL) * 4096ULL);
            uint64_t off_b = (28ULL * 1048576ULL) - (uint64_t)p * 524288ULL + ((xorshift64(&rng) % 64ULL) * 4096ULL);
            uint64_t addr_a = 14984ULL * ZONE_BYTES + off_a;
            uint64_t addr_b = (14984ULL + dz) * ZONE_BYTES + off_b;

            if (pread(fd, buf, 4096, (off_t)addr_a) != 4096) perror("seek pread a");
            uint64_t t0 = now_ns();
            if (pread(fd, buf, 4096, (off_t)addr_b) != 4096) perror("seek pread b");
            lats[2 * p] = (now_ns() - t0) / 1000.0;

            uint64_t t1 = now_ns();
            if (pread(fd, buf, 4096, (off_t)addr_a) != 4096) perror("seek pread a2");
            lats[2 * p + 1] = (now_ns() - t1) / 1000.0;
        }
        qsort(lats, 2 * n_pairs, sizeof(double), cmp_double);
        double sum = 0.0;
        for (int i = 0; i < 2 * n_pairs; i++) sum += lats[i];
        double mean_us = sum / (2 * n_pairs);
        double min_us = lats[0];
        double p50_us = lats[n_pairs];
        fprintf(out,
                "    {\"dz\":%u,\"mean_us\":%.2f,\"min_us\":%.2f,\"p50_us\":%.2f}%s\n",
                dz, mean_us, min_us, p50_us, (dz < 36) ? "," : "");
        fprintf(stderr, "  dz=%2u: mean=%7.1f us  min=%6.1f us  p50=%7.1f us\n",
                dz, mean_us, min_us, p50_us);
    }
    fprintf(out, "  ],\n");

    /* Clean up all probed SMR windows immediately! */
    for (int wi = 0; wi < 3; wi++) {
        reset_zones(fd, windows[wi].start, windows[wi].count);
    }

    /* 4. Dirty SYNCHRONIZE CACHE + adjacent FUA checkpoint commit timing on PMR Zone 1 */
    fprintf(stderr, "=== 4. Dirty Flush & Adjacent FUA Commit Turnaround (PMR Zone 1) ===\n");
    double flush_only_us[80], flush_plus_fua_us[80];
    uint64_t pmr_base = 1ULL * ZONE_BYTES; /* sector 524288 */
    for (int i = 0; i < 80; i++) {
        uint64_t off = (uint64_t)(i % 16) * 65536ULL;
        if (pread(fd, buf, 4096, (off_t)(pmr_base + off)) < 0) perror("pmr align");
        uint64_t t0 = now_ns();
        if (pwrite(fd, buf, 8192, (off_t)(pmr_base + off + 4096ULL)) != 8192) perror("pmr w8k");
        if (fdatasync(fd) != 0) perror("fdatasync");
        flush_only_us[i] = (now_ns() - t0) / 1000.0;
    }
    for (int i = 0; i < 80; i++) {
        uint64_t off = (uint64_t)(i % 16) * 65536ULL;
        struct iovec iov = { .iov_base = buf, .iov_len = 4096 };
        if (pread(fd, buf, 4096, (off_t)(pmr_base + off)) < 0) perror("pmr align2");
        uint64_t t0 = now_ns();
        if (pwrite(fd, buf, 8192, (off_t)(pmr_base + off + 4096ULL)) != 8192) perror("pmr w8k");
        if (fdatasync(fd) != 0) perror("fdatasync");
        if (pwritev2(fd, &iov, 1, (off_t)(pmr_base + off + 12288ULL), RWF_DSYNC) != 4096) perror("fua 4k");
        flush_plus_fua_us[i] = (now_ns() - t0) / 1000.0;
    }
    qsort(flush_only_us, 80, sizeof(double), cmp_double);
    qsort(flush_plus_fua_us, 80, sizeof(double), cmp_double);
    double fl_mean = 0.0, flfua_mean = 0.0;
    for (int i = 0; i < 80; i++) { fl_mean += flush_only_us[i]; flfua_mean += flush_plus_fua_us[i]; }
    fl_mean /= 80.0;
    flfua_mean /= 80.0;
    fprintf(out,
            "  \"pmr_flush_fua_turnaround\": {\n"
            "    \"dirty_8k_flush_mean_us\": %.2f,\n"
            "    \"dirty_8k_flush_p50_us\": %.2f,\n"
            "    \"dirty_8k_flush_plus_adj_fua_mean_us\": %.2f,\n"
            "    \"dirty_8k_flush_plus_adj_fua_p50_us\": %.2f,\n"
            "    \"adj_fua_delta_mean_us\": %.2f\n"
            "  }\n}\n",
            fl_mean, flush_only_us[40], flfua_mean, flush_plus_fua_us[40], flfua_mean - fl_mean);
    fprintf(stderr, "  dirty_8k_flush mean=%.1f us (p50=%.1f us), +adj_fua mean=%.1f us (delta=%.1f us)\n",
            fl_mean, flush_only_us[40], flfua_mean, flfua_mean - fl_mean);

    fclose(out);
    free(buf);
    close(fd);
    return 0;
}

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ZONE_BYTES (256ULL * 1024ULL * 1024ULL)
#define EXPECTED_SECTORS 27344764928ULL

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return (*s = x);
}

static void print_dist(FILE *out, const char *label, uint64_t za, uint64_t zb, double *arr, int n, int comma) {
    qsort(arr, n, sizeof(double), cmp_double);
    double sum = 0;
    for (int i = 0; i < n; i++) sum += arr[i];
    double mean = sum / n;
    fprintf(stderr, "  %-22s %5" PRIu64 " <-> %5" PRIu64 " (dZ=%5" PRIu64 "): mean=%7.1f us, p10=%7.1f us, p50=%7.1f us, p90=%7.1f us\n",
            label, za, zb, (zb > za ? zb - za : za - zb),
            mean, arr[(int)(0.10*(n-1))], arr[(int)(0.50*(n-1))], arr[(int)(0.90*(n-1))]);
    fprintf(out, "    {\"type\":\"%s\",\"za\":%" PRIu64 ",\"zb\":%" PRIu64 ",\"dz\":%" PRIu64
                 ",\"mean_us\":%.2f,\"min_us\":%.2f,\"p10_us\":%.2f,\"p50_us\":%.2f,\"p90_us\":%.2f,\"max_us\":%.2f}%s\n",
            label, za, zb, (zb > za ? zb - za : za - zb),
            mean, arr[0], arr[(int)(0.10*(n-1))], arr[(int)(0.50*(n-1))], arr[(int)(0.90*(n-1))], arr[n-1],
            comma ? "," : "");
}

int main(void) {
    char m[128] = {0};
    FILE *mf = fopen("/sys/block/sdc/device/model", "r");
    if (!mf || !fgets(m, sizeof(m), mf) || strncmp(m, "HSH721414ALE6M0", 15) != 0) return 1;
    fclose(mf);

    int fd = open("/dev/sdc", O_RDWR | O_DIRECT);
    if (fd < 0) { perror("open"); return 1; }

    uint8_t *buf = NULL;
    posix_memalign((void **)&buf, 4096, 1024 * 1024);
    memset(buf, 0xA5, 1024 * 1024);

    /* All of these zones ALREADY have full 256 MiB written from Test A! */
    const uint64_t smr_targets[] = {
        524, 530, 1000, 2500, 5000, 7500, 10000, 12500, 15000, 17500,
        20000, 22500, 25000, 27500, 30000, 35000, 40000, 45000, 50000, 52150
    };
    const int n_smr = sizeof(smr_targets) / sizeof(smr_targets[0]);
    const int N = 160;
    double lat[256];
    uint64_t rng = 0x987654321ABCDEF1ULL;

    FILE *out = fopen("/root/hc620_uncached_seek.json", "w");
    fprintf(out, "{\n  \"uncached_read_seeks\": [\n");
    fprintf(stderr, "=== UNCACHED FULL-256MB-SPAN READ SEEK CURVE (Zone 524 <-> Zone B) ===\n");

    for (int ti = 0; ti < n_smr; ti++) {
        uint64_t za = 524, zb = smr_targets[ti];
        for (int i = 0; i < N; i++) {
            uint64_t z = (i & 1) ? zb : za;
            /* Random 4K across full 256 MiB zone (65536 blocks) -> 512 MiB working set defeats DRAM read cache */
            uint64_t off = z * ZONE_BYTES + (xorshift64(&rng) % 65536ULL) * 4096ULL;
            uint64_t t0 = now_ns();
            if (pread(fd, buf, 4096, off) != 4096) perror("pread");
            lat[i] = (now_ns() - t0) / 1000.0;
        }
        print_dist(out, "smr_od_to_z", za, zb, lat, N, 1);
    }

    /* Cross-region PMR <-> SMR X-ray pairs (Zones 0, 260, 523 already have full 256 MiB written!) */
    const uint64_t pairs[][2] = {
        {0, 260}, {0, 523}, {260, 523},
        {0, 524}, {260, 524}, {523, 524},
        {0, 25000}, {260, 25000}, {523, 25000},
        {0, 52150}, {260, 52150}, {523, 52150},
        {25000, 52150}
    };
    const int n_pairs = sizeof(pairs) / sizeof(pairs[0]);
    fprintf(stderr, "=== PMR <-> SMR RADIAL X-RAY SEEK PAIRS ===\n");
    for (int pi = 0; pi < n_pairs; pi++) {
        uint64_t za = pairs[pi][0], zb = pairs[pi][1];
        for (int i = 0; i < N; i++) {
            uint64_t z = (i & 1) ? zb : za;
            uint64_t off = z * ZONE_BYTES + (xorshift64(&rng) % 65536ULL) * 4096ULL;
            uint64_t t0 = now_ns();
            if (pread(fd, buf, 4096, off) != 4096) perror("pread");
            lat[i] = (now_ns() - t0) / 1000.0;
        }
        print_dist(out, "xray_pair", za, zb, lat, N, (pi + 1 < n_pairs));
    }
    fprintf(out, "  ],\n");

    /* Write-back cache burst saturation probe in PMR Zone 10..40 (128 KiB random writes) */
    fprintf(stderr, "=== WRITE-BACK CACHE BURST SATURATION (128 KiB Random Writes in PMR) ===\n");
    fprintf(out, "  \"wce_burst_profile\": [\n");
    fsync(fd);
    sleep(1);
    const int total_burst_ios = 1024; /* 128 MiB total in 128 KiB random writes */
    for (int b = 0; b < 16; b++) { /* 16 windows of 64 IOs = 8 MiB per window */
        for (int i = 0; i < 64; i++) {
            uint64_t z = 10 + (xorshift64(&rng) % 30ULL);
            uint64_t blk = (xorshift64(&rng) % 2048ULL) * (128ULL * 1024ULL);
            uint64_t t0 = now_ns();
            if (pwrite(fd, buf, 128 * 1024, z * ZONE_BYTES + blk) != 128 * 1024) perror("pwrite wce");
            lat[i] = (now_ns() - t0) / 1000.0;
        }
        char wname[32];
        snprintf(wname, sizeof(wname), "wce_mb_%d_%d", b * 8, (b + 1) * 8);
        print_dist(out, wname, b * 8, (b + 1) * 8, lat, 64, (b < 15));
    }
    uint64_t tf0 = now_ns();
    fsync(fd);
    double final_flush_ms = (now_ns() - tf0) / 1e6;
    fprintf(stderr, "  Final fsync after 128 MiB random PMR writes: %.2f ms\n", final_flush_ms);
    fprintf(out, "  ],\n  \"wce_final_flush_ms\": %.2f\n}\n", final_flush_ms);

    fclose(out);
    free(buf);
    close(fd);
    return 0;
}

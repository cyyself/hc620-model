/*
 * replay_hc620_trace.c
 * Replays captured Linux kernel block_rq_issue filesystem traces (F2FS, Btrfs,
 * ZoneFS, Ext4) directly against real /dev/sdc (HGST HC620 HSH721414ALE6M0) or
 * QEMU ZBC devices, using libhddsim's exact 256->52156 radial zone mapping.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/blkzoned.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define ZONE_SECTORS 524288ULL
#define MAX_COMPACT_ZONES 256U

typedef enum {
    TOP_READ = 0,
    TOP_WRITE,
    TOP_WRITE_FUA,
    TOP_FLUSH,
    TOP_ZRESET,
} trace_op_t;

typedef struct {
    trace_op_t op;
    uint32_t   czone;
    uint64_t   off_sec;
    uint32_t   nr_sec;
} trace_ev_t;

static uint32_t map_compact_to_hc620(uint32_t z, bool map_52156) {
    if (!map_52156) return z;
    if (z < 16U) return z;
    uint32_t idx = z - 16U;
    uint32_t b = idx / 48U;
    uint32_t j = idx % 48U;
    static const uint32_t anchors[5] = { 600U, 13000U, 26324U, 38984U, 52106U };
    if (b >= 5U) b = 4U;
    return anchors[b] + j;
}

static int read_sysfs_trimmed(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return -1;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return 0;
}

static void verify_real_sdc_safety(const char *dev) {
    if (strcmp(dev, "/dev/sdc") != 0) {
        fprintf(stderr, "SAFETY ABORT: --real-sdc requires exact /dev/sdc (got '%s')\n", dev);
        exit(2);
    }
    char model[128] = {0}, sz[128] = {0};
    if (read_sysfs_trimmed("/sys/block/sdc/device/model", model, sizeof(model)) < 0 ||
        read_sysfs_trimmed("/sys/block/sdc/size", sz, sizeof(sz)) < 0) {
        fprintf(stderr, "SAFETY ABORT: cannot read /sys/block/sdc sysfs identity\n");
        exit(2);
    }
    if (strcmp(model, "HSH721414ALE6M0") != 0 || strcmp(sz, "27344764928") != 0) {
        fprintf(stderr, "SAFETY ABORT: /dev/sdc mismatch model='%s' size='%s'\n", model, sz);
        exit(2);
    }
}

static void push_ev(trace_ev_t **arr, size_t *n, size_t *cap, trace_ev_t ev) {
    if (*n >= *cap) {
        size_t ncap = *cap ? (*cap * 2U) : 4096U;
        trace_ev_t *na = realloc(*arr, ncap * sizeof(trace_ev_t));
        if (!na) abort();
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*n)++] = ev;
}

static size_t parse_trace_file(const char *path, trace_ev_t **out_evs) {
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        exit(1);
    }
    trace_ev_t *evs = NULL;
    size_t n = 0, cap = 0;
    char line[1024];

    while (fgets(line, sizeof(line), f)) {
        char *p = strstr(line, "block_rq_issue:");
        if (!p) continue;
        p += strlen("block_rq_issue:");
        while (*p == ' ') p++;

        unsigned maj = 0, mino = 0;
        char rwbs[32] = {0};
        unsigned long long nbytes = 0, sector = 0;
        unsigned nr_sec = 0;

        /* Format: "<maj>,<min> <rwbs> <bytes> (...) <sector> + <nr_sec>" */
        int consumed = 0;
        if (sscanf(p, "%u,%u %31s %llu %n", &maj, &mino, rwbs, &nbytes, &consumed) < 4) {
            continue;
        }
        char *par = strchr(p + consumed, ')');
        if (!par) continue;
        if (sscanf(par + 1, " %llu + %u", &sector, &nr_sec) < 2) {
            continue;
        }

        uint32_t cz = (uint32_t)(sector / ZONE_SECTORS);
        uint64_t off = sector % ZONE_SECTORS;
        if (cz >= MAX_COMPACT_ZONES && rwbs[0] != 'F') continue;

        bool has_z = (strchr(rwbs, 'Z') != NULL);
        bool has_w = (strchr(rwbs, 'W') != NULL);
        bool has_r = (strchr(rwbs, 'R') != NULL);
        bool has_f = (strchr(rwbs, 'F') != NULL);

        if (has_z) {
            push_ev(&evs, &n, &cap, (trace_ev_t){ .op = TOP_ZRESET, .czone = cz, .off_sec = 0, .nr_sec = 0 });
        } else if (has_w && nr_sec > 0) {
            /* Linux rwbs: "FFW..." has preflush + write + FUA; "WF..." has write + FUA */
            if (strncmp(rwbs, "FF", 2) == 0) {
                push_ev(&evs, &n, &cap, (trace_ev_t){ .op = TOP_FLUSH });
            }
            push_ev(&evs, &n, &cap, (trace_ev_t){
                .op = has_f ? TOP_WRITE_FUA : TOP_WRITE,
                .czone = cz, .off_sec = off, .nr_sec = nr_sec
            });
        } else if (has_f && nr_sec == 0) {
            push_ev(&evs, &n, &cap, (trace_ev_t){ .op = TOP_FLUSH });
        } else if (has_r && nr_sec > 0) {
            push_ev(&evs, &n, &cap, (trace_ev_t){
                .op = TOP_READ, .czone = cz, .off_sec = off, .nr_sec = nr_sec
            });
        }
    }
    fclose(f);

    /* Sort same-zone SWR writes within each flush/reset epoch by ascending off_sec
     * to eliminate multi-CPU ftrace timestamp inversion on multi-queue virtio-scsi! */
    size_t ep_start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || evs[i].op == TOP_FLUSH || evs[i].op == TOP_ZRESET) {
            for (size_t a = ep_start; a < i; a++) {
                if ((evs[a].op != TOP_WRITE && evs[a].op != TOP_WRITE_FUA) || evs[a].czone < 16U) continue;
                for (size_t b = a + 1; b < i; b++) {
                    if ((evs[b].op == TOP_WRITE || evs[b].op == TOP_WRITE_FUA) &&
                        evs[b].czone == evs[a].czone && evs[b].off_sec < evs[a].off_sec) {
                        trace_ev_t tmp = evs[a];
                        evs[a] = evs[b];
                        evs[b] = tmp;
                    }
                }
            }
            ep_start = i + 1;
        }
    }

    *out_evs = evs;
    return n;
}

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <dev> <trace_file> [--real-sdc] [--map-52156]\n", argv[0]);
        return 1;
    }
    const char *dev = argv[1];
    const char *trace_path = argv[2];
    bool real_sdc = false, map_52156 = false;
    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--real-sdc") == 0) { real_sdc = true; map_52156 = true; }
        else if (strcmp(argv[i], "--map-52156") == 0) map_52156 = true;
    }
    if (real_sdc) {
        verify_real_sdc_safety(dev);
    }

    trace_ev_t *evs = NULL;
    size_t n_evs = parse_trace_file(trace_path, &evs);
    if (n_evs == 0) {
        fprintf(stderr, "Empty trace: %s\n", trace_path);
        return 1;
    }

    int fd = open(dev, O_RDWR | O_DIRECT);
    if (fd < 0) {
        perror(dev);
        return 1;
    }

    size_t max_buf = 4U * 1024U * 1024U;
    for (size_t i = 0; i < n_evs; i++) {
        size_t nb = (size_t)evs[i].nr_sec * 512U;
        if (nb > max_buf) max_buf = nb;
    }
    void *iobuf = NULL;
    if (posix_memalign(&iobuf, 4096, max_buf) != 0) abort();
    memset(iobuf, 0x5a, max_buf);

    /* Analyze initial SWR zone WP state required before Event #0 */
    bool touched_swr[MAX_COMPACT_ZONES] = {false};
    bool seen_write_or_rst[MAX_COMPACT_ZONES] = {false};
    uint64_t init_wp_off[MAX_COMPACT_ZONES] = {0};
    uint64_t max_rd_before_mod[MAX_COMPACT_ZONES] = {0};

    for (size_t i = 0; i < n_evs; i++) {
        uint32_t cz = evs[i].czone;
        if (cz < 16U || cz >= MAX_COMPACT_ZONES) continue;
        if (evs[i].op == TOP_READ) {
            touched_swr[cz] = true;
            if (!seen_write_or_rst[cz]) {
                uint64_t end_off = (evs[i].off_sec + evs[i].nr_sec + 7ULL) & ~7ULL;
                if (end_off > max_rd_before_mod[cz]) max_rd_before_mod[cz] = end_off;
            }
        } else if (evs[i].op == TOP_ZRESET) {
            touched_swr[cz] = true;
            if (!seen_write_or_rst[cz]) {
                seen_write_or_rst[cz] = true;
                init_wp_off[cz] = max_rd_before_mod[cz];
            }
        } else if (evs[i].op == TOP_WRITE || evs[i].op == TOP_WRITE_FUA) {
            touched_swr[cz] = true;
            if (!seen_write_or_rst[cz]) {
                seen_write_or_rst[cz] = true;
                init_wp_off[cz] = evs[i].off_sec;
                if (max_rd_before_mod[cz] > init_wp_off[cz]) {
                    init_wp_off[cz] = max_rd_before_mod[cz];
                }
            }
        }
    }
    for (uint32_t cz = 16U; cz < MAX_COMPACT_ZONES; cz++) {
        if (touched_swr[cz] && !seen_write_or_rst[cz]) {
            init_wp_off[cz] = max_rd_before_mod[cz];
        }
    }

    uint64_t cur_wp[MAX_COMPACT_ZONES] = {0};
    for (uint32_t cz = 16U; cz < MAX_COMPACT_ZONES; cz++) {
        if (!touched_swr[cz]) continue;
        uint32_t pz = map_compact_to_hc620(cz, map_52156);
        struct blk_zone_range zr = { .sector = (uint64_t)pz * ZONE_SECTORS, .nr_sectors = ZONE_SECTORS };
        if (ioctl(fd, BLKRESETZONE, &zr) < 0) {
            perror("BLKRESETZONE prep");
            return 1;
        }
        uint64_t rem = init_wp_off[cz];
        uint64_t off = 0;
        while (rem > 0) {
            uint64_t step = (rem > 2048ULL) ? 2048ULL : rem;
            ssize_t w = pwrite(fd, iobuf, (size_t)step * 512U,
                               (off_t)(((uint64_t)pz * ZONE_SECTORS + off) * 512ULL));
            if (w != (ssize_t)(step * 512U)) {
                perror("prep pwrite");
                return 1;
            }
            off += step;
            rem -= step;
        }
        cur_wp[cz] = init_wp_off[cz];
    }

    /* Settle WCE and evict read lookahead cache before starting timed replay */
    if (fdatasync(fd) < 0) perror("prep fdatasync");
    for (uint32_t k = 0; k < 40U; k++) {
        uint64_t evict_lba = 15ULL * ZONE_SECTORS + (uint64_t)k * 4096ULL;
        if (pread(fd, iobuf, 4096, (off_t)(evict_lba * 512ULL)) < 0) { /* ignore */ }
    }

    uint64_t n_rd = 0, n_wr = 0, n_fua = 0, n_fl = 0, n_zr = 0;
    uint64_t rd_sec = 0, wr_sec = 0;

    double t0 = mono_sec();
    for (size_t i = 0; i < n_evs; i++) {
        trace_ev_t e = evs[i];
        uint32_t pz = map_compact_to_hc620(e.czone, map_52156);
        uint64_t lba = (uint64_t)pz * ZONE_SECTORS + e.off_sec;

        if (e.op == TOP_FLUSH) {
            if (fdatasync(fd) < 0) { perror("fdatasync"); return 1; }
            n_fl++;
        } else if (e.op == TOP_ZRESET) {
            struct blk_zone_range zr = { .sector = (uint64_t)pz * ZONE_SECTORS, .nr_sectors = ZONE_SECTORS };
            if (ioctl(fd, BLKRESETZONE, &zr) < 0) { perror("BLKRESETZONE"); return 1; }
            if (e.czone >= 16U) cur_wp[e.czone] = 0;
            n_zr++;
        } else if (e.op == TOP_READ) {
            ssize_t r = pread(fd, iobuf, (size_t)e.nr_sec * 512U, (off_t)(lba * 512ULL));
            if (r != (ssize_t)((size_t)e.nr_sec * 512U)) { perror("pread"); return 1; }
            n_rd++;
            rd_sec += e.nr_sec;
        } else if (e.op == TOP_WRITE || e.op == TOP_WRITE_FUA) {
            if (e.czone >= 16U) {
                /* Keep SWR sequential if trace skipped or overlapped due to kernel bio merge/split */
                if (e.off_sec > cur_wp[e.czone]) {
                    uint64_t gap = e.off_sec - cur_wp[e.czone];
                    uint64_t goff = cur_wp[e.czone];
                    while (gap > 0) {
                        uint64_t st = (gap > 2048ULL) ? 2048ULL : gap;
                        uint64_t glba = (uint64_t)pz * ZONE_SECTORS + goff;
                        if (pwrite(fd, iobuf, (size_t)st * 512U, (off_t)(glba * 512ULL)) != (ssize_t)(st * 512U)) {
                            perror("gap pwrite");
                            return 1;
                        }
                        goff += st;
                        gap -= st;
                    }
                    cur_wp[e.czone] = e.off_sec;
                } else if (e.off_sec < cur_wp[e.czone]) {
                    lba = (uint64_t)pz * ZONE_SECTORS + cur_wp[e.czone];
                }
            }
            struct iovec iov = { .iov_base = iobuf, .iov_len = (size_t)e.nr_sec * 512U };
            ssize_t w = pwritev2(fd, &iov, 1, (off_t)(lba * 512ULL),
                                 (e.op == TOP_WRITE_FUA) ? RWF_DSYNC : 0);
            if (w != (ssize_t)((size_t)e.nr_sec * 512U)) {
                fprintf(stderr, "pwritev2 failed at ev %zu (cz=%u pz=%u off=%" PRIu64 " wp=%" PRIu64 " nr=%u): %s\n",
                        i, e.czone, pz, e.off_sec, cur_wp[e.czone], e.nr_sec, strerror(errno));
                return 1;
            }
            if (e.czone >= 16U) cur_wp[e.czone] = (lba % ZONE_SECTORS) + e.nr_sec;
            if (e.op == TOP_WRITE_FUA) n_fua++; else n_wr++;
            wr_sec += e.nr_sec;
        }
    }
    /* Final fdatasync ensures settled hardware completion matches --settle! */
    if (fdatasync(fd) < 0) { perror("final fdatasync"); return 1; }
    double elapsed_ms = (mono_sec() - t0) * 1000.0;

    printf("{\"trace\":\"%s\",\"dev\":\"%s\",\"elapsed_ms\":%.3f,"
           "\"rd_cmds\":%" PRIu64 ",\"wr_cmds\":%" PRIu64 ",\"fua_cmds\":%" PRIu64 ","
           "\"flush_cmds\":%" PRIu64 ",\"zreset_cmds\":%" PRIu64 ","
           "\"rd_mib\":%.3f,\"wr_mib\":%.3f}\n",
           trace_path, dev, elapsed_ms,
           n_rd, n_wr, n_fua, n_fl, n_zr,
           (double)rd_sec * 512.0 / 1048576.0,
           (double)wr_sec * 512.0 / 1048576.0);

    free(iobuf);
    free(evs);
    close(fd);
    return 0;
}

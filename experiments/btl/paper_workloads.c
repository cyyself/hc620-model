/*
 * experiments/btl/paper_workloads.c
 *
 * Multi-threaded POSIX / O_DIRECT storage benchmark suite implementing
 * canonical USENIX FAST / OSDI / SOSP storage paper workloads:
 *   1. varmail    (Filebench Varmail: 16 threads, 16K files, create/append/fsync/read/unlink)
 *   2. fileserver (Filebench Fileserver: 16 threads, 128K files, delalloc create/append/read/unlink)
 *   3. webserver  (Filebench Webserver: 16 threads, Zipfian 16-64K static asset reads + log append)
 *   4. oltp       (Orthus FAST'21 / TPC-B 8K Page Engine: 8 readers + Group WAL DSYNC + Checkpointer)
 *   5. lsm        (ZNS+ OSDI'21 / RocksDB: WAL DSYNC + L0 SST flushes + 4-way 256K compaction + TRIM + YCSB GET)
 *   6. chunked    (Cloud EBS / BitTorrent: fallocate + random 64K chunk fill + 256K seq verify read)
 *
 * Outputs structured JSON metrics (throughput, ops/s, p50/p99 latency, wall_ms).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static void drop_page_cache(void) {
    sync();
    int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
    if (fd >= 0) {
        ssize_t w = write(fd, "3\n", 2);
        (void)w;
        close(fd);
    }
}

static uint64_t run_fitrim(const char *mnt) {
    int fd = open(mnt, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 0;
    struct fstrim_range r = { .start = 0, .len = UINT64_MAX, .minlen = 4096 };
    uint64_t trimmed = 0;
    if (ioctl(fd, FITRIM, &r) == 0) trimmed = r.len;
    close(fd);
    return trimmed;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void fill_det_buf(void *buf, size_t len, uint64_t seed) {
    uint64_t *p = (uint64_t *)buf;
    size_t n = len / 8;
    for (size_t i = 0; i < n; i++) {
        p[i] = xorshift64(&seed);
    }
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int pwrite_all(int fd, const void *buf, size_t len, uint64_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = pwrite(fd, p, len, (off_t)off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        p += n;
        off += (uint64_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int pread_all(int fd, void *buf, size_t len, uint64_t off) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = pread(fd, p, len, (off_t)off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) break;
        p += n;
        off += (uint64_t)n;
        len -= (size_t)n;
    }
    return 0;
}

/* Precomputed Zipfian CDF sampler */
typedef struct {
    uint32_t n;
    double  *cdf;
} zipf_gen_t;

static void zipf_init(zipf_gen_t *z, uint32_t n, double s) {
    z->n = n;
    z->cdf = malloc((size_t)n * sizeof(double));
    double sum = 0.0;
    for (uint32_t i = 0; i < n; i++) {
        sum += 1.0 / pow((double)(i + 1U), s);
        z->cdf[i] = sum;
    }
    for (uint32_t i = 0; i < n; i++) z->cdf[i] /= sum;
}

static uint32_t zipf_sample(const zipf_gen_t *z, uint64_t *rng) {
    double u = (double)(xorshift64(rng) & 0xffffffffffffULL) / (double)0x1000000000000ULL;
    uint32_t lo = 0, hi = z->n - 1U;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (z->cdf[mid] < u) lo = mid + 1U;
        else hi = mid;
    }
    /* Scramble rank with multiplicative bijection so hot items aren't all at index 0..10 */
    return (lo * 2654435761U) % z->n;
}

static void zipf_free(zipf_gen_t *z) {
    free(z->cdf);
}

/* =========================================================================
 * 1. Filebench Varmail (16 threads, 16 KiB mean file, create/append/fsync/read/delete)
 * ========================================================================= */
#define VARMAIL_THREADS 16
#define VARMAIL_SLOTS_PER_TH 40

typedef struct {
    const char *dir;
    uint32_t    tid;
    uint32_t    iters;
    uint64_t   *lats_ns;
    uint64_t    bytes_rw;
} varmail_arg_t;

static void *varmail_worker(void *arg) {
    varmail_arg_t *a = (varmail_arg_t *)arg;
    uint64_t rng = 0x123456789abcdef1ULL ^ ((uint64_t)(a->tid + 1U) * 0x9e3779b97f4a7c15ULL);
    uint8_t *wbuf = malloc(32768);
    uint8_t *rbuf = malloc(65536);
    fill_det_buf(wbuf, 32768, rng);

    char sub[512], p1[640], p2[640];
    snprintf(sub, sizeof(sub), "%s/t%u", a->dir, a->tid);
    int dfd = open(sub, O_RDONLY | O_DIRECTORY);

    for (uint32_t i = 0; i < a->iters; i++) {
        uint64_t t0 = mono_ns();
        uint32_t victim = (uint32_t)(xorshift64(&rng) % VARMAIL_SLOTS_PER_TH);
        snprintf(p1, sizeof(p1), "%s/m_%u.eml", sub, victim);
        unlink(p1);

        /* Create + 16K..24K write + fsync */
        size_t sz1 = 12288U + (size_t)((xorshift64(&rng) % 4U) * 4096U); /* 12-24 KiB */
        int fd = open(p1, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd >= 0) {
            write_all(fd, wbuf, sz1);
            fsync(fd);
            close(fd);
            a->bytes_rw += sz1;
        }
        if (dfd >= 0 && (i % 4U == 0U)) fsync(dfd);

        /* Read + 8K append + fsync on a second slot */
        uint32_t target = (victim + 7U) % VARMAIL_SLOTS_PER_TH;
        snprintf(p2, sizeof(p2), "%s/m_%u.eml", sub, target);
        fd = open(p2, O_RDWR | O_CREAT, 0644);
        if (fd >= 0) {
            ssize_t nr = read(fd, rbuf, 65536);
            if (nr > 0) a->bytes_rw += (uint64_t)nr;
            struct stat st;
            if (fstat(fd, &st) == 0 && st.st_size > 49152) {
                if (ftruncate(fd, 16384) == 0) lseek(fd, 0, SEEK_END);
            } else {
                lseek(fd, 0, SEEK_END);
            }
            write_all(fd, wbuf, 8192);
            fsync(fd);
            close(fd);
            a->bytes_rw += 8192;
        }
        a->lats_ns[i] = mono_ns() - t0;
    }
    if (dfd >= 0) close(dfd);
    free(wbuf);
    free(rbuf);
    return NULL;
}

static int run_varmail(const char *root_dir, uint32_t iters_per_th) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/varmail", root_dir);
    mkdir(dir, 0755);

    uint8_t *init_buf = malloc(16384);
    fill_det_buf(init_buf, 16384, 0xfeedULL);
    for (uint32_t t = 0; t < VARMAIL_THREADS; t++) {
        char sub[560];
        snprintf(sub, sizeof(sub), "%s/t%u", dir, t);
        mkdir(sub, 0755);
        for (uint32_t s = 0; s < VARMAIL_SLOTS_PER_TH; s++) {
            char fp[640];
            snprintf(fp, sizeof(fp), "%s/m_%u.eml", sub, s);
            int fd = open(fp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (fd >= 0) { write_all(fd, init_buf, 16384); close(fd); }
        }
    }
    free(init_buf);
    run_fitrim(root_dir);
    drop_page_cache();

    pthread_t ths[VARMAIL_THREADS];
    varmail_arg_t args[VARMAIL_THREADS];
    uint32_t total_ops = VARMAIL_THREADS * iters_per_th;
    uint64_t *all_lats = calloc(total_ops, sizeof(uint64_t));

    uint64_t t_start = mono_ns();
    for (uint32_t t = 0; t < VARMAIL_THREADS; t++) {
        args[t] = (varmail_arg_t){
            .dir = dir, .tid = t, .iters = iters_per_th,
            .lats_ns = all_lats + (size_t)t * iters_per_th, .bytes_rw = 0
        };
        pthread_create(&ths[t], NULL, varmail_worker, &args[t]);
    }
    uint64_t tot_bytes = 0;
    for (uint32_t t = 0; t < VARMAIL_THREADS; t++) {
        pthread_join(ths[t], NULL);
        tot_bytes += args[t].bytes_rw;
    }
    uint64_t trimmed = run_fitrim(root_dir);
    uint64_t t_end = mono_ns();
    uint64_t wall_ns = t_end - t_start;

    qsort(all_lats, total_ops, sizeof(uint64_t), cmp_u64);
    double wall_s = (double)wall_ns / 1e9;
    printf("{\"workload\":\"varmail\",\"t_start_ns\":%llu,\"t_end_ns\":%llu,\"ops\":%u,\"wall_ms\":%.2f,\"ops_per_s\":%.2f,"
           "\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"rw_mib\":%.2f,\"trimmed_mib\":%.2f}\n",
           (unsigned long long)t_start, (unsigned long long)t_end,
           total_ops, wall_s * 1e3, (double)total_ops / wall_s,
           (double)all_lats[total_ops / 2] / 1e6,
           (double)all_lats[(total_ops * 99) / 100] / 1e6,
           (double)tot_bytes / 1048576.0, (double)trimmed / 1048576.0);
    free(all_lats);
    return 0;
}

/* =========================================================================
 * 2. Filebench Fileserver (16 threads, 64-256K files, buffered delalloc + read + unlink)
 * ========================================================================= */
#define FS_THREADS 16
#define FS_SLOTS_PER_TH 36

typedef struct {
    const char *dir;
    uint32_t    tid;
    uint32_t    iters;
    uint64_t   *lats_ns;
    uint64_t    bytes_rw;
} fileserver_arg_t;

static void *fileserver_worker(void *arg) {
    fileserver_arg_t *a = (fileserver_arg_t *)arg;
    uint64_t rng = 0xabcdef9876543211ULL ^ ((uint64_t)(a->tid + 1U) * 0x517cc1b727220a95ULL);
    uint8_t *wbuf = malloc(262144);
    uint8_t *rbuf = malloc(524288);
    fill_det_buf(wbuf, 262144, rng);

    char sub[512], p1[640], p2[640], p3[640];
    snprintf(sub, sizeof(sub), "%s/d%u", a->dir, a->tid);

    for (uint32_t i = 0; i < a->iters; i++) {
        uint64_t t0 = mono_ns();
        uint32_t s_new = (uint32_t)(xorshift64(&rng) % FS_SLOTS_PER_TH);
        uint32_t s_app = (s_new + 5U) % FS_SLOTS_PER_TH;
        uint32_t s_rd  = (s_new + 13U) % FS_SLOTS_PER_TH;

        /* 1. Delete old & create 64K..192K file (buffered delalloc) */
        snprintf(p1, sizeof(p1), "%s/f_%u.dat", sub, s_new);
        unlink(p1);
        size_t csz = 65536U + (size_t)((xorshift64(&rng) % 4U) * 32768U);
        int fd = open(p1, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd >= 0) {
            write_all(fd, wbuf, csz);
            close(fd);
            a->bytes_rw += csz;
        }

        /* 2. Append 32K..64K to another file */
        snprintf(p2, sizeof(p2), "%s/f_%u.dat", sub, s_app);
        fd = open(p2, O_CREAT | O_WRONLY | O_APPEND, 0644);
        if (fd >= 0) {
            size_t asz = 32768U + (size_t)((xorshift64(&rng) & 1ULL) * 32768U);
            write_all(fd, wbuf, asz);
            close(fd);
            a->bytes_rw += asz;
        }

        /* 3. Stat + Whole-file read */
        snprintf(p3, sizeof(p3), "%s/f_%u.dat", sub, s_rd);
        struct stat st;
        stat(p3, &st);
        fd = open(p3, O_RDONLY);
        if (fd >= 0) {
            for (;;) {
                ssize_t nr = read(fd, rbuf, 131072);
                if (nr <= 0) break;
                a->bytes_rw += (uint64_t)nr;
            }
            close(fd);
        }
        a->lats_ns[i] = mono_ns() - t0;
    }
    free(wbuf);
    free(rbuf);
    return NULL;
}

static int run_fileserver(const char *root_dir, uint32_t iters_per_th) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/fileserver", root_dir);
    mkdir(dir, 0755);

    uint8_t *init_buf = malloc(131072);
    fill_det_buf(init_buf, 131072, 0xcafeULL);
    for (uint32_t t = 0; t < FS_THREADS; t++) {
        char sub[560];
        snprintf(sub, sizeof(sub), "%s/d%u", dir, t);
        mkdir(sub, 0755);
        for (uint32_t s = 0; s < FS_SLOTS_PER_TH; s++) {
            char fp[640];
            snprintf(fp, sizeof(fp), "%s/f_%u.dat", sub, s);
            int fd = open(fp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (fd >= 0) { write_all(fd, init_buf, 131072); close(fd); }
        }
    }
    free(init_buf);
    run_fitrim(root_dir);
    drop_page_cache();

    pthread_t ths[FS_THREADS];
    fileserver_arg_t args[FS_THREADS];
    uint32_t total_ops = FS_THREADS * iters_per_th;
    uint64_t *all_lats = calloc(total_ops, sizeof(uint64_t));

    uint64_t t_start = mono_ns();
    for (uint32_t t = 0; t < FS_THREADS; t++) {
        args[t] = (fileserver_arg_t){
            .dir = dir, .tid = t, .iters = iters_per_th,
            .lats_ns = all_lats + (size_t)t * iters_per_th, .bytes_rw = 0
        };
        pthread_create(&ths[t], NULL, fileserver_worker, &args[t]);
    }
    uint64_t tot_bytes = 0;
    for (uint32_t t = 0; t < FS_THREADS; t++) {
        pthread_join(ths[t], NULL);
        tot_bytes += args[t].bytes_rw;
    }
    /* Force writeback of all buffered delalloc dirty extents + TRIM deleted extents */
    int mfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (mfd >= 0) { syncfs(mfd); close(mfd); }
    uint64_t trimmed = run_fitrim(root_dir);
    uint64_t t_end = mono_ns();
    uint64_t wall_ns = t_end - t_start;

    qsort(all_lats, total_ops, sizeof(uint64_t), cmp_u64);
    double wall_s = (double)wall_ns / 1e9;
    printf("{\"workload\":\"fileserver\",\"t_start_ns\":%llu,\"t_end_ns\":%llu,\"ops\":%u,\"wall_ms\":%.2f,\"ops_per_s\":%.2f,"
           "\"bw_mib_s\":%.2f,\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"rw_mib\":%.2f,\"trimmed_mib\":%.2f}\n",
           (unsigned long long)t_start, (unsigned long long)t_end,
           total_ops, wall_s * 1e3, (double)total_ops / wall_s,
           ((double)tot_bytes / 1048576.0) / wall_s,
           (double)all_lats[total_ops / 2] / 1e6,
           (double)all_lats[(total_ops * 99) / 100] / 1e6,
           (double)tot_bytes / 1048576.0, (double)trimmed / 1048576.0);
    free(all_lats);
    return 0;
}

/* =========================================================================
 * 3. Filebench Webserver (16 threads, 2,400 x 32K static files = 75 MiB > 64 MiB M10!)
 *    Uses O_DIRECT or posix_fadvise(DONTNEED) so reads hit block layer & Optane cache!
 * ========================================================================= */
#define WEB_THREADS 16
#define WEB_NFILES  2400U
#define WEB_DIRS    24U

typedef struct {
    const char      *dir;
    int              log_fd;
    const zipf_gen_t *zipf;
    uint32_t         tid;
    uint32_t         iters;
    uint64_t        *lats_ns;
    uint64_t         bytes_rd;
} webserver_arg_t;

static void *webserver_worker(void *arg) {
    webserver_arg_t *a = (webserver_arg_t *)arg;
    uint64_t rng = 0x7777111122223333ULL ^ ((uint64_t)(a->tid + 1U) * 0x94d049bb133111ebULL);
    void *rbuf = NULL;
    if (posix_memalign(&rbuf, 4096, 65536) != 0) return NULL;
    char logline[256];
    memset(logline, 'L', sizeof(logline));
    logline[sizeof(logline) - 1] = '\n';

    char fp[640];
    for (uint32_t i = 0; i < a->iters; i++) {
        uint64_t t0 = mono_ns();
        uint32_t fid = zipf_sample(a->zipf, &rng);
        snprintf(fp, sizeof(fp), "%s/w%u/doc_%u.html", a->dir, fid % WEB_DIRS, fid);
        int fd = open(fp, O_RDONLY | O_DIRECT);
        if (fd < 0) fd = open(fp, O_RDONLY);
        if (fd >= 0) {
            ssize_t nr = read(fd, rbuf, 65536);
            if (nr > 0) a->bytes_rd += (uint64_t)nr;
            close(fd);
        }
        if ((i % 8U) == 0U && a->log_fd >= 0) {
            ssize_t nw = write(a->log_fd, logline, sizeof(logline));
            (void)nw;
        }
        a->lats_ns[i] = mono_ns() - t0;
    }
    free(rbuf);
    return NULL;
}

static int run_webserver(const char *root_dir, uint32_t iters_per_th) {
    char dir[512], logp[560];
    snprintf(dir, sizeof(dir), "%s/webserver", root_dir);
    mkdir(dir, 0755);
    for (uint32_t d = 0; d < WEB_DIRS; d++) {
        char sub[560];
        snprintf(sub, sizeof(sub), "%s/w%u", dir, d);
        mkdir(sub, 0755);
    }

    uint8_t *wbuf = malloc(65536);
    fill_det_buf(wbuf, 65536, 0x8080ULL);
    for (uint32_t f = 0; f < WEB_NFILES; f++) {
        char fp[640];
        snprintf(fp, sizeof(fp), "%s/w%u/doc_%u.html", dir, f % WEB_DIRS, f);
        size_t sz = 16384U + (size_t)((f % 4U) * 8192U); /* 16, 24, 32, 40 KiB -> mean 28 KiB (~66 MiB) */
        int fd = open(fp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd >= 0) { write_all(fd, wbuf, sz); close(fd); }
    }
    free(wbuf);
    snprintf(logp, sizeof(logp), "%s/access.log", dir);
    int log_fd = open(logp, O_CREAT | O_WRONLY | O_APPEND, 0644);

    drop_page_cache();

    zipf_gen_t zg;
    zipf_init(&zg, WEB_NFILES, 1.15);

    /* Short warm-up pass so Zipfian hot subset populates LARC 2nd-hit cache */
    {
        pthread_t wths[WEB_THREADS];
        webserver_arg_t wargs[WEB_THREADS];
        uint64_t *wlats = calloc(WEB_THREADS * 30U, sizeof(uint64_t));
        for (uint32_t t = 0; t < WEB_THREADS; t++) {
            wargs[t] = (webserver_arg_t){
                .dir = dir, .log_fd = log_fd, .zipf = &zg, .tid = t,
                .iters = 30U, .lats_ns = wlats + t * 30U, .bytes_rd = 0
            };
            pthread_create(&wths[t], NULL, webserver_worker, &wargs[t]);
        }
        for (uint32_t t = 0; t < WEB_THREADS; t++) pthread_join(wths[t], NULL);
        free(wlats);
    }
    drop_page_cache();

    pthread_t ths[WEB_THREADS];
    webserver_arg_t args[WEB_THREADS];
    uint32_t total_ops = WEB_THREADS * iters_per_th;
    uint64_t *all_lats = calloc(total_ops, sizeof(uint64_t));

    uint64_t t_start = mono_ns();
    for (uint32_t t = 0; t < WEB_THREADS; t++) {
        args[t] = (webserver_arg_t){
            .dir = dir, .log_fd = log_fd, .zipf = &zg, .tid = t,
            .iters = iters_per_th, .lats_ns = all_lats + (size_t)t * iters_per_th, .bytes_rd = 0
        };
        pthread_create(&ths[t], NULL, webserver_worker, &args[t]);
    }
    uint64_t tot_rd = 0;
    for (uint32_t t = 0; t < WEB_THREADS; t++) {
        pthread_join(ths[t], NULL);
        tot_rd += args[t].bytes_rd;
    }
    if (log_fd >= 0) { fsync(log_fd); close(log_fd); }
    uint64_t t_end = mono_ns();
    uint64_t wall_ns = t_end - t_start;

    qsort(all_lats, total_ops, sizeof(uint64_t), cmp_u64);
    double wall_s = (double)wall_ns / 1e9;
    printf("{\"workload\":\"webserver\",\"t_start_ns\":%llu,\"t_end_ns\":%llu,\"ops\":%u,\"wall_ms\":%.2f,\"ops_per_s\":%.2f,"
           "\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"read_mib\":%.2f}\n",
           (unsigned long long)t_start, (unsigned long long)t_end,
           total_ops, wall_s * 1e3, (double)total_ops / wall_s,
           (double)all_lats[total_ops / 2] / 1e6,
           (double)all_lats[(total_ops * 99) / 100] / 1e6,
           (double)tot_rd / 1048576.0);
    free(all_lats);
    zipf_free(&zg);
    return 0;
}

/* =========================================================================
 * 4. OLTP / TPC-B 8 KiB Page Engine (128 MiB O_DIRECT DB + O_DSYNC WAL + Sorted Checkpointer)
 * ========================================================================= */
#define OLTP_THREADS    8
#define OLTP_DB_BYTES   (128ULL * 1024ULL * 1024ULL)
#define OLTP_PAGE_BYTES 8192U
#define OLTP_NPAGES     (uint32_t)(OLTP_DB_BYTES / OLTP_PAGE_BYTES)

typedef struct {
    int              db_fd;
    int              wal_fd;
    const zipf_gen_t *zipf;
    pthread_mutex_t *wal_mu;
    uint64_t        *wal_off;
    pthread_mutex_t *dirty_mu;
    uint32_t        *dirty_q;
    uint32_t        *dirty_cnt;
    bool            *stop_ckpt;
    uint32_t         tid;
    uint32_t         iters;
    uint64_t        *lats_ns;
} oltp_arg_t;

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void *oltp_ckpt_fn(void *arg) {
    oltp_arg_t *a = (oltp_arg_t *)arg;
    void *pbuf = NULL;
    if (posix_memalign(&pbuf, 4096, OLTP_PAGE_BYTES) != 0) return NULL;
    fill_det_buf(pbuf, OLTP_PAGE_BYTES, 0x55aa55aaULL);
    uint32_t batch[128];

    while (!*(volatile bool *)a->stop_ckpt) {
        usleep(25000);
        uint32_t n = 0;
        pthread_mutex_lock(a->dirty_mu);
        if (*a->dirty_cnt >= 32U) {
            n = (*a->dirty_cnt > 128U) ? 128U : *a->dirty_cnt;
            memcpy(batch, a->dirty_q, n * sizeof(uint32_t));
            *a->dirty_cnt -= n;
            memmove(a->dirty_q, a->dirty_q + n, (*a->dirty_cnt) * sizeof(uint32_t));
        }
        pthread_mutex_unlock(a->dirty_mu);

        if (n > 0) {
            /* Elevator-sort dirty 8 KiB pages by LBA before flushing (PostgreSQL checkpointer) */
            qsort(batch, n, sizeof(uint32_t), cmp_u32);
            for (uint32_t i = 0; i < n; i++) {
                if (i > 0 && batch[i] == batch[i - 1]) continue;
                pwrite_all(a->db_fd, pbuf, OLTP_PAGE_BYTES, (uint64_t)batch[i] * OLTP_PAGE_BYTES);
            }
            fdatasync(a->db_fd);
        }
    }
    free(pbuf);
    return NULL;
}

static void *oltp_worker(void *arg) {
    oltp_arg_t *a = (oltp_arg_t *)arg;
    uint64_t rng = 0x3141592653589793ULL ^ ((uint64_t)(a->tid + 1U) * 0xbf58476d1ce4e5b9ULL);
    void *pg_buf = NULL, *wal_buf = NULL;
    if (posix_memalign(&pg_buf, 4096, OLTP_PAGE_BYTES) != 0) return NULL;
    if (posix_memalign(&wal_buf, 4096, 4096) != 0) { free(pg_buf); return NULL; }
    fill_det_buf(wal_buf, 4096, rng);

    for (uint32_t i = 0; i < a->iters; i++) {
        uint64_t t0 = mono_ns();
        /* TPC-B transaction: read 2 Zipfian 8 KiB DB pages, dirty 1 page, append 4K O_DSYNC WAL */
        uint32_t p1 = zipf_sample(a->zipf, &rng);
        uint32_t p2 = zipf_sample(a->zipf, &rng);
        pread_all(a->db_fd, pg_buf, OLTP_PAGE_BYTES, (uint64_t)p1 * OLTP_PAGE_BYTES);
        pread_all(a->db_fd, pg_buf, OLTP_PAGE_BYTES, (uint64_t)p2 * OLTP_PAGE_BYTES);

        pthread_mutex_lock(a->dirty_mu);
        if (*a->dirty_cnt < 8192U) {
            a->dirty_q[(*a->dirty_cnt)++] = p1;
        }
        pthread_mutex_unlock(a->dirty_mu);

        uint64_t woff = __sync_fetch_and_add(a->wal_off, 4096ULL) % (32ULL * 1024ULL * 1024ULL);
        pwrite_all(a->wal_fd, wal_buf, 4096, woff);

        a->lats_ns[i] = mono_ns() - t0;
    }
    free(pg_buf);
    free(wal_buf);
    return NULL;
}

static int run_oltp(const char *root_dir, uint32_t iters_per_th) {
    char dir[512], dbp[560], walp[560];
    snprintf(dir, sizeof(dir), "%s/oltp", root_dir);
    mkdir(dir, 0755);
    snprintf(dbp, sizeof(dbp), "%s/tpcc_128m.db", dir);
    snprintf(walp, sizeof(walp), "%s/pg_wal.log", dir);

    void *z1m = NULL;
    if (posix_memalign(&z1m, 4096, 1048576) != 0) return 1;
    fill_det_buf(z1m, 1048576, 0x4242ULL);

    int db_fd = open(dbp, O_CREAT | O_RDWR | O_TRUNC | O_DIRECT, 0644);
    if (db_fd < 0) db_fd = open(dbp, O_CREAT | O_RDWR | O_TRUNC, 0644);
    for (uint32_t m = 0; m < 128U; m++) write_all(db_fd, z1m, 1048576);
    fsync(db_fd);

    int wal_fd = open(walp, O_CREAT | O_RDWR | O_TRUNC | O_DIRECT | O_DSYNC, 0644);
    if (wal_fd < 0) wal_fd = open(walp, O_CREAT | O_RDWR | O_TRUNC | O_DSYNC, 0644);
    for (uint32_t m = 0; m < 32U; m++) pwrite_all(wal_fd, z1m, 1048576, (uint64_t)m * 1048576ULL);
    fsync(wal_fd);
    free(z1m);
    drop_page_cache();

    zipf_gen_t zg;
    zipf_init(&zg, OLTP_NPAGES, 1.20);

    pthread_mutex_t wal_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t dirty_mu = PTHREAD_MUTEX_INITIALIZER;
    uint64_t wal_off = 0;
    uint32_t *dirty_q = malloc(8192U * sizeof(uint32_t));
    uint32_t dirty_cnt = 0;
    bool stop_ckpt = false;

    /* Warm Zipf hot working set briefly */
    {
        pthread_t wth[OLTP_THREADS];
        oltp_arg_t warg[OLTP_THREADS];
        uint64_t *wl = calloc(OLTP_THREADS * 20U, sizeof(uint64_t));
        for (uint32_t t = 0; t < OLTP_THREADS; t++) {
            warg[t] = (oltp_arg_t){
                .db_fd = db_fd, .wal_fd = wal_fd, .zipf = &zg, .wal_mu = &wal_mu,
                .wal_off = &wal_off, .dirty_mu = &dirty_mu, .dirty_q = dirty_q,
                .dirty_cnt = &dirty_cnt, .stop_ckpt = &stop_ckpt, .tid = t,
                .iters = 20U, .lats_ns = wl + t * 20U
            };
            pthread_create(&wth[t], NULL, oltp_worker, &warg[t]);
        }
        for (uint32_t t = 0; t < OLTP_THREADS; t++) pthread_join(wth[t], NULL);
        dirty_cnt = 0;
        free(wl);
    }

    pthread_t ths[OLTP_THREADS], ckpt_th;
    oltp_arg_t args[OLTP_THREADS];
    uint32_t total_ops = OLTP_THREADS * iters_per_th;
    uint64_t *all_lats = calloc(total_ops, sizeof(uint64_t));

    oltp_arg_t ck_arg = {
        .db_fd = db_fd, .wal_fd = wal_fd, .zipf = &zg, .wal_mu = &wal_mu,
        .wal_off = &wal_off, .dirty_mu = &dirty_mu, .dirty_q = dirty_q,
        .dirty_cnt = &dirty_cnt, .stop_ckpt = &stop_ckpt
    };

    uint64_t t_start = mono_ns();
    pthread_create(&ckpt_th, NULL, oltp_ckpt_fn, &ck_arg);
    for (uint32_t t = 0; t < OLTP_THREADS; t++) {
        args[t] = ck_arg;
        args[t].tid = t;
        args[t].iters = iters_per_th;
        args[t].lats_ns = all_lats + (size_t)t * iters_per_th;
        pthread_create(&ths[t], NULL, oltp_worker, &args[t]);
    }
    for (uint32_t t = 0; t < OLTP_THREADS; t++) pthread_join(ths[t], NULL);
    stop_ckpt = true;
    pthread_join(ckpt_th, NULL);
    fdatasync(db_fd);
    uint64_t t_end = mono_ns();
    uint64_t wall_ns = t_end - t_start;

    close(db_fd);
    close(wal_fd);
    qsort(all_lats, total_ops, sizeof(uint64_t), cmp_u64);
    double wall_s = (double)wall_ns / 1e9;
    printf("{\"workload\":\"oltp\",\"t_start_ns\":%llu,\"t_end_ns\":%llu,\"ops\":%u,\"wall_ms\":%.2f,\"tps\":%.2f,"
           "\"p50_ms\":%.3f,\"p99_ms\":%.3f}\n",
           (unsigned long long)t_start, (unsigned long long)t_end,
           total_ops, wall_s * 1e3, (double)total_ops / wall_s,
           (double)all_lats[total_ops / 2] / 1e6,
           (double)all_lats[(total_ops * 99) / 100] / 1e6);
    free(all_lats);
    free(dirty_q);
    zipf_free(&zg);
    return 0;
}

/* =========================================================================
 * 5. LSM-Tree (RocksDB / YCSB-A + 4-Way Multi-Stream SST Compaction + TRIM)
 * ========================================================================= */
#define LSM_N_L0        6U
#define LSM_SST_BYTES   (16ULL * 1024ULL * 1024ULL) /* 6 x 16 MiB = 96 MiB */
#define LSM_RD_THREADS  6U

typedef struct {
    int             *sst_fds;
    uint32_t         n_ssts;
    int              wal_fd;
    uint64_t        *wal_off;
    const zipf_gen_t *zipf;
    uint32_t         tid;
    uint32_t         iters;
    uint64_t        *lats_ns;
} lsm_worker_arg_t;

typedef struct {
    const char *dir;
    int        *l0_fds;
} lsm_compact_arg_t;

static void *lsm_compactor_fn(void *arg) {
    lsm_compact_arg_t *c = (lsm_compact_arg_t *)arg;
    /* Read 4 L0 SSTables (4 x 16 MiB = 64 MiB) in interleaved 256 KiB chunks
     * while writing 2 x 32 MiB L1 SSTables sequentially! */
    const size_t CHUNK = 262144U;
    void *rbuf = NULL, *wbuf = NULL;
    if (posix_memalign(&rbuf, 4096, CHUNK) != 0) return NULL;
    if (posix_memalign(&wbuf, 4096, CHUNK) != 0) { free(rbuf); return NULL; }

    char out0[640], out1[640];
    snprintf(out0, sizeof(out0), "%s/L1_0.sst", c->dir);
    snprintf(out1, sizeof(out1), "%s/L1_1.sst", c->dir);
    int ofd0 = open(out0, O_CREAT | O_RDWR | O_TRUNC | O_DIRECT, 0644);
    int ofd1 = open(out1, O_CREAT | O_RDWR | O_TRUNC | O_DIRECT, 0644);
    if (ofd0 < 0) ofd0 = open(out0, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (ofd1 < 0) ofd1 = open(out1, O_CREAT | O_RDWR | O_TRUNC, 0644);

    uint64_t out_off0 = 0, out_off1 = 0;
    for (uint64_t off = 0; off < LSM_SST_BYTES; off += CHUNK) {
        for (uint32_t s = 0; s < 4U; s++) {
            pread_all(c->l0_fds[s], rbuf, CHUNK, off);
            memcpy(wbuf, rbuf, CHUNK);
            if (((off / CHUNK) + s) & 1U) {
                pwrite_all(ofd0, wbuf, CHUNK, out_off0);
                out_off0 += CHUNK;
            } else {
                pwrite_all(ofd1, wbuf, CHUNK, out_off1);
                out_off1 += CHUNK;
            }
        }
    }
    fdatasync(ofd0);
    fdatasync(ofd1);
    close(ofd0);
    close(ofd1);
    free(rbuf);
    free(wbuf);
    return NULL;
}

static void *lsm_ycsb_worker(void *arg) {
    lsm_worker_arg_t *a = (lsm_worker_arg_t *)arg;
    uint64_t rng = 0x2718281828459045ULL ^ ((uint64_t)(a->tid + 1U) * 0x9e3779b97f4a7c15ULL);
    void *blk = NULL, *walb = NULL;
    if (posix_memalign(&blk, 4096, 4096) != 0) return NULL;
    if (posix_memalign(&walb, 4096, 4096) != 0) { free(blk); return NULL; }
    fill_det_buf(walb, 4096, rng);

    uint32_t data_blks_per_sst = (uint32_t)((LSM_SST_BYTES - 65536ULL) / 4096ULL);
    for (uint32_t i = 0; i < a->iters; i++) {
        uint64_t t0 = mono_ns();
        if ((i % 4U) == 0U) {
            /* YCSB PUT -> 4 KiB WAL O_DSYNC append */
            uint64_t woff = __sync_fetch_and_add(a->wal_off, 4096ULL) % (16ULL * 1024ULL * 1024ULL);
            pwrite_all(a->wal_fd, walb, 4096, woff);
        } else {
            /* YCSB Point GET -> Probe hot 64 KiB SST footer index/Bloom block + Zipfian 4 KiB data block */
            uint32_t key = zipf_sample(a->zipf, &rng);
            uint32_t sst_i = key % a->n_ssts;
            uint32_t idx_blk = (uint32_t)((LSM_SST_BYTES - 65536ULL) / 4096ULL) + (key & 15U);
            uint32_t dat_blk = key % data_blks_per_sst;
            pread_all(a->sst_fds[sst_i], blk, 4096, (uint64_t)idx_blk * 4096ULL);
            pread_all(a->sst_fds[sst_i], blk, 4096, (uint64_t)dat_blk * 4096ULL);
        }
        a->lats_ns[i] = mono_ns() - t0;
    }
    free(blk);
    free(walb);
    return NULL;
}

static int run_lsm(const char *root_dir, uint32_t iters_per_th) {
    char dir[512], walp[560];
    snprintf(dir, sizeof(dir), "%s/lsm", root_dir);
    mkdir(dir, 0755);

    void *buf256k = NULL;
    if (posix_memalign(&buf256k, 4096, 262144) != 0) return 1;
    fill_det_buf(buf256k, 262144, 0x15a7ULL);

    int sst_fds[LSM_N_L0];
    char sst_paths[LSM_N_L0][640];
    for (uint32_t s = 0; s < LSM_N_L0; s++) {
        snprintf(sst_paths[s], sizeof(sst_paths[s]), "%s/L0_%u.sst", dir, s);
        int fd = open(sst_paths[s], O_CREAT | O_RDWR | O_TRUNC | O_DIRECT, 0644);
        if (fd < 0) fd = open(sst_paths[s], O_CREAT | O_RDWR | O_TRUNC, 0644);
        for (uint64_t off = 0; off < LSM_SST_BYTES; off += 262144ULL) {
            pwrite_all(fd, buf256k, 262144, off);
        }
        fdatasync(fd);
        sst_fds[s] = fd;
    }

    snprintf(walp, sizeof(walp), "%s/rocks_wal.log", dir);
    int wal_fd = open(walp, O_CREAT | O_RDWR | O_TRUNC | O_DIRECT | O_DSYNC, 0644);
    if (wal_fd < 0) wal_fd = open(walp, O_CREAT | O_RDWR | O_TRUNC | O_DSYNC, 0644);
    for (uint64_t off = 0; off < 16ULL * 1024ULL * 1024ULL; off += 262144ULL) {
        pwrite_all(wal_fd, buf256k, 262144, off);
    }
    fdatasync(wal_fd);
    free(buf256k);
    run_fitrim(root_dir);
    drop_page_cache();

    uint32_t total_keys = LSM_N_L0 * 3900U;
    zipf_gen_t zg;
    zipf_init(&zg, total_keys, 1.18);
    uint64_t wal_off = 0;

    /* Warm SSTable Bloom/Index blocks + hot keys */
    {
        pthread_t wth[LSM_RD_THREADS];
        lsm_worker_arg_t wa[LSM_RD_THREADS];
        uint64_t *wl = calloc(LSM_RD_THREADS * 30U, sizeof(uint64_t));
        for (uint32_t t = 0; t < LSM_RD_THREADS; t++) {
            wa[t] = (lsm_worker_arg_t){
                .sst_fds = sst_fds, .n_ssts = LSM_N_L0, .wal_fd = wal_fd,
                .wal_off = &wal_off, .zipf = &zg, .tid = t, .iters = 30U,
                .lats_ns = wl + t * 30U
            };
            pthread_create(&wth[t], NULL, lsm_ycsb_worker, &wa[t]);
        }
        for (uint32_t t = 0; t < LSM_RD_THREADS; t++) pthread_join(wth[t], NULL);
        free(wl);
    }

    pthread_t comp_th, ths[LSM_RD_THREADS];
    lsm_compact_arg_t carg = { .dir = dir, .l0_fds = sst_fds };
    lsm_worker_arg_t args[LSM_RD_THREADS];
    uint32_t total_ops = LSM_RD_THREADS * iters_per_th;
    uint64_t *all_lats = calloc(total_ops, sizeof(uint64_t));

    uint64_t t_start = mono_ns();
    pthread_create(&comp_th, NULL, lsm_compactor_fn, &carg);
    for (uint32_t t = 0; t < LSM_RD_THREADS; t++) {
        args[t] = (lsm_worker_arg_t){
            .sst_fds = sst_fds, .n_ssts = LSM_N_L0, .wal_fd = wal_fd,
            .wal_off = &wal_off, .zipf = &zg, .tid = t, .iters = iters_per_th,
            .lats_ns = all_lats + (size_t)t * iters_per_th
        };
        pthread_create(&ths[t], NULL, lsm_ycsb_worker, &args[t]);
    }
    for (uint32_t t = 0; t < LSM_RD_THREADS; t++) pthread_join(ths[t], NULL);
    pthread_join(comp_th, NULL);

    /* Unlink obsolete compacted L0_0..L0_3 SSTables & issue FITRIM (64 MiB freed!) */
    for (uint32_t s = 0; s < LSM_N_L0; s++) close(sst_fds[s]);
    for (uint32_t s = 0; s < 4U; s++) unlink(sst_paths[s]);
    close(wal_fd);
    sync();
    uint64_t trimmed = run_fitrim(root_dir);
    uint64_t t_end = mono_ns();
    uint64_t wall_ns = t_end - t_start;

    qsort(all_lats, total_ops, sizeof(uint64_t), cmp_u64);
    double wall_s = (double)wall_ns / 1e9;
    printf("{\"workload\":\"lsm\",\"t_start_ns\":%llu,\"t_end_ns\":%llu,\"ops\":%u,\"wall_ms\":%.2f,\"ycsb_ops_s\":%.2f,"
           "\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"compacted_mib\":64.0,\"trimmed_mib\":%.2f}\n",
           (unsigned long long)t_start, (unsigned long long)t_end,
           total_ops, wall_s * 1e3, (double)total_ops / wall_s,
           (double)all_lats[total_ops / 2] / 1e6,
           (double)all_lats[(total_ops * 99) / 100] / 1e6,
           (double)trimmed / 1048576.0);
    free(all_lats);
    zipf_free(&zg);
    return 0;
}

/* =========================================================================
 * 6. Cloud Virtual Disk / BitTorrent Out-of-Order Chunk Fill + Seq Verify Read
 *    fallocates 64 MiB (32 superpages), writes 1,024 x 64 KiB chunks in random
 *    order, fsyncs, drops cache, then reads whole 64 MiB sequentially in 128 KiB reads!
 * ========================================================================= */
static int run_chunked(const char *root_dir, uint32_t file_mib) {
    if (file_mib < 16U) file_mib = 64U;
    char dir[512], fp[560];
    snprintf(dir, sizeof(dir), "%s/chunked", root_dir);
    mkdir(dir, 0755);
    snprintf(fp, sizeof(fp), "%s/torrent_%um.bin", dir, file_mib);

    uint64_t total_bytes = (uint64_t)file_mib * 1048576ULL;
    const size_t CHUNK = 65536U;
    uint32_t n_chunks = (uint32_t)(total_bytes / CHUNK);

    uint32_t *perm = malloc((size_t)n_chunks * sizeof(uint32_t));
    for (uint32_t i = 0; i < n_chunks; i++) perm[i] = i;
    uint64_t rng = 0x9988776655443322ULL;
    for (uint32_t i = n_chunks - 1U; i > 0; i--) {
        uint32_t j = (uint32_t)(xorshift64(&rng) % (i + 1U));
        uint32_t tmp = perm[i];
        perm[i] = perm[j];
        perm[j] = tmp;
    }

    void *cbuf = NULL, *vbuf = NULL;
    if (posix_memalign(&cbuf, 4096, CHUNK) != 0) return 1;
    if (posix_memalign(&vbuf, 4096, 131072U) != 0) return 1;
    fill_det_buf(cbuf, CHUNK, 0xbee1ULL);

    uint64_t t0 = mono_ns();
    int fd = open(fp, O_CREAT | O_RDWR | O_TRUNC | O_DIRECT, 0644);
    if (fd < 0) fd = open(fp, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fallocate(fd, 0, 0, (off_t)total_bytes) != 0) {
        int rc = ftruncate(fd, (off_t)total_bytes);
        (void)rc;
    }
    for (uint32_t i = 0; i < n_chunks; i++) {
        pwrite_all(fd, cbuf, CHUNK, (uint64_t)perm[i] * CHUNK);
    }
    fdatasync(fd);
    uint64_t wr_ns = mono_ns() - t0;

    drop_page_cache();

    uint64_t t1 = mono_ns();
    for (uint64_t off = 0; off < total_bytes; off += 131072ULL) {
        pread_all(fd, vbuf, 131072U, off);
    }
    uint64_t t_end = mono_ns();
    uint64_t rd_ns = t_end - t1;
    close(fd);

    double wr_s = (double)wr_ns / 1e9;
    double rd_s = (double)rd_ns / 1e9;
    printf("{\"workload\":\"chunked\",\"t_start_ns\":%llu,\"t_end_ns\":%llu,\"file_mib\":%u,\"write_ms\":%.2f,\"write_mib_s\":%.2f,"
           "\"verify_read_ms\":%.2f,\"verify_read_mib_s\":%.2f,\"wall_ms\":%.2f}\n",
           (unsigned long long)t0, (unsigned long long)t_end,
           file_mib, wr_s * 1e3, (double)file_mib / wr_s,
           rd_s * 1e3, (double)file_mib / rd_s, (wr_s + rd_s) * 1e3);
    free(perm);
    free(cbuf);
    free(vbuf);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <varmail|fileserver|webserver|oltp|lsm|chunked> <mount_dir> [param]\n", argv[0]);
        return 1;
    }
    const char *wl = argv[1];
    const char *mnt = argv[2];
    uint32_t param = (argc >= 4) ? (uint32_t)atoi(argv[3]) : 0U;

    if (strcmp(wl, "varmail") == 0)    return run_varmail(mnt, param ? param : 12U);
    if (strcmp(wl, "fileserver") == 0) return run_fileserver(mnt, param ? param : 10U);
    if (strcmp(wl, "webserver") == 0)  return run_webserver(mnt, param ? param : 60U);
    if (strcmp(wl, "oltp") == 0)       return run_oltp(mnt, param ? param : 45U);
    if (strcmp(wl, "lsm") == 0)        return run_lsm(mnt, param ? param : 80U);
    if (strcmp(wl, "chunked") == 0)    return run_chunked(mnt, param ? param : 64U);

    fprintf(stderr, "Unknown workload: %s\n", wl);
    return 1;
}

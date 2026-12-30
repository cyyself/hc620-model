/*
 * zfs_bench_worker.c — High-speed deterministic workload generator, executor,
 * and SHA-256 verifier for the HC620 ZFS (Arm A / C0 / C32) benchmark.
 *
 * Implements the workload contract from hc620_zfs_benchmark_plan.md:
 *   - Deterministic incompressible bytes keyed by (seed=620, kind, id, gen, chunk)
 *     using SHA-256-seeded xoshiro256** (verifiably ~1.00 compression ratio)
 *   - Per-file streaming SHA-256 computed during generation and verified on read
 *   - Pinned directory FD with openat/renameat/unlinkat/fstatat (O_NOFOLLOW)
 *   - Supports: preflight, smoke, bulk, tree, verify_prechurn, mixed_churn,
 *               scan_small, verify_all
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <openssl/evp.h>
#include <openssl/sha.h>

#define SEED_ID 620U
#define CHUNK_BYTES (1024U * 1024U) /* 1 MiB */

static inline double mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* xoshiro256** PRNG seeded from SHA-256("620:<kind>:<id>:<gen>:<chunk>") */
typedef struct {
    uint64_t s[4];
} prng_t;

static inline uint64_t rotl64(const uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
}

static inline uint64_t prng_next(prng_t *p) {
    const uint64_t result = rotl64(p->s[1] * 5ULL, 7) * 9ULL;
    const uint64_t t = p->s[1] << 17;
    p->s[2] ^= p->s[0];
    p->s[3] ^= p->s[1];
    p->s[1] ^= p->s[2];
    p->s[0] ^= p->s[3];
    p->s[2] ^= t;
    p->s[3] = rotl64(p->s[3], 45);
    return result;
}

static void prng_seed(prng_t *p, const char *kind, uint32_t id, uint32_t gen, uint32_t chunk) {
    char key[96];
    int n = snprintf(key, sizeof(key), "%u:%s:%u:%u:%u", SEED_ID, kind, id, gen, chunk);
    unsigned char digest[32];
    SHA256((const unsigned char *)key, (size_t)n, digest);
    memcpy(p->s, digest, 32);
    if ((p->s[0] | p->s[1] | p->s[2] | p->s[3]) == 0) {
        p->s[0] = 0x9e3779b97f4a7c15ULL;
    }
}

static void fill_chunk(uint8_t *buf, size_t len, const char *kind,
                       uint32_t id, uint32_t gen, uint32_t chunk) {
    prng_t p;
    prng_seed(&p, kind, id, gen, chunk);
    size_t n64 = len / 8;
    uint64_t *w = (uint64_t *)buf;
    for (size_t i = 0; i < n64; i++) {
        w[i] = prng_next(&p);
    }
    size_t rem = len & 7;
    if (rem) {
        uint64_t v = prng_next(&p);
        memcpy(buf + n64 * 8, &v, rem);
    }
}

static size_t small_size_for_id(uint32_t id) {
    static const size_t sizes[4] = {4096, 16384, 32768, 131072};
    return sizes[id & 3U];
}

static void sha256_hex(const unsigned char d[32], char out[65]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2]     = hex[(d[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[d[i] & 0xF];
    }
    out[64] = '\0';
}

static int write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int read_all(int fd, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

/* Deterministic Fisher-Yates shuffle with xoshiro256** */
static void seeded_shuffle(uint32_t *arr, size_t n, const char *tag, uint32_t round_id) {
    prng_t p;
    prng_seed(&p, tag, round_id, 0, 0);
    for (size_t i = n; i > 1; i--) {
        size_t j = (size_t)(prng_next(&p) % i);
        uint32_t tmp = arr[i - 1];
        arr[i - 1] = arr[j];
        arr[j] = tmp;
    }
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da < db) ? -1 : (da > db ? 1 : 0);
}

static double percentile_sorted(const double *a, size_t n, double p) {
    if (n == 0) return 0.0;
    double idx = p * (double)(n - 1);
    size_t lo = (size_t)idx;
    size_t hi = (lo + 1 < n) ? lo + 1 : lo;
    double frac = idx - (double)lo;
    return a[lo] * (1.0 - frac) + a[hi] * frac;
}

static int open_pinned_dir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "open_pinned_dir(%s): %s\n", path, strerror(errno));
    }
    return fd;
}

static int ensure_subdir(int dirfd, const char *name) {
    if (mkdirat(dirfd, name, 0755) < 0 && errno != EEXIST) {
        fprintf(stderr, "mkdirat(%s): %s\n", name, strerror(errno));
        return -1;
    }
    int fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "openat dir(%s): %s\n", name, strerror(errno));
    }
    return fd;
}

/* Write a single bulk file and compute its SHA-256 */
static int write_bulk_file(int bulk_dfd, uint32_t id, uint32_t gen,
                           uint32_t size_mib, uint8_t *buf,
                           char sha_out[65], volatile uint64_t *bytes_counter) {
    char name[64];
    snprintf(name, sizeof(name), "bulk_%04u.bin", id);
    int fd = openat(bulk_dfd, name, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        fprintf(stderr, "openat(%s): %s\n", name, strerror(errno));
        return -1;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    for (uint32_t c = 0; c < size_mib; c++) {
        fill_chunk(buf, CHUNK_BYTES, "bulk", id, gen, c);
        EVP_DigestUpdate(ctx, buf, CHUNK_BYTES);
        if (write_all(fd, buf, CHUNK_BYTES) < 0) {
            fprintf(stderr, "write(%s, chunk %u): %s\n", name, c, strerror(errno));
            EVP_MD_CTX_free(ctx);
            close(fd);
            return -1;
        }
        if (bytes_counter) {
            __atomic_fetch_add(bytes_counter, CHUNK_BYTES, __ATOMIC_RELAXED);
        }
    }
    if (close(fd) < 0) {
        fprintf(stderr, "close(%s): %s\n", name, strerror(errno));
        EVP_MD_CTX_free(ctx);
        return -1;
    }
    unsigned char d[32];
    unsigned int dlen = 0;
    EVP_DigestFinal_ex(ctx, d, &dlen);
    EVP_MD_CTX_free(ctx);
    sha256_hex(d, sha_out);
    return 0;
}

/* Write a small file atomically via temp -> rename (optionally fsync temp + dir) */
static int write_small_file(int sub_dfd, uint32_t id, uint32_t gen,
                            uint8_t *buf, bool do_fsync,
                            char sha_out[65], double *lat_ms_out,
                            volatile uint64_t *bytes_counter) {
    size_t sz = small_size_for_id(id);
    fill_chunk(buf, sz, "small", id, gen, 0);
    unsigned char d[32];
    SHA256(buf, sz, d);
    sha256_hex(d, sha_out);

    char tmp[64], dst[64];
    snprintf(tmp, sizeof(tmp), ".s_%06u.tmp", id);
    snprintf(dst, sizeof(dst), "s_%06u.dat", id);

    double t0 = mono_s();
    int fd = openat(sub_dfd, tmp, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        fprintf(stderr, "openat(%s): %s\n", tmp, strerror(errno));
        return -1;
    }
    if (write_all(fd, buf, sz) < 0) {
        fprintf(stderr, "write(%s): %s\n", tmp, strerror(errno));
        close(fd);
        return -1;
    }
    if (do_fsync) {
        if (fsync(fd) < 0) {
            fprintf(stderr, "fsync(%s): %s\n", tmp, strerror(errno));
            close(fd);
            return -1;
        }
    }
    if (close(fd) < 0) {
        fprintf(stderr, "close(%s): %s\n", tmp, strerror(errno));
        return -1;
    }
    if (renameat(sub_dfd, tmp, sub_dfd, dst) < 0) {
        fprintf(stderr, "renameat(%s->%s): %s\n", tmp, dst, strerror(errno));
        return -1;
    }
    if (do_fsync) {
        if (fsync(sub_dfd) < 0) {
            fprintf(stderr, "fsync(dir): %s\n", strerror(errno));
            return -1;
        }
    }
    double t1 = mono_s();
    if (lat_ms_out) *lat_ms_out = (t1 - t0) * 1000.0;
    if (bytes_counter) {
        __atomic_fetch_add(bytes_counter, sz, __ATOMIC_RELAXED);
    }
    return 0;
}

static int verify_file_sha(int dfd, const char *name, size_t expected_sz,
                           const char *expected_sha, uint8_t *buf, size_t buf_sz) {
    struct stat st;
    if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        fprintf(stderr, "VERIFY FAIL fstatat(%s): %s\n", name, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode) || (size_t)st.st_size != expected_sz) {
        fprintf(stderr, "VERIFY FAIL size(%s): got %lld expected %zu\n",
                name, (long long)st.st_size, expected_sz);
        return -1;
    }
    int fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "VERIFY FAIL openat(%s): %s\n", name, strerror(errno));
        return -1;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    size_t rem = expected_sz;
    while (rem > 0) {
        size_t step = (rem > buf_sz) ? buf_sz : rem;
        if (read_all(fd, buf, step) < 0) {
            fprintf(stderr, "VERIFY FAIL read(%s): %s\n", name, strerror(errno));
            EVP_MD_CTX_free(ctx);
            close(fd);
            return -1;
        }
        EVP_DigestUpdate(ctx, buf, step);
        rem -= step;
    }
    close(fd);
    unsigned char d[32];
    unsigned int dlen = 0;
    EVP_DigestFinal_ex(ctx, d, &dlen);
    EVP_MD_CTX_free(ctx);
    char got_sha[65];
    sha256_hex(d, got_sha);
    if (strcmp(got_sha, expected_sha) != 0) {
        fprintf(stderr, "VERIFY FAIL sha256(%s): got %s expected %s\n",
                name, got_sha, expected_sha);
        return -1;
    }
    return 0;
}

/* ---------- Preflight ---------- */
static int cmd_preflight(uint32_t mib) {
    uint8_t *buf = malloc(CHUNK_BYTES);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    double t0 = mono_s();
    for (uint32_t c = 0; c < mib; c++) {
        fill_chunk(buf, CHUNK_BYTES, "bulk", 0, 0, c);
        EVP_DigestUpdate(ctx, buf, CHUNK_BYTES);
    }
    unsigned char d[32];
    unsigned int dlen = 0;
    EVP_DigestFinal_ex(ctx, d, &dlen);
    double dt = mono_s() - t0;
    char hex[65];
    sha256_hex(d, hex);
    printf("{\"mib\":%u,\"elapsed_s\":%.6f,\"mib_s\":%.2f,\"sha256\":\"%s\"}\n",
           mib, dt, (double)mib / dt, hex);
    EVP_MD_CTX_free(ctx);
    free(buf);
    return 0;
}

/* ---------- Bulk ingest (Phase 1) with 1s progress sampler thread ---------- */
typedef struct {
    volatile uint64_t *bytes_ptr;
    volatile int stop;
    FILE *prog_fp;
    double t0;
} progress_ctx_t;

static void *progress_thread(void *arg) {
    progress_ctx_t *pc = (progress_ctx_t *)arg;
    while (!__atomic_load_n(&pc->stop, __ATOMIC_ACQUIRE)) {
        usleep(1000000);
        double dt = mono_s() - pc->t0;
        uint64_t b = __atomic_load_n(pc->bytes_ptr, __ATOMIC_RELAXED);
        if (pc->prog_fp) {
            fprintf(pc->prog_fp, "%.3f %" PRIu64 "\n", dt, b);
            fflush(pc->prog_fp);
        }
    }
    return NULL;
}

static int cmd_bulk(const char *work_dir, uint32_t n_files, uint32_t file_mib,
                    const char *manifest_path, const char *prog_path) {
    int root_fd = open_pinned_dir(work_dir);
    if (root_fd < 0) return 1;
    int bulk_fd = ensure_subdir(root_fd, "bulk");
    if (bulk_fd < 0) return 1;

    FILE *mf = fopen(manifest_path, "w");
    FILE *pf = fopen(prog_path, "w");
    if (!mf || !pf) { perror("fopen"); return 1; }

    uint8_t *buf = malloc(CHUNK_BYTES);
    volatile uint64_t bytes_done = 0;
    progress_ctx_t pc = {&bytes_done, 0, pf, mono_s()};
    pthread_t pth;
    pthread_create(&pth, NULL, progress_thread, &pc);

    double t_start = pc.t0;
    double t_first_anchor = 0.0;
    double t_half = 0.0;
    uint32_t first_idx = (n_files >= 16) ? (n_files / 16 - 1) : 0; /* 4 GiB for 64 GiB */
    uint32_t half_idx  = (n_files / 2) - 1;                         /* file 31 for 64 files */

    for (uint32_t i = 0; i < n_files; i++) {
        char sha[65];
        if (write_bulk_file(bulk_fd, i, 0, file_mib, buf, sha, &bytes_done) < 0) {
            return 1;
        }
        fprintf(mf, "bulk %u 0 %" PRIu64 " %s\n", i, (uint64_t)file_mib * CHUNK_BYTES, sha);
        double now = mono_s();
        if (i == first_idx) t_first_anchor = now - t_start;
        if (i == half_idx)  t_half = now - t_start;
    }

    double t_end = mono_s();
    __atomic_store_n(&pc.stop, 1, __ATOMIC_RELEASE);
    pthread_join(pth, NULL);
    fprintf(pf, "%.3f %" PRIu64 "\n", t_end - t_start, bytes_done);
    fclose(pf);
    fclose(mf);
    free(buf);
    close(bulk_fd);
    close(root_fd);

    printf("{\"n_files\":%u,\"file_mib\":%u,\"total_bytes\":%" PRIu64
           ",\"app_s\":%.6f,\"first_anchor_files\":%u,\"first_anchor_s\":%.6f"
           ",\"half_files\":%u,\"half_s\":%.6f}\n",
           n_files, file_mib, (uint64_t)n_files * file_mib * CHUNK_BYTES,
           t_end - t_start, first_idx + 1, t_first_anchor, half_idx + 1, t_half);
    return 0;
}

/* ---------- File tree (Phase 2) ---------- */
static int cmd_tree(const char *work_dir, uint32_t n_dirs, uint32_t files_per_dir,
                    const char *manifest_path, const char *prog_path) {
    int root_fd = open_pinned_dir(work_dir);
    if (root_fd < 0) return 1;
    int tree_fd = ensure_subdir(root_fd, "tree");
    if (tree_fd < 0) return 1;

    FILE *mf = fopen(manifest_path, "w");
    FILE *pf = fopen(prog_path, "w");
    if (!mf || !pf) { perror("fopen"); return 1; }

    uint32_t total = n_dirs * files_per_dir;
    double *lats = malloc(sizeof(double) * total);
    uint8_t *buf = malloc(131072);

    volatile uint64_t bytes_done = 0;
    progress_ctx_t pc = {&bytes_done, 0, pf, mono_s()};
    pthread_t pth;
    pthread_create(&pth, NULL, progress_thread, &pc);

    double t_start = pc.t0;
    uint64_t total_bytes = 0;
    uint64_t small32_bytes = 0;

    for (uint32_t d = 0; d < n_dirs; d++) {
        char dname[32];
        snprintf(dname, sizeof(dname), "d_%04u", d);
        int dfd = ensure_subdir(tree_fd, dname);
        if (dfd < 0) return 1;
        for (uint32_t k = 0; k < files_per_dir; k++) {
            uint32_t id = d * files_per_dir + k;
            char sha[65];
            double lms = 0.0;
            if (write_small_file(dfd, id, 0, buf, false, sha, &lms, &bytes_done) < 0) {
                return 1;
            }
            size_t sz = small_size_for_id(id);
            total_bytes += sz;
            if (sz <= 32768) small32_bytes += sz;
            lats[id] = lms;
            fprintf(mf, "small %u 0 %zu %s\n", id, sz, sha);
        }
        close(dfd);
    }

    double t_end = mono_s();
    __atomic_store_n(&pc.stop, 1, __ATOMIC_RELEASE);
    pthread_join(pth, NULL);
    fprintf(pf, "%.3f %" PRIu64 "\n", t_end - t_start, bytes_done);
    fclose(pf);
    fclose(mf);

    qsort(lats, total, sizeof(double), cmp_double);
    double p50 = percentile_sorted(lats, total, 0.50);
    double p95 = percentile_sorted(lats, total, 0.95);
    double p99 = percentile_sorted(lats, total, 0.99);
    double pmax = lats[total - 1];

    free(lats);
    free(buf);
    close(tree_fd);
    close(root_fd);

    printf("{\"n_dirs\":%u,\"files_per_dir\":%u,\"total_files\":%u"
           ",\"total_bytes\":%" PRIu64 ",\"small32_bytes\":%" PRIu64
           ",\"app_s\":%.6f,\"lat_p50_ms\":%.4f,\"lat_p95_ms\":%.4f"
           ",\"lat_p99_ms\":%.4f,\"lat_max_ms\":%.4f}\n",
           n_dirs, files_per_dir, total, total_bytes, small32_bytes,
           t_end - t_start, p50, p95, p99, pmax);
    return 0;
}

/* ---------- Mixed churn (Phase 3): 2 concurrent workers with round barrier ---------- */
typedef struct {
    int bulk_fd;
    int *dir_fds;
    uint32_t n_dirs;
    uint32_t files_per_dir;
    uint32_t n_rounds;
    uint32_t bulk_stride;
    uint32_t file_mib;
    uint32_t sync_mod;
    pthread_barrier_t barrier;
    volatile uint64_t bytes_done;
    volatile int err;

    /* Per-round overlap & timing */
    double *w1_start, *w1_end;
    double *w2_start, *w2_end;

    /* Outputs */
    char (*bulk_shas)[65];
    char (*small_shas)[65];
    double *commit_lats_ms;
    size_t n_commits;
    size_t cap_commits;
} churn_ctx_t;

static void *churn_worker1_bulk(void *arg) {
    churn_ctx_t *c = (churn_ctx_t *)arg;
    uint8_t *buf = malloc(CHUNK_BYTES);
    for (uint32_t r = 0; r < c->n_rounds; r++) {
        pthread_barrier_wait(&c->barrier);
        if (__atomic_load_n(&c->err, __ATOMIC_ACQUIRE)) break;
        c->w1_start[r] = mono_s();
        uint32_t bid = c->bulk_stride * r;
        char name[64];
        snprintf(name, sizeof(name), "bulk_%04u.bin", bid);
        if (unlinkat(c->bulk_fd, name, 0) < 0) {
            fprintf(stderr, "churn unlink(%s): %s\n", name, strerror(errno));
            __atomic_store_n(&c->err, 1, __ATOMIC_RELEASE);
        } else if (write_bulk_file(c->bulk_fd, bid, 1, c->file_mib, buf,
                                   c->bulk_shas[r], &c->bytes_done) < 0) {
            __atomic_store_n(&c->err, 1, __ATOMIC_RELEASE);
        }
        c->w1_end[r] = mono_s();
        pthread_barrier_wait(&c->barrier);
    }
    free(buf);
    return NULL;
}

static void *churn_worker2_small(void *arg) {
    churn_ctx_t *c = (churn_ctx_t *)arg;
    uint32_t total_small = c->n_dirs * c->files_per_dir;
    uint32_t per_round = total_small / c->n_rounds;
    uint32_t *order = malloc(sizeof(uint32_t) * per_round);
    uint8_t *buf = malloc(131072);

    for (uint32_t r = 0; r < c->n_rounds; r++) {
        uint32_t base = r * per_round;
        for (uint32_t k = 0; k < per_round; k++) order[k] = base + k;
        seeded_shuffle(order, per_round, "churn_small", r);

        pthread_barrier_wait(&c->barrier);
        if (__atomic_load_n(&c->err, __ATOMIC_ACQUIRE)) break;
        c->w2_start[r] = mono_s();
        for (uint32_t k = 0; k < per_round; k++) {
            uint32_t id = order[k];
            uint32_t d = id / c->files_per_dir;
            bool do_sync = ((id % c->sync_mod) == 1U);
            double lms = 0.0;
            if (write_small_file(c->dir_fds[d], id, 1, buf, do_sync,
                                 c->small_shas[id], &lms, &c->bytes_done) < 0) {
                __atomic_store_n(&c->err, 1, __ATOMIC_RELEASE);
                break;
            }
            if (do_sync && c->n_commits < c->cap_commits) {
                c->commit_lats_ms[c->n_commits++] = lms;
            }
        }
        c->w2_end[r] = mono_s();
        pthread_barrier_wait(&c->barrier);
    }
    free(order);
    free(buf);
    return NULL;
}

static int cmd_mixed_churn(const char *work_dir, uint32_t n_rounds, uint32_t bulk_stride,
                           uint32_t file_mib, uint32_t n_dirs, uint32_t files_per_dir,
                           uint32_t sync_mod, const char *updates_manifest,
                           const char *commits_path, const char *prog_path) {
    int root_fd = open_pinned_dir(work_dir);
    if (root_fd < 0) return 1;
    int bulk_fd = ensure_subdir(root_fd, "bulk");
    int tree_fd = ensure_subdir(root_fd, "tree");
    if (bulk_fd < 0 || tree_fd < 0) return 1;

    uint32_t total_small = n_dirs * files_per_dir;
    churn_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.bulk_fd = bulk_fd;
    c.n_dirs = n_dirs;
    c.files_per_dir = files_per_dir;
    c.n_rounds = n_rounds;
    c.bulk_stride = bulk_stride;
    c.file_mib = file_mib;
    c.sync_mod = sync_mod;
    c.dir_fds = malloc(sizeof(int) * n_dirs);
    for (uint32_t d = 0; d < n_dirs; d++) {
        char dname[32];
        snprintf(dname, sizeof(dname), "d_%04u", d);
        c.dir_fds[d] = ensure_subdir(tree_fd, dname);
        if (c.dir_fds[d] < 0) return 1;
    }
    c.w1_start = calloc(n_rounds, sizeof(double));
    c.w1_end   = calloc(n_rounds, sizeof(double));
    c.w2_start = calloc(n_rounds, sizeof(double));
    c.w2_end   = calloc(n_rounds, sizeof(double));
    c.bulk_shas  = calloc(n_rounds, sizeof(char[65]));
    c.small_shas = calloc(total_small, sizeof(char[65]));
    c.cap_commits = (total_small / sync_mod) + 64;
    c.commit_lats_ms = calloc(c.cap_commits, sizeof(double));
    pthread_barrier_init(&c.barrier, NULL, 2);

    FILE *pf = fopen(prog_path, "w");
    double t_start = mono_s();
    progress_ctx_t pc = {&c.bytes_done, 0, pf, t_start};
    pthread_t pth, th1, th2;
    pthread_create(&pth, NULL, progress_thread, &pc);
    pthread_create(&th1, NULL, churn_worker1_bulk, &c);
    pthread_create(&th2, NULL, churn_worker2_small, &c);

    pthread_join(th1, NULL);
    pthread_join(th2, NULL);
    double t_end = mono_s();
    __atomic_store_n(&pc.stop, 1, __ATOMIC_RELEASE);
    pthread_join(pth, NULL);
    fprintf(pf, "%.3f %" PRIu64 "\n", t_end - t_start, c.bytes_done);

    /* Compute per-round overlap & timing */
    double sum_w1 = 0, sum_w2 = 0, sum_ov = 0, sum_round = 0;
    for (uint32_t r = 0; r < n_rounds; r++) {
        double d1 = c.w1_end[r] - c.w1_start[r];
        double d2 = c.w2_end[r] - c.w2_start[r];
        double os = (c.w1_start[r] > c.w2_start[r]) ? c.w1_start[r] : c.w2_start[r];
        double oe = (c.w1_end[r] < c.w2_end[r]) ? c.w1_end[r] : c.w2_end[r];
        double ov = (oe > os) ? (oe - os) : 0.0;
        double rdur = ((c.w1_end[r] > c.w2_end[r]) ? c.w1_end[r] : c.w2_end[r]) -
                      ((c.w1_start[r] < c.w2_start[r]) ? c.w1_start[r] : c.w2_start[r]);
        sum_w1 += d1; sum_w2 += d2; sum_ov += ov; sum_round += rdur;
    }
    fclose(pf);

    if (c.err) {
        fprintf(stderr, "Mixed churn encountered error\n");
        return 1;
    }

    FILE *uf = fopen(updates_manifest, "w");
    for (uint32_t r = 0; r < n_rounds; r++) {
        fprintf(uf, "bulk %u 1 %" PRIu64 " %s\n",
                bulk_stride * r, (uint64_t)file_mib * CHUNK_BYTES, c.bulk_shas[r]);
    }
    for (uint32_t id = 0; id < total_small; id++) {
        fprintf(uf, "small %u 1 %zu %s\n", id, small_size_for_id(id), c.small_shas[id]);
    }
    fclose(uf);

    FILE *cf = fopen(commits_path, "w");
    for (size_t i = 0; i < c.n_commits; i++) {
        fprintf(cf, "%.4f\n", c.commit_lats_ms[i]);
    }
    fclose(cf);

    qsort(c.commit_lats_ms, c.n_commits, sizeof(double), cmp_double);
    double p50 = percentile_sorted(c.commit_lats_ms, c.n_commits, 0.50);
    double p95 = percentile_sorted(c.commit_lats_ms, c.n_commits, 0.95);
    double p99 = percentile_sorted(c.commit_lats_ms, c.n_commits, 0.99);
    double pmax = c.n_commits ? c.commit_lats_ms[c.n_commits - 1] : 0.0;
    double sum_c = 0.0;
    for (size_t i = 0; i < c.n_commits; i++) sum_c += c.commit_lats_ms[i];
    double pmean = c.n_commits ? sum_c / (double)c.n_commits : 0.0;

    uint64_t bulk_bytes = (uint64_t)n_rounds * file_mib * CHUNK_BYTES;
    uint64_t small_bytes = 0;
    for (uint32_t id = 0; id < total_small; id++) small_bytes += small_size_for_id(id);

    printf("{\"n_rounds\":%u,\"bulk_bytes\":%" PRIu64 ",\"small_bytes\":%" PRIu64
           ",\"total_bytes\":%" PRIu64 ",\"app_s\":%.6f"
           ",\"bulk_worker_s\":%.6f,\"small_worker_s\":%.6f"
           ",\"overlap_s\":%.6f,\"overlap_pct\":%.2f"
           ",\"bulk_mib_s\":%.2f,\"n_commits\":%zu"
           ",\"commit_mean_ms\":%.3f,\"commit_p50_ms\":%.3f"
           ",\"commit_p95_ms\":%.3f,\"commit_p99_ms\":%.3f,\"commit_max_ms\":%.3f}\n",
           n_rounds, bulk_bytes, small_bytes, bulk_bytes + small_bytes,
           t_end - t_start, sum_w1, sum_w2, sum_ov,
           sum_round > 0 ? (100.0 * sum_ov / sum_round) : 0.0,
           sum_w1 > 0 ? ((double)bulk_bytes / (1048576.0 * sum_w1)) : 0.0,
           c.n_commits, pmean, p50, p95, p99, pmax);

    for (uint32_t d = 0; d < n_dirs; d++) close(c.dir_fds[d]);
    free(c.dir_fds);
    free(c.w1_start); free(c.w1_end); free(c.w2_start); free(c.w2_end);
    free(c.bulk_shas); free(c.small_shas); free(c.commit_lats_ms);
    pthread_barrier_destroy(&c.barrier);
    close(tree_fd);
    close(bulk_fd);
    close(root_fd);
    return 0;
}

/* ---------- Scan small files (Phase 5: stat + read first 4 KiB) ---------- */
static int cmd_scan_small(const char *work_dir, uint32_t n_dirs, uint32_t files_per_dir) {
    int root_fd = open_pinned_dir(work_dir);
    if (root_fd < 0) return 1;
    int tree_fd = ensure_subdir(root_fd, "tree");
    if (tree_fd < 0) return 1;

    int *dir_fds = malloc(sizeof(int) * n_dirs);
    for (uint32_t d = 0; d < n_dirs; d++) {
        char dname[32];
        snprintf(dname, sizeof(dname), "d_%04u", d);
        dir_fds[d] = ensure_subdir(tree_fd, dname);
        if (dir_fds[d] < 0) return 1;
    }

    uint32_t total = n_dirs * files_per_dir;
    uint32_t *order = malloc(sizeof(uint32_t) * total);
    for (uint32_t i = 0; i < total; i++) order[i] = i;
    seeded_shuffle(order, total, "scan_small", 0);

    uint8_t buf[4096];
    uint64_t bytes_read = 0;
    double t0 = mono_s();
    for (uint32_t k = 0; k < total; k++) {
        uint32_t id = order[k];
        uint32_t d = id / files_per_dir;
        char name[64];
        snprintf(name, sizeof(name), "s_%06u.dat", id);
        struct stat st;
        if (fstatat(dir_fds[d], name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            fprintf(stderr, "scan fstatat(%s): %s\n", name, strerror(errno));
            return 1;
        }
        int fd = openat(dir_fds[d], name, O_RDONLY | O_NOFOLLOW);
        if (fd < 0) {
            fprintf(stderr, "scan openat(%s): %s\n", name, strerror(errno));
            return 1;
        }
        if (read_all(fd, buf, 4096) < 0) {
            fprintf(stderr, "scan read(%s): %s\n", name, strerror(errno));
            close(fd);
            return 1;
        }
        close(fd);
        bytes_read += 4096;
    }
    double dt = mono_s() - t0;

    for (uint32_t d = 0; d < n_dirs; d++) close(dir_fds[d]);
    free(dir_fds);
    free(order);
    close(tree_fd);
    close(root_fd);

    printf("{\"files\":%u,\"bytes_read\":%" PRIu64 ",\"elapsed_s\":%.6f,\"files_s\":%.2f}\n",
           total, bytes_read, dt, (double)total / dt);
    return 0;
}

/* ---------- Verify manifest (Phase 2a & Phase 5) ---------- */
static int cmd_verify(const char *work_dir, uint32_t n_dirs, uint32_t files_per_dir,
                      const char *manifest_path, int check_unexpected) {
    int root_fd = open_pinned_dir(work_dir);
    if (root_fd < 0) return 1;
    int bulk_fd = ensure_subdir(root_fd, "bulk");
    int tree_fd = ensure_subdir(root_fd, "tree");
    if (bulk_fd < 0 || tree_fd < 0) return 1;

    int *dir_fds = malloc(sizeof(int) * n_dirs);
    for (uint32_t d = 0; d < n_dirs; d++) {
        char dname[32];
        snprintf(dname, sizeof(dname), "d_%04u", d);
        dir_fds[d] = ensure_subdir(tree_fd, dname);
        if (dir_fds[d] < 0) return 1;
    }

    FILE *mf = fopen(manifest_path, "r");
    if (!mf) { perror("fopen manifest"); return 1; }

    uint8_t *buf = malloc(CHUNK_BYTES);
    char kind[16], sha[80];
    uint32_t id, gen;
    uint64_t sz;
    uint64_t total_bytes = 0;
    uint64_t n_bulk = 0, n_small = 0;

    double t0 = mono_s();
    while (fscanf(mf, "%15s %u %u %" SCNu64 " %79s", kind, &id, &gen, &sz, sha) == 5) {
        if (strcmp(kind, "bulk") == 0) {
            char name[64];
            snprintf(name, sizeof(name), "bulk_%04u.bin", id);
            if (verify_file_sha(bulk_fd, name, (size_t)sz, sha, buf, CHUNK_BYTES) < 0) {
                return 1;
            }
            n_bulk++;
            total_bytes += sz;
        } else if (strcmp(kind, "small") == 0) {
            uint32_t d = id / files_per_dir;
            char name[64];
            snprintf(name, sizeof(name), "s_%06u.dat", id);
            if (verify_file_sha(dir_fds[d], name, (size_t)sz, sha, buf, CHUNK_BYTES) < 0) {
                return 1;
            }
            n_small++;
            total_bytes += sz;
        }
    }
    fclose(mf);

    uint64_t unexpected = 0;
    if (check_unexpected) {
        /* Count files in bulk/ and tree/d_xxxx/ */
        uint64_t seen_bulk = 0, seen_small = 0;
        int bdup = dup(bulk_fd);
        DIR *bd = fdopendir(bdup);
        struct dirent *de;
        while ((de = readdir(bd)) != NULL) {
            if (de->d_name[0] == '.' && (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
                continue;
            seen_bulk++;
        }
        closedir(bd);
        for (uint32_t d = 0; d < n_dirs; d++) {
            int ddup = dup(dir_fds[d]);
            DIR *dd = fdopendir(ddup);
            while ((de = readdir(dd)) != NULL) {
                if (de->d_name[0] == '.' && (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
                    continue;
                seen_small++;
            }
            closedir(dd);
        }
        if (seen_bulk != n_bulk || seen_small != n_small) {
            unexpected = (seen_bulk > n_bulk ? seen_bulk - n_bulk : n_bulk - seen_bulk) +
                         (seen_small > n_small ? seen_small - n_small : n_small - seen_small);
            fprintf(stderr, "UNEXPECTED FILE COUNT: bulk %" PRIu64 "/%" PRIu64 " small %" PRIu64 "/%" PRIu64 "\n",
                    seen_bulk, n_bulk, seen_small, n_small);
            return 1;
        }
    }

    double dt = mono_s() - t0;
    for (uint32_t d = 0; d < n_dirs; d++) close(dir_fds[d]);
    free(dir_fds);
    free(buf);
    close(tree_fd);
    close(bulk_fd);
    close(root_fd);

    printf("{\"n_bulk\":%" PRIu64 ",\"n_small\":%" PRIu64 ",\"total_bytes\":%" PRIu64
           ",\"elapsed_s\":%.6f,\"read_mib_s\":%.2f,\"unexpected\":%" PRIu64 ",\"ok\":true}\n",
           n_bulk, n_small, total_bytes, dt,
           dt > 0 ? ((double)total_bytes / (1048576.0 * dt)) : 0.0, unexpected);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <preflight|bulk|tree|mixed_churn|scan_small|verify> ...\n", argv[0]);
        return 1;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "preflight") == 0) {
        uint32_t mib = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 10) : 256U;
        return cmd_preflight(mib);
    } else if (strcmp(cmd, "bulk") == 0 && argc >= 7) {
        return cmd_bulk(argv[2], (uint32_t)strtoul(argv[3], NULL, 10),
                        (uint32_t)strtoul(argv[4], NULL, 10), argv[5], argv[6]);
    } else if (strcmp(cmd, "tree") == 0 && argc >= 7) {
        return cmd_tree(argv[2], (uint32_t)strtoul(argv[3], NULL, 10),
                        (uint32_t)strtoul(argv[4], NULL, 10), argv[5], argv[6]);
    } else if (strcmp(cmd, "mixed_churn") == 0 && argc >= 12) {
        return cmd_mixed_churn(argv[2],
                               (uint32_t)strtoul(argv[3], NULL, 10),
                               (uint32_t)strtoul(argv[4], NULL, 10),
                               (uint32_t)strtoul(argv[5], NULL, 10),
                               (uint32_t)strtoul(argv[6], NULL, 10),
                               (uint32_t)strtoul(argv[7], NULL, 10),
                               (uint32_t)strtoul(argv[8], NULL, 10),
                               argv[9], argv[10], argv[11]);
    } else if (strcmp(cmd, "scan_small") == 0 && argc >= 5) {
        return cmd_scan_small(argv[2], (uint32_t)strtoul(argv[3], NULL, 10),
                              (uint32_t)strtoul(argv[4], NULL, 10));
    } else if (strcmp(cmd, "verify") == 0 && argc >= 7) {
        return cmd_verify(argv[2], (uint32_t)strtoul(argv[3], NULL, 10),
                          (uint32_t)strtoul(argv[4], NULL, 10), argv[5], atoi(argv[6]));
    }
    fprintf(stderr, "Invalid arguments for command '%s'\n", cmd);
    return 1;
}

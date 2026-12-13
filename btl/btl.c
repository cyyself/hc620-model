/*
 * btl/btl.c — Core Engine & Pluggable Backends for HC620-BTL ("SpindleTier")
 *
 * Unified Three-Tier ZBC SMR Block Translation Layer:
 *   - Tier T0 (Optional Intel Optane NVMe, e.g., 14 GiB M10 on 14 TB = 0.1%):
 *       Self-describing WAL + dirty write-back coalescing + zero-write dirty->clean
 *       promotion + REQ_META pinned & LARC/S3-FIFO 4 KiB read cache + seq bypass.
 *   - Tier T1 (Native HC620 CONV PMR Zones at u_PMR ~ 0.673):
 *       Dual A/B superblock+L1 checkpoints + coprime +648 KiB phase-skip single-FUA
 *       journal ring + write-anywhere 4 KiB exception heap.
 *   - Tier T2 (Native HC620 SWR SMR Zones, 256 MiB/zone):
 *       Receives ONLY whole 2 MiB superpages (immune to K=2 <1 MiB ABAB cliff),
 *       radial-tiered between OD (direct sequential streams) and PMR-colocated
 *       SMR band (folded hot superpages), with preemptible 2 MiB GC.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "btl.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/blkzoned.h>
#include <linux/fs.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "../libhddsim/hddsim.h"

/* =========================================================================
 * CRC32C / IEEE CRC32 Helper & Monotonic Clock
 * ========================================================================= */
static uint32_t btl_crc32(uint32_t crc, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
        }
    }
    return ~crc;
}

static uint64_t host_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void *alloc_aligned4k(size_t bytes) {
    void *ptr = NULL;
    size_t sz = (bytes + 4095ULL) & ~4095ULL;
    if (sz == 0) sz = 4096;
    if (posix_memalign(&ptr, 4096, sz) != 0) return NULL;
    memset(ptr, 0, sz);
    return ptr;
}

/* =========================================================================
 * Backend 1: Real POSIX Block / ZBC + Optional NVMe Optane Backend
 * ========================================================================= */
typedef struct {
    int             hdd_fd;
    int             opt_fd;
    uint64_t        opt_base_off;
    uint64_t        opt_cap_bytes;
    double          opt_wr_bw_cap_mib_s;
    uint64_t        opt_bw_next_free_ns;
    pthread_mutex_t pace_mu;
    uint8_t        *hdd_bounce;
    uint8_t        *opt_bounce;
} posix_be_t;

static int pread_full_fd(int fd, void *buf, size_t len, uint64_t off) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = pread(fd, p, len, (off_t)off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) {
            memset(p, 0, len);
            return 0;
        }
        p += n;
        off += (uint64_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int pwrite_full_fd(int fd, const void *buf, size_t len, uint64_t off, bool fua) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n;
        if (fua) {
            struct iovec iov = { .iov_base = (void *)p, .iov_len = len };
            n = pwritev2(fd, &iov, 1, (off_t)off, RWF_DSYNC);
            if (n < 0 && (errno == EOPNOTSUPP || errno == EINVAL)) {
                n = pwrite(fd, p, len, (off_t)off);
                if (n > 0 && fdatasync(fd) < 0) return -errno;
            }
        } else {
            n = pwrite(fd, p, len, (off_t)off);
        }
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

static int posix_hdd_read(btl_backend_t *be, uint64_t byte_off, void *buf, size_t len) {
    posix_be_t *p = (posix_be_t *)be->priv;
    if (((uintptr_t)buf & 4095ULL) == 0 && (byte_off & 4095ULL) == 0 && (len & 4095ULL) == 0) {
        return pread_full_fd(p->hdd_fd, buf, len, byte_off);
    }
    size_t tmp_sz = (len > BTL_SP_BYTES) ? BTL_SP_BYTES : ((len + 4095ULL) & ~4095ULL);
    uint8_t *tmp = alloc_aligned4k(tmp_sz);
    if (!tmp) return -ENOMEM;
    uint8_t *dst = (uint8_t *)buf;
    while (len > 0) {
        size_t chunk = (len > tmp_sz) ? tmp_sz : len;
        size_t al_len = (chunk + 4095ULL) & ~4095ULL;
        int rc = pread_full_fd(p->hdd_fd, tmp, al_len, byte_off);
        if (rc < 0) { free(tmp); return rc; }
        memcpy(dst, tmp, chunk);
        dst += chunk;
        byte_off += chunk;
        len -= chunk;
    }
    free(tmp);
    return 0;
}

static int posix_hdd_write(btl_backend_t *be, uint64_t byte_off, const void *buf, size_t len, bool fua) {
    posix_be_t *p = (posix_be_t *)be->priv;
    /* Break >512 KiB transfers into 512 KiB chunks to respect max_sectors_kb cleanly on ZBC */
    const size_t MAX_IO = 512ULL * 1024ULL;
    const uint8_t *src = (const uint8_t *)buf;
    while (len > 0) {
        size_t chunk = (len > MAX_IO) ? MAX_IO : len;
        int rc;
        if (((uintptr_t)src & 4095ULL) == 0 && (byte_off & 4095ULL) == 0 && (chunk & 4095ULL) == 0) {
            rc = pwrite_full_fd(p->hdd_fd, src, chunk, byte_off, fua && (len == chunk));
        } else {
            size_t al_c = (chunk + 4095ULL) & ~4095ULL;
            uint8_t *tmp = alloc_aligned4k(al_c);
            if (!tmp) return -ENOMEM;
            memcpy(tmp, src, chunk);
            rc = pwrite_full_fd(p->hdd_fd, tmp, al_c, byte_off, fua && (len == chunk));
            free(tmp);
        }
        if (rc < 0) return rc;
        src += chunk;
        byte_off += chunk;
        len -= chunk;
    }
    return 0;
}

static int posix_hdd_flush(btl_backend_t *be) {
    posix_be_t *p = (posix_be_t *)be->priv;
    return (fdatasync(p->hdd_fd) < 0) ? -errno : 0;
}

static int posix_hdd_reset_zone(btl_backend_t *be, uint32_t zone_idx) {
    posix_be_t *p = (posix_be_t *)be->priv;
    if (zone_idx < be->geom.nr_pmr_zones) return 0;
    struct blk_zone_range zr = {
        .sector = (uint64_t)zone_idx * (BTL_ZONE_BYTES >> 9),
        .nr_sectors = (BTL_ZONE_BYTES >> 9),
    };
    return (ioctl(p->hdd_fd, BLKRESETZONE, &zr) < 0) ? -errno : 0;
}

static int posix_hdd_report_wp(btl_backend_t *be, uint32_t zone_idx, uint64_t *out_wp_bytes) {
    posix_be_t *p = (posix_be_t *)be->priv;
    size_t sz = sizeof(struct blk_zone_report) + sizeof(struct blk_zone);
    struct blk_zone_report *rep = calloc(1, sz);
    rep->sector = (uint64_t)zone_idx * (BTL_ZONE_BYTES >> 9);
    rep->nr_zones = 1;
    int rc = ioctl(p->hdd_fd, BLKREPORTZONE, rep);
    if (rc < 0) {
        free(rep);
        return -errno;
    }
    if (rep->zones[0].type == BLK_ZONE_TYPE_CONVENTIONAL) {
        *out_wp_bytes = ((uint64_t)zone_idx + 1ULL) * BTL_ZONE_BYTES;
    } else if (rep->zones[0].cond == BLK_ZONE_COND_FULL) {
        *out_wp_bytes = ((uint64_t)zone_idx + 1ULL) * BTL_ZONE_BYTES;
    } else {
        *out_wp_bytes = rep->zones[0].wp << 9;
    }
    free(rep);
    return 0;
}

static void optane_pace_m10(posix_be_t *p, size_t len) {
    if (p->opt_wr_bw_cap_mib_s <= 0.0) return;
    pthread_mutex_lock(&p->pace_mu);
    uint64_t now = host_mono_ns();
    uint64_t dur_ns = (uint64_t)(((double)len / (p->opt_wr_bw_cap_mib_s * 1048576.0)) * 1e9);
    uint64_t start = (now > p->opt_bw_next_free_ns) ? now : p->opt_bw_next_free_ns;
    uint64_t target = start + dur_ns;
    p->opt_bw_next_free_ns = target;
    pthread_mutex_unlock(&p->pace_mu);
    if (target > now + 50000ULL) {
        struct timespec req = {
            .tv_sec = (time_t)((target - now) / 1000000000ULL),
            .tv_nsec = (long)((target - now) % 1000000000ULL),
        };
        nanosleep(&req, NULL);
    }
}

static int posix_opt_read(btl_backend_t *be, uint64_t byte_off, void *buf, size_t len) {
    posix_be_t *p = (posix_be_t *)be->priv;
    if (p->opt_fd < 0 || byte_off + len > p->opt_cap_bytes) return -EINVAL;
    uint64_t real_off = p->opt_base_off + byte_off;
    if (((uintptr_t)buf & 4095ULL) == 0 && (real_off & 4095ULL) == 0 && (len & 4095ULL) == 0) {
        return pread_full_fd(p->opt_fd, buf, len, real_off);
    }
    size_t al_len = (len + 4095ULL) & ~4095ULL;
    uint8_t *tmp = alloc_aligned4k(al_len);
    if (!tmp) return -ENOMEM;
    int rc = pread_full_fd(p->opt_fd, tmp, al_len, real_off);
    if (rc == 0) memcpy(buf, tmp, len);
    free(tmp);
    return rc;
}

static int posix_opt_write(btl_backend_t *be, uint64_t byte_off, const void *buf, size_t len, bool fua) {
    posix_be_t *p = (posix_be_t *)be->priv;
    if (p->opt_fd < 0 || byte_off + len > p->opt_cap_bytes) return -EINVAL;
    optane_pace_m10(p, len);
    uint64_t real_off = p->opt_base_off + byte_off;
    if (((uintptr_t)buf & 4095ULL) == 0 && (real_off & 4095ULL) == 0 && (len & 4095ULL) == 0) {
        return pwrite_full_fd(p->opt_fd, buf, len, real_off, fua);
    }
    size_t al_len = (len + 4095ULL) & ~4095ULL;
    uint8_t *tmp = alloc_aligned4k(al_len);
    if (!tmp) return -ENOMEM;
    memcpy(tmp, buf, len);
    int rc = pwrite_full_fd(p->opt_fd, tmp, al_len, real_off, fua);
    free(tmp);
    return rc;
}

static bool posix_opt_is_congested(btl_backend_t *be) {
    posix_be_t *p = (posix_be_t *)be->priv;
    if (p->opt_fd < 0 || p->opt_wr_bw_cap_mib_s <= 0.0) return false;
    uint64_t now = host_mono_ns();
    pthread_mutex_lock(&p->pace_mu);
    uint64_t free_at = p->opt_bw_next_free_ns;
    pthread_mutex_unlock(&p->pace_mu);
    return free_at > now + 250000ULL; /* >250 us queued write backlog on Optane M10 */
}

static int posix_opt_flush(btl_backend_t *be) {
    posix_be_t *p = (posix_be_t *)be->priv;
    if (p->opt_fd < 0) return 0;
    return (fdatasync(p->opt_fd) < 0) ? -errno : 0;
}

static uint64_t posix_now_ns(btl_backend_t *be) {
    (void)be;
    return host_mono_ns();
}

static void posix_be_destroy(btl_backend_t *be) {
    if (!be) return;
    posix_be_t *p = (posix_be_t *)be->priv;
    if (p) {
        if (p->hdd_fd >= 0) close(p->hdd_fd);
        if (p->opt_fd >= 0) close(p->opt_fd);
        pthread_mutex_destroy(&p->pace_mu);
        free(p->hdd_bounce);
        free(p->opt_bounce);
        free(p);
    }
    free(be);
}

btl_backend_t *btl_backend_posix_create(const char *hdd_path,
                                        const char *optane_path,
                                        uint64_t optane_offset_bytes,
                                        uint64_t optane_cap_bytes,
                                        double optane_wr_cap_mib_s) {
    int hfd = open(hdd_path, O_RDWR | O_DIRECT);
    if (hfd < 0) hfd = open(hdd_path, O_RDWR);
    if (hfd < 0) {
        perror("open hdd_path");
        return NULL;
    }

    uint32_t nr_zones = 0, nr_conv = 0;
    if (ioctl(hfd, BLKGETNRZONES, &nr_zones) == 0 && nr_zones > 0) {
        size_t rsz = sizeof(struct blk_zone_report) + (size_t)nr_zones * sizeof(struct blk_zone);
        struct blk_zone_report *rep = calloc(1, rsz);
        rep->sector = 0;
        rep->nr_zones = nr_zones;
        if (ioctl(hfd, BLKREPORTZONE, rep) == 0) {
            for (uint32_t i = 0; i < rep->nr_zones; i++) {
                if (rep->zones[i].type == BLK_ZONE_TYPE_CONVENTIONAL) nr_conv++;
                else break;
            }
        }
        free(rep);
    } else {
        /* Fallback for regular file testing */
        struct stat st;
        if (fstat(hfd, &st) < 0) { close(hfd); return NULL; }
        uint64_t sz = (uint64_t)st.st_size;
        if (S_ISBLK(st.st_mode)) ioctl(hfd, BLKGETSIZE64, &sz);
        nr_zones = (uint32_t)(sz / BTL_ZONE_BYTES);
        nr_conv = (nr_zones >= 32) ? 16 : 2;
    }

    int ofd = -1;
    if (optane_path && optane_path[0] != '\0' && strcmp(optane_path, "none") != 0 && optane_cap_bytes > 0) {
        ofd = open(optane_path, O_RDWR | O_DIRECT);
        if (ofd < 0) ofd = open(optane_path, O_RDWR);
        if (ofd < 0) {
            perror("open optane_path");
            close(hfd);
            return NULL;
        }
    } else {
        optane_cap_bytes = 0;
    }

    btl_backend_t *be = calloc(1, sizeof(*be));
    posix_be_t *p = calloc(1, sizeof(*p));
    p->hdd_fd = hfd;
    p->opt_fd = ofd;
    p->opt_base_off = optane_offset_bytes;
    p->opt_cap_bytes = optane_cap_bytes;
    p->opt_wr_bw_cap_mib_s = optane_wr_cap_mib_s;
    pthread_mutex_init(&p->pace_mu, NULL);
    p->hdd_bounce = alloc_aligned4k(BTL_SP_BYTES);
    p->opt_bounce = alloc_aligned4k(BTL_SP_BYTES);

    be->priv = p;
    be->geom.nr_zones = nr_zones;
    be->geom.nr_pmr_zones = nr_conv;
    be->geom.optane_bytes = optane_cap_bytes;
    be->geom.has_data_store = true;
    be->geom.thread_safe_reads = true;
    be->hdd_read = posix_hdd_read;
    be->hdd_write = posix_hdd_write;
    be->hdd_flush = posix_hdd_flush;
    be->hdd_reset_zone = posix_hdd_reset_zone;
    be->hdd_report_wp = posix_hdd_report_wp;
    be->opt_read = posix_opt_read;
    be->opt_write = posix_opt_write;
    be->opt_flush = posix_opt_flush;
    be->now_ns = posix_now_ns;
    be->opt_is_congested = posix_opt_is_congested;
    be->destroy = posix_be_destroy;
    return be;
}

/* =========================================================================
 * Backend 2: In-Process Calibrated libhddsim + Optane Timing & Crash Oracle
 * ========================================================================= */
typedef struct {
    uint64_t byte_off;
    uint32_t len;
    uint8_t *data;
} pend_write_t;

typedef struct {
    hds_disk_t *hds;
    hds_ns_t    now_ns;
    hds_ns_t    epoch_start_ns;
    uint64_t    next_req_id;
    uint32_t    inflight;
    hds_status_t last_status;

    bool        m10_profile;
    hds_ns_t    opt_free_ns;

    bool        has_ram;
    uint8_t    *hdd_durable;
    uint8_t    *hdd_volatile;
    size_t      hdd_bytes;

    uint8_t    *opt_durable;
    uint8_t    *opt_volatile;
    size_t      opt_bytes;
} sim_be_t;

static void sim_hds_cb(void *ctx, uint64_t req_id, hds_status_t st,
                       hds_ns_t done_ns, uint64_t out_lba512) {
    (void)req_id;
    (void)out_lba512;
    sim_be_t *s = (sim_be_t *)ctx;
    if (s->inflight > 0) s->inflight--;
    if (done_ns > s->now_ns) s->now_ns = done_ns;
    s->last_status = st;
}

static void sim_drain(sim_be_t *s) {
    while (s->inflight > 0) {
        hds_ns_t nxt = hds_next_event(s->hds);
        if (nxt == HDS_NEVER) break;
        if (nxt > s->now_ns) s->now_ns = nxt;
        hds_advance(s->hds, s->now_ns);
    }
}

static int sim_hdd_op(sim_be_t *s, hds_opc_t op, uint64_t lba512, uint32_t sec512, uint32_t flags) {
    s->inflight++;
    s->last_status = HDS_OK;
    hds_status_t rc = hds_submit_ex(s->hds, s->now_ns, ++s->next_req_id, op, lba512, sec512, flags);
    if (rc == HDS_ERR_QUEUE_FULL) {
        s->inflight--;
        return -EBUSY;
    }
    hds_drain_cbs(s->hds);
    sim_drain(s);
    return (s->last_status == HDS_OK) ? 0 : -EIO;
}

static int sim_hdd_read(btl_backend_t *be, uint64_t byte_off, void *buf, size_t len) {
    sim_be_t *s = (sim_be_t *)be->priv;
    size_t rem = len;
    uint64_t off = byte_off;
    while (rem > 0) {
        size_t chunk = (rem > 524288ULL) ? 524288ULL : rem;
        int rc = sim_hdd_op(s, HDS_OP_READ, off >> 9, (uint32_t)(chunk >> 9), 0);
        if (rc < 0) return rc;
        off += chunk;
        rem -= chunk;
    }
    if (s->has_ram) {
        memcpy(buf, s->hdd_volatile + byte_off, len);
    } else {
        memset(buf, 0, len);
    }
    return 0;
}

static int sim_hdd_write(btl_backend_t *be, uint64_t byte_off, const void *buf, size_t len, bool fua) {
    sim_be_t *s = (sim_be_t *)be->priv;
    size_t rem = len;
    uint64_t off = byte_off;
    while (rem > 0) {
        size_t chunk = (rem > 524288ULL) ? 524288ULL : rem;
        uint32_t fl = (fua && rem == chunk) ? HDS_REQ_FUA : 0U;
        int rc = sim_hdd_op(s, HDS_OP_WRITE, off >> 9, (uint32_t)(chunk >> 9), fl);
        if (rc < 0) return rc;
        off += chunk;
        rem -= chunk;
    }
    if (s->has_ram) {
        memcpy(s->hdd_volatile + byte_off, buf, len);
        if (fua) memcpy(s->hdd_durable + byte_off, buf, len);
    }
    return 0;
}

static int sim_hdd_flush(btl_backend_t *be) {
    sim_be_t *s = (sim_be_t *)be->priv;
    int rc = sim_hdd_op(s, HDS_OP_FLUSH, 0, 0, 0);
    if (rc == 0 && s->has_ram) {
        memcpy(s->hdd_durable, s->hdd_volatile, s->hdd_bytes);
    }
    return rc;
}

static int sim_hdd_reset_zone(btl_backend_t *be, uint32_t zone_idx) {
    sim_be_t *s = (sim_be_t *)be->priv;
    if (zone_idx < be->geom.nr_pmr_zones) return 0;
    int rc = sim_hdd_op(s, HDS_OP_ZONE_RESET, (uint64_t)zone_idx * HDS_ZONE_SECTORS_DEFAULT, 0, 0);
    if (rc == 0 && s->has_ram) {
        size_t zoff = (size_t)zone_idx * BTL_ZONE_BYTES;
        memset(s->hdd_volatile + zoff, 0, BTL_ZONE_BYTES);
        memset(s->hdd_durable + zoff, 0, BTL_ZONE_BYTES);
    }
    return rc;
}

static int sim_hdd_report_wp(btl_backend_t *be, uint32_t zone_idx, uint64_t *out_wp_bytes) {
    sim_be_t *s = (sim_be_t *)be->priv;
    if (zone_idx < be->geom.nr_pmr_zones) {
        *out_wp_bytes = ((uint64_t)zone_idx + 1ULL) * BTL_ZONE_BYTES;
        return 0;
    }
    hds_zone_desc_t zd;
    uint64_t matched = 0;
    hds_report_zones(s->hds, (uint64_t)zone_idx * HDS_ZONE_SECTORS_DEFAULT, 0, &zd, 1, &matched);
    if (zd.cond == HDS_ZC_FULL) {
        *out_wp_bytes = ((uint64_t)zone_idx + 1ULL) * BTL_ZONE_BYTES;
    } else {
        *out_wp_bytes = zd.wp_lba << 9;
    }
    return 0;
}

static void sim_charge_optane(sim_be_t *s, size_t len, bool is_write, bool fua) {
    /* Calibrated Optane 900P (measured on /dev/nvme2n1: 13.9 us 4K rd, 14.9 us 4K fua wr, 1204 MiB/s)
     * vs Optane Memory M10 16GB (PCIe 3.0 x2: 14.0 us 4K rd, 18.0 us 4K fua wr, 900 MiB/s rd / 145 MiB/s wr) */
    double base_us = is_write ? (s->m10_profile ? (fua ? 18.0 : 12.0) : (fua ? 14.9 : 10.5))
                              : (s->m10_profile ? 14.0 : 13.9);
    double bw_mib_s = is_write ? (s->m10_profile ? 145.0 : 1204.0)
                               : (s->m10_profile ? 900.0 : 1204.0);
    uint64_t xfer_ns = (len > 4096) ? (uint64_t)(((double)(len - 4096) / (bw_mib_s * 1048576.0)) * 1e9) : 0ULL;
    uint64_t op_ns = (uint64_t)(base_us * 1000.0) + xfer_ns;
    hds_ns_t st = (s->now_ns > s->opt_free_ns) ? s->now_ns : s->opt_free_ns;
    s->opt_free_ns = st + op_ns;
    s->now_ns = s->opt_free_ns;
    hds_advance(s->hds, s->now_ns);
}

static int sim_opt_read(btl_backend_t *be, uint64_t byte_off, void *buf, size_t len) {
    sim_be_t *s = (sim_be_t *)be->priv;
    if (byte_off + len > be->geom.optane_bytes) return -EINVAL;
    sim_charge_optane(s, len, false, false);
    if (s->has_ram && s->opt_volatile) memcpy(buf, s->opt_volatile + byte_off, len);
    else memset(buf, 0, len);
    return 0;
}

static int sim_opt_write(btl_backend_t *be, uint64_t byte_off, const void *buf, size_t len, bool fua) {
    sim_be_t *s = (sim_be_t *)be->priv;
    if (byte_off + len > be->geom.optane_bytes) return -EINVAL;
    sim_charge_optane(s, len, true, fua);
    if (s->has_ram && s->opt_volatile) {
        memcpy(s->opt_volatile + byte_off, buf, len);
        if (fua) memcpy(s->opt_durable + byte_off, buf, len);
    }
    return 0;
}

static int sim_opt_flush(btl_backend_t *be) {
    sim_be_t *s = (sim_be_t *)be->priv;
    if (be->geom.optane_bytes == 0) return 0;
    sim_charge_optane(s, 0, true, true);
    if (s->has_ram && s->opt_volatile) {
        memcpy(s->opt_durable, s->opt_volatile, s->opt_bytes);
    }
    return 0;
}

static uint64_t sim_now_ns(btl_backend_t *be) {
    sim_be_t *s = (sim_be_t *)be->priv;
    return s->now_ns;
}

static void sim_be_destroy(btl_backend_t *be) {
    if (!be) return;
    sim_be_t *s = (sim_be_t *)be->priv;
    if (s) {
        if (s->hds) hds_destroy(s->hds);
        free(s->hdd_durable);
        free(s->hdd_volatile);
        free(s->opt_durable);
        free(s->opt_volatile);
        free(s);
    }
    free(be);
}

btl_backend_t *btl_backend_sim_create(uint32_t nr_zones,
                                      uint32_t nr_pmr_zones,
                                      bool head_profile,
                                      uint64_t optane_bytes,
                                      bool optane_m10_profile,
                                      bool allocate_data_ram) {
    btl_backend_t *be = calloc(1, sizeof(*be));
    sim_be_t *s = calloc(1, sizeof(*s));
    hds_params_t hp;
    hds_default_params(&hp, nr_zones, nr_pmr_zones);
    hp.head_profile = head_profile;
    s->hds = hds_create(&hp, sim_hds_cb, s);
    s->m10_profile = optane_m10_profile;
    s->has_ram = allocate_data_ram;
    if (allocate_data_ram) {
        s->hdd_bytes = (size_t)nr_zones * BTL_ZONE_BYTES;
        s->hdd_durable = calloc(1, s->hdd_bytes);
        s->hdd_volatile = calloc(1, s->hdd_bytes);
        if (optane_bytes > 0) {
            s->opt_bytes = (size_t)optane_bytes;
            s->opt_durable = calloc(1, s->opt_bytes);
            s->opt_volatile = calloc(1, s->opt_bytes);
        }
    }

    be->priv = s;
    be->geom.nr_zones = hp.nr_zones;
    be->geom.nr_pmr_zones = hp.nr_pmr_zones;
    be->geom.optane_bytes = optane_bytes;
    be->geom.has_data_store = allocate_data_ram;
    be->hdd_read = sim_hdd_read;
    be->hdd_write = sim_hdd_write;
    be->hdd_flush = sim_hdd_flush;
    be->hdd_reset_zone = sim_hdd_reset_zone;
    be->hdd_report_wp = sim_hdd_report_wp;
    be->opt_read = sim_opt_read;
    be->opt_write = sim_opt_write;
    be->opt_flush = sim_opt_flush;
    be->now_ns = sim_now_ns;
    be->destroy = sim_be_destroy;
    return be;
}

struct hds_disk *btl_backend_sim_get_hds(btl_backend_t *be) {
    return ((sim_be_t *)be->priv)->hds;
}

uint64_t btl_backend_sim_elapsed_ns(btl_backend_t *be) {
    sim_be_t *s = (sim_be_t *)be->priv;
    hds_ns_t settled = s->now_ns + hds_estimate_settle_ns(s->hds);
    return (settled >= s->epoch_start_ns) ? (settled - s->epoch_start_ns) : 0ULL;
}

void btl_backend_sim_reset_epoch(btl_backend_t *be) {
    sim_be_t *s = (sim_be_t *)be->priv;
    s->now_ns = hds_quiesce(s->hds, s->now_ns);
    s->opt_free_ns = s->now_ns;
    hds_reset_stats(s->hds);
    s->epoch_start_ns = s->now_ns;
}

void btl_backend_sim_cut_power(btl_backend_t *be) {
    sim_be_t *s = (sim_be_t *)be->priv;
    /* Drop any un-flushed / non-FUA volatile writes on both HDD WCE and Optane! */
    if (s->has_ram) {
        memcpy(s->hdd_volatile, s->hdd_durable, s->hdd_bytes);
        if (s->opt_bytes > 0) {
            memcpy(s->opt_volatile, s->opt_durable, s->opt_bytes);
        }
    }
    hds_reset_controller(s->hds, s->now_ns);
}

/* =========================================================================
 * Core Engine On-Disk Structures & In-Memory State
 * ========================================================================= */
#define BTL_SB_MAGIC        0x42544C53U /* "BTLS" */
#define BTL_WAL_MAGIC       0x42544C57U /* "BTLW" */
#define BTL_VERSION         1U

/* PMR Zone 0 layout (256 MiB):
 *   [0   ..  64 MiB): Checkpoint Slot A (4K SB + L1 array; supports up to ~7.8M superpages = 15.6 TB!)
 *   [64  .. 128 MiB): Checkpoint Slot B
 *   [128 .. 256 MiB): Standalone PMR WAL & Coprime Phase-Skip Self-Describing FUA Journal (128 MiB = 16,384 x 8 KiB slots)
 */
#define BTL_CKPT_A_OFF      0ULL
#define BTL_CKPT_B_OFF      (64ULL * 1024ULL * 1024ULL)
#define BTL_PMR_JRNL_OFF    (128ULL * 1024ULL * 1024ULL)
#define BTL_PMR_JRNL_BYTES  (128ULL * 1024ULL * 1024ULL)
#define BTL_PMR_JRNL_SLOTS  16384U      /* 16,384 x 8 KiB = 128 MiB */
#define BTL_PHASESKIP_STEP  81U         /* 81 * 8 KiB = +648 KiB; gcd(81, 16384) == 1! */

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint64_t ckpt_gen;
    uint64_t committed_seq;
    uint32_t nr_zones;
    uint32_t nr_pmr_zones;
    uint32_t nr_exported_sps;
    uint32_t l1_bytes;
    uint32_t l1_crc32;
    uint32_t pmr_jrnl_step;
    uint64_t optane_bytes;
    uint32_t sb_crc32;
    uint8_t  pad[4096 - 60];
} __attribute__((packed)) btl_super_t;

typedef enum {
    WAL_REC_NONE        = 0,
    WAL_REC_FUA_4K      = 1, /* Single 4 KiB FUA write with inline 4 KiB payload in next block */
    WAL_REC_BATCH_MAP   = 2, /* Up to 190 metadata mappings committed at FLUSH */
} wal_rec_kind_t;

typedef struct {
    uint32_t op;        /* 1 = L2_T1_SLOT, 2 = L2_T0_SLOT, 3 = L1_DIRECT_SP, 4 = DISCARD_SP */
    uint32_t key;       /* lba4k (for L2) or logical_sp (for L1/DISCARD) */
    uint32_t val;       /* slot_idx or phys_sp */
    uint32_t aux;
} __attribute__((packed)) wal_item_t; /* 16 bytes */

#define WAL_MAX_ITEMS 250U /* 64B header + 250 * 16B = 4064B <= 4096B! */

typedef struct {
    uint32_t magic;
    uint16_t kind;
    uint16_t nr_items;
    uint64_t seq;
    uint64_t ckpt_gen_floor;
    uint32_t fua_lba4k;
    uint32_t fua_slot_id;
    uint32_t payload_crc32;
    uint32_t rec_crc32;
    uint8_t  reserved[24];
    wal_item_t items[WAL_MAX_ITEMS];
    uint8_t  tail_pad[32];
} __attribute__((packed)) btl_wal_page_t;

static_assert(sizeof(btl_super_t) == 4096, "btl_super_t must be 4096B");
static_assert(sizeof(btl_wal_page_t) == 4096, "btl_wal_page_t must be 4096B");

/* Open-Addressed L2 Exception Entry (8 bytes/slot!) */
#define L2_KEY_EMPTY        0xffffffffU
#define L2_KEY_TOMBSTONE    0xfffffffeU
#define L2_LOC_T0_BIT       0x80000000U
#define L2_LOC_ZERO         0x7ffffffeU  /* Zero-storage 4K TRIM tombstone! */
#define OWNER_RESERVED      0xfffffffeU  /* Slot reserved for unlocked in-flight write */

typedef struct {
    uint32_t lba4k;
    uint32_t loc;           /* bit 31: 1=T0 Optane, 0=T1 PMR (or L2_LOC_ZERO); bits 0..30: slot */
} l2_slot_t;

/* Per-SMR-Zone Tracking */
typedef struct {
    uint16_t wp_sp;         /* 0..128 (allocated superpages in zone) */
    uint16_t valid_sps;     /* Live mapped superpages remaining in zone */
    uint8_t  is_hot_band;
} smr_zone_t;

/* Superpage Write Coalescer Buffer (16 x 2 MiB: supports sequential & out-of-order >=64K chunks) */
#define NR_SEQ_STREAMS_V1   8U
#define NR_SEQ_STREAMS      16U
typedef struct {
    bool     active;
    bool     in_flight;      /* Pinned while unlocked 2 MiB SMR write is in progress */
    uint32_t sp_idx;
    uint32_t next_off_in_sp; /* 0..512 */
    uint32_t valid_cnt;      /* Number of buffered 4 KiB blocks (0..512) */
    uint64_t valid_bitmap[8];/* 512 bits: which 4K blocks in this 2 MiB buffer are buffered */
    uint64_t last_touch_seq;
    uint8_t *buf;            /* 2 MiB 4K-aligned buffer */
} seq_stream_t;

/* Group-FUA Waiter Item for Standalone PMR Mode */
#define PMR_GFUA_MAX        8U
typedef struct {
    uint32_t       lba4k;
    const uint8_t *src4k;
    bool           done;
    int            rc;
} pmr_gfua_item_t;

struct btl_engine {
    pthread_mutex_t lock;
    pthread_cond_t  sync_cv;        /* Group commit & SMR WP serialization wakeup */
    bool            smr_io_busy;    /* Preserves ZBC SMR sequential WP order across unlocked 2M writes */
    uint32_t        active_readers;
    btl_backend_t  *be;
    btl_config_t    cfg;
    btl_stats_t     stats;

    uint32_t       nr_zones;
    uint32_t       nr_pmr_zones;
    uint32_t       nr_smr_zones;
    uint32_t       reserve_smr_zones;
    uint32_t       nr_exported_sps;
    uint32_t       exported_blks4k;
    uint32_t       coloc_smr_start; /* Relative SMR zone index (0..nr_smr_zones-1) for PMR-colocated band */

    /* L1 Coarse 2 MiB Superpage Table + Reverse SMR Superpage Map */
    btl_l1_entry_t *l1;
    uint32_t       *rev_smr_sp;     /* nr_smr_zones * 128: logical sp_idx or UINT32_MAX */
    smr_zone_t     *smr_zones;
    int32_t         open_od_zone;   /* Active OD sequential SMR zone (-1 if none) */
    int32_t         open_hot_zone;  /* Active PMR-colocated fold SMR zone (-1 if none) */

    /* L2 Fine 4 KiB Exception Hash Table */
    l2_slot_t      *l2_tbl;
    uint32_t        l2_cap;         /* Power of 2 */
    uint32_t        l2_mask;
    uint32_t        l2_live;
    uint32_t        l2_tombs;
    uint32_t        l2_max_live;

    /* Tier T1: PMR Journal Ring + Write-Anywhere 4 KiB Exception Heap */
    uint32_t        t1_jrnl_slots;  /* 16,384 x 8 KiB slots in PMR Zone 0 [128M..256M) */
    uint32_t        t1_jrnl_step;
    uint32_t        t1_heap_slots;  /* (nr_pmr_zones - 1) * 65536 slots in PMR Zones 1.. */
    uint32_t        t1_total_slots; /* jrnl_data_slots (16384) + heap_slots */
    uint32_t        t1_alloc_hand;
    uint32_t        t1_used;
    uint32_t       *t1_owner_lba;   /* UINT32_MAX if free, OWNER_RESERVED if in-flight */

    /* Tier T0: Optional Intel Optane NVMe Pool */
    bool            t0_enabled;
    uint64_t        t0_wal_bytes;
    uint32_t        t0_wal_pages;
    uint32_t        t0_wal_cursor;
    uint64_t        t0_data_base;
    uint32_t        t0_cap_slots;
    uint32_t        t0_hand;
    uint32_t        t0_dirty_count;
    uint32_t        t0_dirty_target;
    uint32_t        t0_dirty_hwm;
    uint32_t        t0_meta_count;
    uint32_t        t0_meta_cap;
    uint32_t       *t0_owner_lba;   /* UINT32_MAX if free, OWNER_RESERVED if in-flight */
    uint8_t        *t0_flags;       /* bit0:dirty, bit1:meta, bits2..3:freq, bit4:draining, bit5:superseded */
    uint8_t        *t0_pins;        /* >0 while unlocked parallel Optane I/O is in flight */
    uint32_t       *t0_hash;        /* Fast clean+dirty lookup hash table for T0 (lba4k -> t0_slot) */
    uint32_t        t0_hash_mask;
    uint32_t        t0_hash_tombs;
    bool            drain_in_progress;

    /* LARC Second-Hit Ghost Filter & 16-Stream Sequential Read Detector */
    uint32_t       *ghost_ring;
    uint32_t        ghost_mask;
    uint32_t        ghost_hand;
    uint32_t        last_rd_end_lba;
    uint32_t        seq_rd_run_blks;
    struct {
        uint32_t end_lba;
        uint32_t run_blks;
    } rd_streams[16];
    uint32_t        rd_stream_rr;

    /* Superpage Write Coalescers */
    seq_stream_t    streams[NR_SEQ_STREAMS];
    uint64_t        op_seq;

    /* Pending WAL Batch, Group Commit, & Durability Tracking */
    uint64_t        ckpt_gen;
    uint64_t        wal_seq;
    uint64_t        wal_pending_epoch;
    uint64_t        wal_durable_epoch;
    bool            wal_sync_busy;
    bool            hdd_media_unflushed; /* Foreground HDD data awaiting FLUSH */
    bool            opt_media_unflushed;

    /* Standalone PMR Group-FUA Queue */
    bool            pmr_gfua_busy;
    pmr_gfua_item_t *pmr_gfua_waiters[64];
    uint32_t        pmr_gfua_cnt;

    btl_wal_page_t *pending_wal;    /* 4K aligned */
    btl_wal_page_t *syncing_wal;    /* 4K aligned scratch for unlocked WAL commit */
    uint8_t        *pmr_group_buf;  /* 64K aligned scratch for multi-slot PMR Group-FUA */
    uint8_t        *drain_256k_buf; /* 256K aligned scratch for batched sequential T0->T1 drain */
    uint8_t        *io_4k_scratch;  /* 8K aligned */
    uint8_t        *fold_2m_buf;    /* 2 MiB aligned */
};

void btl_default_config(btl_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->enable_optane = true;
    cfg->enable_seq_bypass = true;
    cfg->enable_larc_ghost = true;
    cfg->enable_meta_pin = true;
    cfg->enable_seq_read_bypass = true;
    cfg->enable_pmr_phaseskip = true;
    cfg->enable_radial_tiering = true;
    cfg->optane_write_through = false;
    cfg->enable_sp_coalesce_v2 = true;
    cfg->enable_span_read_patch = true;
    cfg->enable_fine_trim_4k = true;
    cfg->enable_group_commit = true;
    cfg->enable_batch_drain_v2 = true;
    cfg->pmr_coloc_smr_zone = 0;
    cfg->reserve_smr_zones = 0;
    cfg->fold_exc_thresh = 128U;
    cfg->max_l2_exceptions = 0;
}

void btl_config_set_v1(btl_config_t *cfg) {
    cfg->enable_sp_coalesce_v2 = false;
    cfg->enable_span_read_patch = false;
    cfg->enable_fine_trim_4k = false;
    cfg->enable_group_commit = false;
    cfg->enable_batch_drain_v2 = false;
}

static uint32_t next_pow2_u32(uint32_t x) {
    if (x <= 16U) return 16U;
    x--;
    x |= x >> 1;
    x |= x >> 2;
    x |= x >> 4;
    x |= x >> 8;
    x |= x >> 16;
    return x + 1U;
}

static inline uint32_t hash_u32(uint32_t k) {
    k ^= k >> 16;
    k *= 0x7feb352dU;
    k ^= k >> 15;
    k *= 0x846ca68bU;
    k ^= k >> 16;
    return k;
}

/* =========================================================================
 * L2 Exception Hash Table & T0 Clean-Cache Hash Helpers
 * ========================================================================= */
static void l2_rehash(btl_engine_t *e) {
    l2_slot_t *old = e->l2_tbl;
    l2_slot_t *nt = malloc((size_t)e->l2_cap * sizeof(l2_slot_t));
    for (uint32_t i = 0; i < e->l2_cap; i++) {
        nt[i].lba4k = L2_KEY_EMPTY;
        nt[i].loc = 0;
    }
    for (uint32_t i = 0; i < e->l2_cap; i++) {
        uint32_t k = old[i].lba4k;
        if (k != L2_KEY_EMPTY && k != L2_KEY_TOMBSTONE) {
            uint32_t idx = hash_u32(k) & e->l2_mask;
            while (nt[idx].lba4k != L2_KEY_EMPTY) idx = (idx + 1U) & e->l2_mask;
            nt[idx] = old[i];
        }
    }
    free(old);
    e->l2_tbl = nt;
    e->l2_tombs = 0;
}

static bool l2_lookup(const btl_engine_t *e, uint32_t lba4k, uint32_t *out_loc) {
    uint32_t idx = hash_u32(lba4k) & e->l2_mask;
    for (uint32_t pr = 0; pr < e->l2_cap; pr++) {
        uint32_t k = e->l2_tbl[idx].lba4k;
        if (k == lba4k) {
            *out_loc = e->l2_tbl[idx].loc;
            return true;
        }
        if (k == L2_KEY_EMPTY) return false;
        idx = (idx + 1U) & e->l2_mask;
    }
    return false;
}

static void l2_upsert(btl_engine_t *e, uint32_t lba4k, uint32_t loc, bool *out_was_new) {
    if (e->l2_tombs >= (e->l2_cap >> 2)) {
        l2_rehash(e);
    }
    uint32_t idx = hash_u32(lba4k) & e->l2_mask;
    int32_t first_tomb = -1;
    for (uint32_t pr = 0; pr < e->l2_cap; pr++) {
        uint32_t k = e->l2_tbl[idx].lba4k;
        if (k == lba4k) {
            e->l2_tbl[idx].loc = loc;
            if (out_was_new) *out_was_new = false;
            return;
        }
        if (k == L2_KEY_TOMBSTONE && first_tomb < 0) first_tomb = (int32_t)idx;
        if (k == L2_KEY_EMPTY) {
            uint32_t dst = (first_tomb >= 0) ? (uint32_t)first_tomb : idx;
            if (first_tomb >= 0 && e->l2_tombs > 0) e->l2_tombs--;
            e->l2_tbl[dst].lba4k = lba4k;
            e->l2_tbl[dst].loc = loc;
            e->l2_live++;
            if (out_was_new) *out_was_new = true;
            return;
        }
        idx = (idx + 1U) & e->l2_mask;
    }
    if (first_tomb >= 0) {
        if (e->l2_tombs > 0) e->l2_tombs--;
        e->l2_tbl[first_tomb].lba4k = lba4k;
        e->l2_tbl[first_tomb].loc = loc;
        e->l2_live++;
        if (out_was_new) *out_was_new = true;
    }
}

static bool l2_remove(btl_engine_t *e, uint32_t lba4k, uint32_t *out_old_loc) {
    uint32_t idx = hash_u32(lba4k) & e->l2_mask;
    for (uint32_t pr = 0; pr < e->l2_cap; pr++) {
        uint32_t k = e->l2_tbl[idx].lba4k;
        if (k == lba4k) {
            if (out_old_loc) *out_old_loc = e->l2_tbl[idx].loc;
            e->l2_tbl[idx].lba4k = L2_KEY_TOMBSTONE;
            e->l2_tbl[idx].loc = 0;
            e->l2_live--;
            e->l2_tombs++;
            return true;
        }
        if (k == L2_KEY_EMPTY) return false;
        idx = (idx + 1U) & e->l2_mask;
    }
    return false;
}

#define T0F_DIRTY       (1U << 0)
#define T0F_META        (1U << 1)
#define T0F_DRAINING    (1U << 4)
#define T0F_SUPERSEDED  (1U << 5)
#define T0_HASH_EMPTY   0xffffffffU
#define T0_HASH_TOMB    0xfffffffeU

static void t0_hash_rehash(btl_engine_t *e) {
    uint32_t hcap = e->t0_hash_mask + 1U;
    memset(e->t0_hash, 0xff, (size_t)hcap * sizeof(uint32_t));
    e->t0_hash_tombs = 0;
    for (uint32_t s = 0; s < e->t0_cap_slots; s++) {
        uint32_t k = e->t0_owner_lba[s];
        if (k < OWNER_RESERVED) {
            uint32_t idx = hash_u32(k) & e->t0_hash_mask;
            while (e->t0_hash[idx] != T0_HASH_EMPTY) idx = (idx + 1U) & e->t0_hash_mask;
            e->t0_hash[idx] = s;
        }
    }
}

static bool t0_hash_find(const btl_engine_t *e, uint32_t lba4k, uint32_t *out_slot) {
    if (!e->t0_enabled || lba4k >= OWNER_RESERVED) return false;
    uint32_t hcap = e->t0_hash_mask + 1U;
    uint32_t idx = hash_u32(lba4k) & e->t0_hash_mask;
    for (uint32_t pr = 0; pr < hcap; pr++) {
        uint32_t s = e->t0_hash[idx];
        if (s == T0_HASH_EMPTY) return false;
        if (s != T0_HASH_TOMB && e->t0_owner_lba[s] == lba4k) {
            *out_slot = s;
            return true;
        }
        idx = (idx + 1U) & e->t0_hash_mask;
    }
    return false;
}

static void t0_hash_insert(btl_engine_t *e, uint32_t lba4k, uint32_t slot) {
    uint32_t hcap = e->t0_hash_mask + 1U;
    if (e->t0_hash_tombs >= (hcap >> 2)) {
        t0_hash_rehash(e);
    }
    uint32_t idx = hash_u32(lba4k) & e->t0_hash_mask;
    int32_t tomb = -1;
    for (uint32_t pr = 0; pr < hcap; pr++) {
        uint32_t s = e->t0_hash[idx];
        if (s == T0_HASH_EMPTY) {
            uint32_t dst = (tomb >= 0) ? (uint32_t)tomb : idx;
            if (tomb >= 0 && e->t0_hash_tombs > 0) e->t0_hash_tombs--;
            e->t0_hash[dst] = slot;
            return;
        }
        if (s == T0_HASH_TOMB) {
            if (tomb < 0) tomb = (int32_t)idx;
        } else if (e->t0_owner_lba[s] == lba4k) {
            e->t0_hash[idx] = slot;
            return;
        }
        idx = (idx + 1U) & e->t0_hash_mask;
    }
    if (tomb >= 0) {
        if (e->t0_hash_tombs > 0) e->t0_hash_tombs--;
        e->t0_hash[tomb] = slot;
    }
}

static void t0_hash_erase(btl_engine_t *e, uint32_t lba4k, uint32_t slot) {
    if (!e->t0_enabled) return;
    uint32_t hcap = e->t0_hash_mask + 1U;
    uint32_t idx = hash_u32(lba4k) & e->t0_hash_mask;
    for (uint32_t pr = 0; pr < hcap; pr++) {
        uint32_t s = e->t0_hash[idx];
        if (s == T0_HASH_EMPTY) return;
        if (s == slot || (s != T0_HASH_TOMB && e->t0_owner_lba[s] == lba4k)) {
            e->t0_hash[idx] = T0_HASH_TOMB;
            e->t0_hash_tombs++;
            return;
        }
        idx = (idx + 1U) & e->t0_hash_mask;
    }
}

static void t0_free_slot(btl_engine_t *e, uint32_t s) {
    if (s >= e->t0_cap_slots) return;
    if (e->t0_flags[s] & T0F_DRAINING) {
        /* Slot is currently being read by unlocked T0->T1 batch drain; mark superseded! */
        e->t0_flags[s] |= T0F_SUPERSEDED;
        if (e->t0_owner_lba[s] < OWNER_RESERVED) {
            t0_hash_erase(e, e->t0_owner_lba[s], s);
        }
        return;
    }
    if (e->t0_pins[s] > 0) {
        if (e->t0_owner_lba[s] < OWNER_RESERVED) {
            t0_hash_erase(e, e->t0_owner_lba[s], s);
        }
        if (e->t0_flags[s] & T0F_DIRTY) {
            e->t0_flags[s] &= ~T0F_DIRTY;
            if (e->t0_dirty_count > 0) e->t0_dirty_count--;
        }
        if (e->t0_flags[s] & T0F_META) {
            e->t0_flags[s] &= ~T0F_META;
            if (e->t0_meta_count > 0) e->t0_meta_count--;
        }
        e->t0_owner_lba[s] = OWNER_RESERVED;
        return;
    }
    uint32_t old_lba = e->t0_owner_lba[s];
    if (old_lba != UINT32_MAX) {
        if (old_lba < OWNER_RESERVED) t0_hash_erase(e, old_lba, s);
        if (e->t0_flags[s] & T0F_DIRTY) {
            if (e->t0_dirty_count > 0) e->t0_dirty_count--;
        }
        if (e->t0_flags[s] & T0F_META) {
            if (e->t0_meta_count > 0) e->t0_meta_count--;
        }
        e->t0_owner_lba[s] = UINT32_MAX;
        e->t0_flags[s] = 0;
    }
}

static uint64_t t1_slot_byte_off(const btl_engine_t *e, uint32_t t1_slot) {
    (void)e;
    if (t1_slot < BTL_PMR_JRNL_SLOTS) {
        /* Inline payload half of PMR Zone 0 journal slot s: [128M + s*8K + 4K] */
        return BTL_PMR_JRNL_OFF + (uint64_t)t1_slot * 8192ULL + 4096ULL;
    }
    uint32_t heap_idx = t1_slot - BTL_PMR_JRNL_SLOTS;
    return BTL_ZONE_BYTES + (uint64_t)heap_idx * BTL_BLK_BYTES; /* PMR Zone 1+ */
}

static uint64_t t0_slot_byte_off(const btl_engine_t *e, uint32_t t0_slot) {
    return e->t0_data_base + (uint64_t)t0_slot * BTL_BLK_BYTES;
}

static void t1_free_slot(btl_engine_t *e, uint32_t s) {
    if (s == L2_LOC_ZERO) return;
    if (s < e->t1_total_slots && e->t1_owner_lba[s] != UINT32_MAX) {
        e->t1_owner_lba[s] = UINT32_MAX;
        if (s >= BTL_PMR_JRNL_SLOTS && e->t1_used > 0) e->t1_used--;
    }
}

static int t1_alloc_heap_slot(btl_engine_t *e, uint32_t owner_lba, uint32_t *out_slot) {
    for (uint32_t n = 0; n < e->t1_heap_slots; n++) {
        uint32_t idx = (e->t1_alloc_hand + n) % e->t1_heap_slots;
        uint32_t s = BTL_PMR_JRNL_SLOTS + idx;
        if (e->t1_owner_lba[s] == UINT32_MAX) {
            e->t1_owner_lba[s] = owner_lba;
            e->t1_used++;
            e->t1_alloc_hand = (idx + 1U) % e->t1_heap_slots;
            *out_slot = s;
            return 0;
        }
    }
    return -ENOSPC;
}

static int t1_alloc_contiguous_heap(btl_engine_t *e, uint32_t count, uint32_t *out_base_slot) {
    if (count == 0 || count > e->t1_heap_slots) return -ENOSPC;
    if (count == 1U) return t1_alloc_heap_slot(e, OWNER_RESERVED, out_base_slot);

    uint32_t run = 0, run_start = 0;
    for (uint32_t scanned = 0; scanned < e->t1_heap_slots + count; scanned++) {
        uint32_t idx = (e->t1_alloc_hand + scanned) % e->t1_heap_slots;
        if (idx == 0 && run > 0) run = 0; /* Do not wrap across end of PMR heap */
        uint32_t s = BTL_PMR_JRNL_SLOTS + idx;
        if (e->t1_owner_lba[s] == UINT32_MAX) {
            if (run == 0) run_start = idx;
            run++;
            if (run == count) {
                for (uint32_t k = 0; k < count; k++) {
                    e->t1_owner_lba[BTL_PMR_JRNL_SLOTS + run_start + k] = OWNER_RESERVED;
                }
                e->t1_used += count;
                e->t1_alloc_hand = (run_start + count) % e->t1_heap_slots;
                *out_base_slot = BTL_PMR_JRNL_SLOTS + run_start;
                return 0;
            }
        } else {
            run = 0;
        }
    }
    return -ENOSPC;
}

/* =========================================================================
 * WAL / Journal Persistence & SMR Zone Allocator
 * ========================================================================= */
static int flush_pending_wal(btl_engine_t *e, bool force_hdd_sync);
static int drain_t0_dirty_batch(btl_engine_t *e, uint32_t max_blks);
static int fold_one_superpage(btl_engine_t *e, int32_t forced_sp);

static int append_wal_item_ex(btl_engine_t *e, uint32_t op, uint32_t key, uint32_t val, uint32_t aux) {
    btl_wal_page_t *wp = e->pending_wal;
    if (wp->nr_items >= WAL_MAX_ITEMS) {
        int rc = flush_pending_wal(e, false);
        if (rc < 0) return rc;
    }
    if (wp->nr_items == 0) e->wal_pending_epoch++;
    uint16_t idx = wp->nr_items++;
    wp->items[idx] = (wal_item_t){ .op = op, .key = key, .val = val, .aux = aux };
    return 0;
}

static int append_wal_item(btl_engine_t *e, uint32_t op, uint32_t key, uint32_t val) {
    return append_wal_item_ex(e, op, key, val, 0U);
}

static int write_pmr_journal_slot(btl_engine_t *e, uint32_t slot, const void *buf, size_t len, bool fua) {
    /* If slot's inline data block (slot < 16384) still holds a live L2 exception, relocate it first! */
    if (e->t1_owner_lba[slot] != UINT32_MAX) {
        uint32_t live_lba = e->t1_owner_lba[slot];
        uint32_t cur_loc = 0;
        if (l2_lookup(e, live_lba, &cur_loc) && !(cur_loc & L2_LOC_T0_BIT) && cur_loc == slot) {
            uint32_t new_s = 0;
            if (t1_alloc_heap_slot(e, live_lba, &new_s) == 0) {
                uint8_t tmp[4096] __attribute__((aligned(4096)));
                if (e->be->hdd_read(e->be, t1_slot_byte_off(e, slot), tmp, 4096) == 0 &&
                    e->be->hdd_write(e->be, t1_slot_byte_off(e, new_s), tmp, 4096, false) == 0) {
                    e->stats.hdd_bytes_read += 4096;
                    e->stats.hdd_bytes_written += 4096;
                    l2_upsert(e, live_lba, new_s, NULL);
                    e->hdd_media_unflushed = true;
                }
            }
        }
        e->t1_owner_lba[slot] = UINT32_MAX;
    }
    uint64_t off = BTL_PMR_JRNL_OFF + (uint64_t)slot * 8192ULL;
    int rc = e->be->hdd_write(e->be, off, buf, len, fua);
    if (rc == 0) e->stats.hdd_bytes_written += len;
    return rc;
}

static uint32_t next_pmr_jrnl_slot(btl_engine_t *e) {
    uint32_t step = e->t1_jrnl_step++;
    if (e->cfg.enable_pmr_phaseskip) {
        return (step * BTL_PHASESKIP_STEP) & (BTL_PMR_JRNL_SLOTS - 1U);
    }
    return step & (BTL_PMR_JRNL_SLOTS - 1U);
}

static int flush_pending_wal(btl_engine_t *e, bool force_hdd_sync) {
    bool can_unlock = e->be->geom.thread_safe_reads && e->cfg.enable_group_commit;

    if (!can_unlock) {
        btl_wal_page_t *wp = e->pending_wal;
        if (e->hdd_media_unflushed && (force_hdd_sync || !e->t0_enabled || wp->nr_items > 0)) {
            bool has_hdd_ref = force_hdd_sync || !e->t0_enabled;
            if (!has_hdd_ref) {
                for (uint16_t i = 0; i < wp->nr_items; i++) {
                    if (wp->items[i].op == 1 || wp->items[i].op == 3) { has_hdd_ref = true; break; }
                }
            }
            if (has_hdd_ref) {
                int rc = e->be->hdd_flush(e->be);
                if (rc < 0) return rc;
                e->hdd_media_unflushed = false;
            }
        }
        if (e->opt_media_unflushed && e->t0_enabled) {
            int rc = e->be->opt_flush(e->be);
            if (rc < 0) return rc;
            e->opt_media_unflushed = false;
        }
        if (wp->nr_items == 0) return 0;

        wp->magic = BTL_WAL_MAGIC;
        wp->kind = WAL_REC_BATCH_MAP;
        wp->seq = ++e->wal_seq;
        wp->ckpt_gen_floor = e->ckpt_gen;
        wp->rec_crc32 = 0;
        wp->rec_crc32 = btl_crc32(0, wp, sizeof(*wp));

        int rc = 0;
        if (e->t0_enabled && !e->cfg.optane_write_through) {
            uint64_t off = (uint64_t)(e->t0_wal_cursor % e->t0_wal_pages) * BTL_BLK_BYTES;
            e->t0_wal_cursor++;
            rc = e->be->opt_write(e->be, off, wp, sizeof(*wp), true);
            if (rc == 0) {
                e->stats.optane_bytes_written += sizeof(*wp);
                e->stats.t0_wal_fua_writes++;
            }
        } else {
            uint32_t jslot = next_pmr_jrnl_slot(e);
            rc = write_pmr_journal_slot(e, jslot, wp, sizeof(*wp), true);
            if (rc == 0) e->stats.t1_fua_journal_writes++;
        }
        e->wal_durable_epoch = e->wal_pending_epoch;
        memset(wp, 0, sizeof(*wp));
        return rc;
    }

    /* v2 Lock-Dropped Group Commit Path:
     * Multiple threads arriving while a WAL/media sync is in flight coalesce into the
     * next batch without blocking readers or writers! */
    uint64_t target_epoch = e->wal_pending_epoch;
    bool need_hdd = e->hdd_media_unflushed && (force_hdd_sync || !e->t0_enabled);
    if (!need_hdd && e->hdd_media_unflushed) {
        for (uint16_t i = 0; i < e->pending_wal->nr_items; i++) {
            if (e->pending_wal->items[i].op == 1 || e->pending_wal->items[i].op == 3) {
                need_hdd = true;
                break;
            }
        }
    }

    while (e->wal_sync_busy) {
        if (e->wal_durable_epoch >= target_epoch && !need_hdd && !e->opt_media_unflushed) {
            e->stats.group_commit_saves++;
            return 0;
        }
        pthread_cond_wait(&e->sync_cv, &e->lock);
        if (e->wal_durable_epoch >= target_epoch && !need_hdd && !e->opt_media_unflushed) {
            e->stats.group_commit_saves++;
            return 0;
        }
    }

    bool do_opt_flush = e->opt_media_unflushed && e->t0_enabled;
    e->opt_media_unflushed = false;
    if (need_hdd) e->hdd_media_unflushed = false;

    bool has_wal_items = (e->pending_wal->nr_items > 0);
    uint64_t committing_epoch = e->wal_pending_epoch;
    uint64_t opt_wal_off = 0;
    uint32_t pmr_jslot = 0;
    bool wal_to_optane = (e->t0_enabled && !e->cfg.optane_write_through);

    if (has_wal_items) {
        if (e->pending_wal->nr_items > 1U) {
            e->stats.group_commit_saves += (e->pending_wal->nr_items - 1U);
        }
        memcpy(e->syncing_wal, e->pending_wal, sizeof(btl_wal_page_t));
        memset(e->pending_wal, 0, sizeof(btl_wal_page_t));
        e->syncing_wal->magic = BTL_WAL_MAGIC;
        e->syncing_wal->kind = WAL_REC_BATCH_MAP;
        e->syncing_wal->seq = ++e->wal_seq;
        e->syncing_wal->ckpt_gen_floor = e->ckpt_gen;
        e->syncing_wal->rec_crc32 = 0;
        e->syncing_wal->rec_crc32 = btl_crc32(0, e->syncing_wal, sizeof(*e->syncing_wal));

        if (wal_to_optane) {
            opt_wal_off = (uint64_t)(e->t0_wal_cursor % e->t0_wal_pages) * BTL_BLK_BYTES;
            e->t0_wal_cursor++;
        } else {
            pmr_jslot = next_pmr_jrnl_slot(e);
            /* Relocate live inline owner under lock if needed before unlocked journal write */
            if (e->t1_owner_lba[pmr_jslot] < OWNER_RESERVED) {
                uint32_t live_lba = e->t1_owner_lba[pmr_jslot];
                uint32_t cur_loc = 0;
                if (l2_lookup(e, live_lba, &cur_loc) && cur_loc == pmr_jslot) {
                    uint32_t new_s = 0;
                    if (t1_alloc_heap_slot(e, live_lba, &new_s) == 0) {
                        uint8_t tmp[4096] __attribute__((aligned(4096)));
                        if (e->be->hdd_read(e->be, t1_slot_byte_off(e, pmr_jslot), tmp, 4096) == 0 &&
                            e->be->hdd_write(e->be, t1_slot_byte_off(e, new_s), tmp, 4096, false) == 0) {
                            e->stats.hdd_bytes_read += 4096;
                            e->stats.hdd_bytes_written += 4096;
                            l2_upsert(e, live_lba, new_s, NULL);
                            need_hdd = true;
                        }
                    }
                }
                e->t1_owner_lba[pmr_jslot] = UINT32_MAX;
            }
        }
    }

    if (!need_hdd && !do_opt_flush && !has_wal_items) return 0;

    e->wal_sync_busy = true;
    pthread_mutex_unlock(&e->lock);

    int rc = 0;
    if (need_hdd) {
        rc = e->be->hdd_flush(e->be);
    }
    if (rc == 0 && do_opt_flush) {
        rc = e->be->opt_flush(e->be);
    }
    if (rc == 0 && has_wal_items) {
        if (wal_to_optane) {
            rc = e->be->opt_write(e->be, opt_wal_off, e->syncing_wal, sizeof(btl_wal_page_t), true);
        } else {
            uint64_t off = BTL_PMR_JRNL_OFF + (uint64_t)pmr_jslot * 8192ULL;
            rc = e->be->hdd_write(e->be, off, e->syncing_wal, sizeof(btl_wal_page_t), true);
        }
    }

    pthread_mutex_lock(&e->lock);
    if (rc == 0 && has_wal_items) {
        if (wal_to_optane) {
            e->stats.optane_bytes_written += sizeof(btl_wal_page_t);
            e->stats.t0_wal_fua_writes++;
        } else {
            e->stats.hdd_bytes_written += sizeof(btl_wal_page_t);
            e->stats.t1_fua_journal_writes++;
        }
        if (committing_epoch > e->wal_durable_epoch) {
            e->wal_durable_epoch = committing_epoch;
        }
    }
    e->wal_sync_busy = false;
    pthread_cond_broadcast(&e->sync_cv);
    return rc;
}

static void retire_old_smr_sp(btl_engine_t *e, uint32_t phys_sp_1based) {
    if (phys_sp_1based == BTL_L1_UNMAPPED) return;
    uint32_t idx = phys_sp_1based - 1U;
    uint32_t z = idx / BTL_SPS_PER_ZONE;
    e->rev_smr_sp[idx] = UINT32_MAX;
    if (e->smr_zones[z].valid_sps > 0) {
        e->smr_zones[z].valid_sps--;
        /* Instant zero-copy zone reset when a full/closed SMR zone loses its last valid superpage! */
        if (e->active_readers == 0 &&
            e->smr_zones[z].valid_sps == 0 && e->smr_zones[z].wp_sp == BTL_SPS_PER_ZONE &&
            (int32_t)z != e->open_od_zone && (int32_t)z != e->open_hot_zone) {
            if (e->be->hdd_reset_zone(e->be, e->nr_pmr_zones + z) == 0) {
                e->smr_zones[z].wp_sp = 0;
                e->stats.smr_zones_reset_free++;
            }
        }
    }
}

static int compact_victim_smr_zone(btl_engine_t *e);

static int alloc_smr_superpage(btl_engine_t *e, bool hot_colocated, uint32_t logical_sp, uint32_t *out_phys_sp_1based) {
    bool use_hot = hot_colocated && e->cfg.enable_radial_tiering;
    int32_t *open_z = use_hot ? &e->open_hot_zone : &e->open_od_zone;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (*open_z >= 0 && e->smr_zones[*open_z].wp_sp < BTL_SPS_PER_ZONE) {
            uint32_t z = (uint32_t)(*open_z);
            uint32_t sp_off = e->smr_zones[z].wp_sp++;
            if (e->smr_zones[z].wp_sp == BTL_SPS_PER_ZONE) *open_z = -1;
            e->smr_zones[z].valid_sps++;
            uint32_t flat = z * BTL_SPS_PER_ZONE + sp_off;
            e->rev_smr_sp[flat] = logical_sp;
            if (use_hot) e->stats.smr_coloc_superpages++;
            else e->stats.smr_od_superpages++;
            *out_phys_sp_1based = flat + 1U;
            return 0;
        }

        /* Find a fresh empty SMR zone:
         *   - Direct sequential streams search from OD (smr_z = 0 upward, fastest ZBR 242 MiB/s!)
         *   - Hot fold superpages search outward from coloc_smr_start (u ~ u_PMR = 0.673, 5.6 ms seek!) */
        int32_t best_z = -1;
        if (!use_hot) {
            for (uint32_t z = 0; z < e->nr_smr_zones; z++) {
                if (e->smr_zones[z].wp_sp == 0 && e->smr_zones[z].valid_sps == 0 &&
                    (int32_t)z != e->open_hot_zone) {
                    best_z = (int32_t)z;
                    break;
                }
            }
        } else {
            for (uint32_t d = 0; d < e->nr_smr_zones; d++) {
                int64_t hi = (int64_t)e->coloc_smr_start + (int64_t)d;
                int64_t lo = (int64_t)e->coloc_smr_start - (int64_t)d;
                if (hi < (int64_t)e->nr_smr_zones &&
                    e->smr_zones[hi].wp_sp == 0 && e->smr_zones[hi].valid_sps == 0 &&
                    (int32_t)hi != e->open_od_zone) {
                    best_z = (int32_t)hi;
                    break;
                }
                if (lo >= 0 &&
                    e->smr_zones[lo].wp_sp == 0 && e->smr_zones[lo].valid_sps == 0 &&
                    (int32_t)lo != e->open_od_zone) {
                    best_z = (int32_t)lo;
                    break;
                }
            }
        }

        if (best_z >= 0) {
            e->be->hdd_reset_zone(e->be, e->nr_pmr_zones + (uint32_t)best_z);
            e->smr_zones[best_z].wp_sp = 0;
            e->smr_zones[best_z].is_hot_band = use_hot ? 1 : 0;
            *open_z = best_z;
            continue;
        }

        /* Reclaim a fragmented SMR zone via preemptible 2 MiB superpage compaction */
        if (compact_victim_smr_zone(e) < 0) break;
    }
    return -ENOSPC;
}

static uint64_t smr_sp_byte_off(const btl_engine_t *e, uint32_t phys_sp_1based) {
    uint32_t idx = phys_sp_1based - 1U;
    uint32_t z = idx / BTL_SPS_PER_ZONE;
    uint32_t off_sp = idx % BTL_SPS_PER_ZONE;
    return (uint64_t)(e->nr_pmr_zones + z) * BTL_ZONE_BYTES + (uint64_t)off_sp * BTL_SP_BYTES;
}

static int compact_victim_smr_zone(btl_engine_t *e) {
    int32_t vic = -1;
    uint16_t best_valid = BTL_SPS_PER_ZONE;
    for (uint32_t z = 0; z < e->nr_smr_zones; z++) {
        if ((int32_t)z == e->open_od_zone || (int32_t)z == e->open_hot_zone) continue;
        if (e->smr_zones[z].wp_sp > 0 && e->smr_zones[z].valid_sps < best_valid) {
            best_valid = e->smr_zones[z].valid_sps;
            vic = (int32_t)z;
        }
    }
    if (vic < 0) return -ENOSPC;

    /* Ensure open_hot_zone points to a different zone */
    for (uint32_t sp_i = 0; sp_i < e->smr_zones[vic].wp_sp; sp_i++) {
        uint32_t flat = (uint32_t)vic * BTL_SPS_PER_ZONE + sp_i;
        uint32_t lsp = e->rev_smr_sp[flat];
        if (lsp == UINT32_MAX || e->l1[lsp].phys_sp != flat + 1U) continue;

        /* Relocate this valid 2 MiB superpage (folding any exceptions at the same time!) */
        int rc = fold_one_superpage(e, (int32_t)lsp);
        if (rc < 0) return rc;
    }
    e->be->hdd_reset_zone(e->be, e->nr_pmr_zones + (uint32_t)vic);
    e->smr_zones[vic].wp_sp = 0;
    e->smr_zones[vic].valid_sps = 0;
    e->stats.smr_gc_compactions++;
    return 0;
}

/* =========================================================================
 * Tier T0 Eviction, Admission, & Drain to T1 PMR
 * ========================================================================= */
static int drain_one_t0_slot_to_t1(btl_engine_t *e, uint32_t t0_s) {
    uint32_t lba4k = e->t0_owner_lba[t0_s];
    if (lba4k == UINT32_MAX || !(e->t0_flags[t0_s] & T0F_DIRTY)) return 0;

    uint32_t t1_s = 0;
    if (t1_alloc_heap_slot(e, lba4k, &t1_s) < 0) {
        int rc = fold_one_superpage(e, -1);
        if (rc < 0) return rc;
        if (t1_alloc_heap_slot(e, lba4k, &t1_s) < 0) return -ENOSPC;
    }

    int rc = e->be->opt_read(e->be, t0_slot_byte_off(e, t0_s), e->io_4k_scratch, BTL_BLK_BYTES);
    if (rc < 0) { t1_free_slot(e, t1_s); return rc; }
    e->stats.optane_bytes_read += BTL_BLK_BYTES;

    rc = e->be->hdd_write(e->be, t1_slot_byte_off(e, t1_s), e->io_4k_scratch, BTL_BLK_BYTES, false);
    if (rc < 0) { t1_free_slot(e, t1_s); return rc; }
    e->stats.hdd_bytes_written += BTL_BLK_BYTES;
    e->stats.t1_heap_writes++;
    e->stats.t0_to_t1_drained_blks++;
    e->hdd_media_unflushed = true;

    /* Update L2 to point to T1 PMR, AND flip T0 slot dirty->clean IN-PLACE (zero extra Optane write!) */
    l2_upsert(e, lba4k, t1_s, NULL);
    append_wal_item(e, 1U, lba4k, t1_s);
    e->t0_flags[t0_s] &= ~T0F_DIRTY;
    if (e->t0_dirty_count > 0) e->t0_dirty_count--;
    return 0;
}

static int drain_t0_dirty_batch(btl_engine_t *e, uint32_t max_blks) {
    if (!e->t0_enabled || e->t0_dirty_count == 0) return 0;

    /* Legacy v1 single-block lock-held drain (--v1-compat) */
    if (!e->cfg.enable_batch_drain_v2 || !e->be->geom.thread_safe_reads) {
        uint32_t drained = 0;
        for (uint32_t scanned = 0; scanned < e->t0_cap_slots && drained < max_blks; scanned++) {
            uint32_t s = (e->t0_hand + scanned) % e->t0_cap_slots;
            if ((e->t0_flags[s] & T0F_DIRTY) && !(e->t0_flags[s] & T0F_DRAINING) && e->t0_pins[s] == 0) {
                uint8_t freq = (e->t0_flags[s] >> 2) & 3U;
                if (freq > 1 && e->t0_dirty_count < e->t0_dirty_hwm) {
                    e->t0_flags[s] = (e->t0_flags[s] & 3U) | ((freq - 1U) << 2);
                    continue;
                }
                int rc = drain_one_t0_slot_to_t1(e, s);
                if (rc < 0) return rc;
                drained++;
            }
        }
        return 0;
    }

    /* v2 Lock-Dropped 256 KiB Sequential Batch Drain:
     * Gathers up to 64 cold dirty T0 blocks, writes ONE contiguous sequential PMR chunk
     * + hdd_flush OUTSIDE e->lock so Optane hits & foreground FLUSHes never stall! */
    if (e->drain_in_progress) return 0;
    if (max_blks > 64U) max_blks = 64U;

    uint32_t sel_t0[64];
    uint32_t sel_lba[64];
    uint32_t cnt = 0;

    for (uint32_t scanned = 0; scanned < e->t0_cap_slots && cnt < max_blks; scanned++) {
        uint32_t s = (e->t0_hand + scanned) % e->t0_cap_slots;
        if ((e->t0_flags[s] & T0F_DIRTY) && !(e->t0_flags[s] & T0F_DRAINING) && e->t0_pins[s] == 0) {
            uint32_t lba = e->t0_owner_lba[s];
            if (lba >= OWNER_RESERVED) continue;
            uint8_t freq = (e->t0_flags[s] >> 2) & 3U;
            if (freq > 1 && e->t0_dirty_count < e->t0_dirty_hwm) {
                e->t0_flags[s] = (e->t0_flags[s] & 3U) | ((freq - 1U) << 2);
                continue;
            }
            sel_t0[cnt] = s;
            sel_lba[cnt] = lba;
            cnt++;
        }
    }
    if (cnt == 0) return 0;

    uint32_t base_t1 = 0;
    if (t1_alloc_contiguous_heap(e, cnt, &base_t1) < 0) {
        fold_one_superpage(e, -1);
        if (t1_alloc_contiguous_heap(e, cnt, &base_t1) < 0) return 0;
    }

    e->drain_in_progress = true;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s = sel_t0[i];
        e->t0_flags[s] = (e->t0_flags[s] & ~T0F_SUPERSEDED) | T0F_DRAINING;
        if (e->t0_pins[s] < 255U) e->t0_pins[s]++;
    }

    pthread_mutex_unlock(&e->lock);

    int rc = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        rc = e->be->opt_read(e->be, t0_slot_byte_off(e, sel_t0[i]),
                             e->drain_256k_buf + (size_t)i * BTL_BLK_BYTES, BTL_BLK_BYTES);
        if (rc < 0) break;
    }
    if (rc == 0) {
        rc = e->be->hdd_write(e->be, t1_slot_byte_off(e, base_t1),
                              e->drain_256k_buf, (size_t)cnt * BTL_BLK_BYTES, false);
    }
    if (rc == 0) {
        /* Stabilize drained PMR batch outside lock so foreground Optane FLUSHes stay 100% HDD-free! */
        rc = e->be->hdd_flush(e->be);
    }

    pthread_mutex_lock(&e->lock);
    e->drain_in_progress = false;

    if (rc == 0) {
        e->stats.optane_bytes_read += (size_t)cnt * BTL_BLK_BYTES;
        e->stats.hdd_bytes_written += (size_t)cnt * BTL_BLK_BYTES;
        e->stats.t1_heap_writes++;
        e->stats.batch_pmr_drains++;
    }

    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s = sel_t0[i];
        uint32_t lba = sel_lba[i];
        uint32_t t1_s = base_t1 + i;
        if (e->t0_pins[s] > 0) e->t0_pins[s]--;
        bool sup = (e->t0_flags[s] & T0F_SUPERSEDED) != 0;
        e->t0_flags[s] &= ~(T0F_DRAINING | T0F_SUPERSEDED);

        uint32_t cur_loc = 0;
        if (rc == 0 && !sup && e->t0_owner_lba[s] == lba &&
            l2_lookup(e, lba, &cur_loc) && cur_loc == (L2_LOC_T0_BIT | s)) {
            e->t1_owner_lba[t1_s] = lba;
            l2_upsert(e, lba, t1_s, NULL);
            append_wal_item(e, 1U, lba, t1_s);
            if (e->t0_flags[s] & T0F_DIRTY) {
                e->t0_flags[s] &= ~T0F_DIRTY;
                if (e->t0_dirty_count > 0) e->t0_dirty_count--;
            }
            e->stats.t0_to_t1_drained_blks++;
        } else {
            /* Concurrently overwritten or discarded while draining: free unused T1 slot! */
            t1_free_slot(e, t1_s);
            if (sup && e->t0_pins[s] == 0) {
                t0_free_slot(e, s);
            }
        }
    }
    return rc;
}

static int alloc_t0_slot(btl_engine_t *e, uint32_t lba4k, bool is_dirty, bool is_meta, uint32_t *out_s) {
    if (is_dirty && e->t0_dirty_count >= e->t0_dirty_hwm) {
        drain_t0_dirty_batch(e, 64U);
    }

    for (int pass = 0; pass < 4; pass++) {
        for (uint32_t n = 0; n < e->t0_cap_slots; n++) {
            uint32_t s = (e->t0_hand + n) % e->t0_cap_slots;
            if (e->t0_pins[s] > 0) continue;
            if (e->t0_owner_lba[s] == UINT32_MAX) {
                e->t0_hand = (s + 1U) % e->t0_cap_slots;
                goto found_slot;
            }
            if (e->t0_flags[s] & T0F_DIRTY) {
                if (pass >= 3) {
                    if (drain_one_t0_slot_to_t1(e, s) < 0) continue;
                } else {
                    continue;
                }
            }
            if (!e->cfg.optane_write_through && e->cfg.enable_meta_pin &&
                (e->t0_flags[s] & T0F_META) && pass < 2) {
                continue;
            }
            uint8_t freq = (e->t0_flags[s] >> 2) & 3U;
            if (freq == 0 || pass >= 2 || !e->cfg.enable_larc_ghost) {
                t0_free_slot(e, s);
                e->t0_hand = (s + 1U) % e->t0_cap_slots;
                goto found_slot;
            }
            e->t0_flags[s] = (e->t0_flags[s] & 3U) | ((freq - 1U) << 2);
            continue;

found_slot:
            e->t0_owner_lba[s] = lba4k;
            uint8_t fl = 0;
            if (is_dirty) { fl |= T0F_DIRTY; e->t0_dirty_count++; }
            if (is_meta && e->t0_meta_count < e->t0_meta_cap) {
                fl |= T0F_META | (2U << 2);
                e->t0_meta_count++;
            }
            e->t0_flags[s] = fl;
            t0_hash_insert(e, lba4k, s);
            *out_s = s;
            return 0;
        }
    }
    return -ENOSPC;
}

static bool ghost_check_and_record(btl_engine_t *e, uint32_t lba4k) {
    if (!e->cfg.enable_larc_ghost) return true; /* Admit-all LRU mode */
    uint32_t ways = 16U;
    uint32_t base = (hash_u32(lba4k ^ 0x9e3779b9U) & e->ghost_mask) & ~(ways - 1U);
    for (uint32_t w = 0; w < ways; w++) {
        if (e->ghost_ring[base + w] == lba4k) return true;
    }
    uint32_t pos = base + (e->ghost_hand++ & (ways - 1U));
    e->ghost_ring[pos] = lba4k;
    return false;
}

/* =========================================================================
 * Preemptible 2 MiB Superpage Folding (T0/T1 -> T2 SMR)
 * ========================================================================= */
static int fold_one_superpage(btl_engine_t *e, int32_t forced_sp) {
    bool can_unlock = e->be->geom.thread_safe_reads && e->cfg.enable_batch_drain_v2;
    if (can_unlock) {
        while (e->smr_io_busy) {
            pthread_cond_wait(&e->sync_cv, &e->lock);
        }
    }

    int32_t best_sp = forced_sp;
    if (best_sp < 0) {
        uint32_t best_score = 0;
        for (uint32_t sp = 0; sp < e->nr_exported_sps; sp++) {
            uint32_t sc = e->l1[sp].exc_count;
            if (sc == 0) continue;
            if (e->l1[sp].flags & BTL_SP_FLAG_DEFRAG) sc += 256U; /* Priority hot fragmented SP */
            if (sc > best_score) {
                best_score = sc;
                best_sp = (int32_t)sp;
            }
        }
        if (best_sp < 0 || best_score == 0) return -ENOENT;
    }

    uint32_t sp = (uint32_t)best_sp;
    uint32_t old_phys = e->l1[sp].phys_sp;
    uint32_t base_lba = sp * BTL_SP_BLKS;

    if (!can_unlock) {
        if (old_phys != BTL_L1_UNMAPPED) {
            int rc = e->be->hdd_read(e->be, smr_sp_byte_off(e, old_phys), e->fold_2m_buf, BTL_SP_BYTES);
            if (rc < 0) return rc;
            e->stats.hdd_bytes_read += BTL_SP_BYTES;
        } else {
            memset(e->fold_2m_buf, 0, BTL_SP_BYTES);
        }

        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            uint32_t loc = 0;
            if (!l2_lookup(e, base_lba + i, &loc)) continue;
            uint8_t *dst = e->fold_2m_buf + (size_t)i * BTL_BLK_BYTES;
            if (loc == L2_LOC_ZERO) {
                memset(dst, 0, BTL_BLK_BYTES);
            } else if (loc & L2_LOC_T0_BIT) {
                uint32_t t0_s = loc & ~L2_LOC_T0_BIT;
                e->be->opt_read(e->be, t0_slot_byte_off(e, t0_s), dst, BTL_BLK_BYTES);
                e->stats.optane_bytes_read += BTL_BLK_BYTES;
            } else {
                e->be->hdd_read(e->be, t1_slot_byte_off(e, loc), dst, BTL_BLK_BYTES);
                e->stats.hdd_bytes_read += BTL_BLK_BYTES;
            }
        }

        uint32_t new_phys = 0;
        int rc = alloc_smr_superpage(e, true, sp, &new_phys);
        if (rc < 0) return rc;
        rc = e->be->hdd_write(e->be, smr_sp_byte_off(e, new_phys), e->fold_2m_buf, BTL_SP_BYTES, false);
        if (rc < 0) return rc;
        e->stats.hdd_bytes_written += BTL_SP_BYTES;
        e->hdd_media_unflushed = true;

        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            uint32_t old_loc = 0;
            if (l2_remove(e, base_lba + i, &old_loc)) {
                if (old_loc == L2_LOC_ZERO) {
                    /* Zero-storage tombstone: nothing to free */
                } else if (old_loc & L2_LOC_T0_BIT) {
                    uint32_t t0_s = old_loc & ~L2_LOC_T0_BIT;
                    if (e->t0_flags[t0_s] & T0F_DIRTY) {
                        e->t0_flags[t0_s] &= ~T0F_DIRTY;
                        if (e->t0_dirty_count > 0) e->t0_dirty_count--;
                    }
                } else {
                    t1_free_slot(e, old_loc);
                }
            }
        }
        retire_old_smr_sp(e, old_phys);
        e->l1[sp].phys_sp = new_phys;
        e->l1[sp].exc_count = 0;
        e->l1[sp].flags &= ~(BTL_SP_FLAG_ZERO | BTL_SP_FLAG_DEFRAG);
        append_wal_item(e, 3U, sp, new_phys);
        e->stats.folds_completed++;
        return 0;
    }

    /* v2 Lock-Dropped Preemptible 2 MiB Fold:
     * Releases e->lock during 2 MiB SMR read + overlay reads + 2 MiB SMR write! */
    uint32_t snap_locs[BTL_SP_BLKS];
    bool     has_snap[BTL_SP_BLKS];
    for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
        uint32_t loc = 0;
        if (l2_lookup(e, base_lba + i, &loc)) {
            has_snap[i] = true;
            snap_locs[i] = loc;
            if ((loc & L2_LOC_T0_BIT) && e->t0_pins[loc & ~L2_LOC_T0_BIT] < 255U) {
                e->t0_pins[loc & ~L2_LOC_T0_BIT]++;
            }
        } else {
            has_snap[i] = false;
            snap_locs[i] = 0;
        }
    }

    e->smr_io_busy = true;
    e->active_readers++;
    pthread_mutex_unlock(&e->lock);

    int rc = 0;
    size_t hdd_rd = 0, opt_rd = 0;
    if (old_phys != BTL_L1_UNMAPPED) {
        rc = e->be->hdd_read(e->be, smr_sp_byte_off(e, old_phys), e->fold_2m_buf, BTL_SP_BYTES);
        if (rc == 0) hdd_rd += BTL_SP_BYTES;
    } else {
        memset(e->fold_2m_buf, 0, BTL_SP_BYTES);
    }

    if (rc == 0) {
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            if (!has_snap[i]) continue;
            uint32_t loc = snap_locs[i];
            uint8_t *dst = e->fold_2m_buf + (size_t)i * BTL_BLK_BYTES;
            if (loc == L2_LOC_ZERO) {
                memset(dst, 0, BTL_BLK_BYTES);
            } else if (loc & L2_LOC_T0_BIT) {
                uint32_t t0_s = loc & ~L2_LOC_T0_BIT;
                e->be->opt_read(e->be, t0_slot_byte_off(e, t0_s), dst, BTL_BLK_BYTES);
                opt_rd += BTL_BLK_BYTES;
            } else {
                e->be->hdd_read(e->be, t1_slot_byte_off(e, loc), dst, BTL_BLK_BYTES);
                hdd_rd += BTL_BLK_BYTES;
            }
        }
    }

    pthread_mutex_lock(&e->lock);
    e->active_readers--;
    for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
        if (has_snap[i] && (snap_locs[i] & L2_LOC_T0_BIT)) {
            uint32_t t0_s = snap_locs[i] & ~L2_LOC_T0_BIT;
            if (e->t0_pins[t0_s] > 0) e->t0_pins[t0_s]--;
            if (e->t0_pins[t0_s] == 0 && e->t0_owner_lba[t0_s] == OWNER_RESERVED) {
                t0_free_slot(e, t0_s);
            }
        }
    }

    if (rc < 0 || e->l1[sp].phys_sp != old_phys) {
        e->smr_io_busy = false;
        pthread_cond_broadcast(&e->sync_cv);
        return (rc < 0) ? rc : 0;
    }
    e->stats.hdd_bytes_read += hdd_rd;
    e->stats.optane_bytes_read += opt_rd;

    uint32_t new_phys = 0;
    rc = alloc_smr_superpage(e, true, sp, &new_phys);
    if (rc < 0) {
        e->smr_io_busy = false;
        pthread_cond_broadcast(&e->sync_cv);
        return rc;
    }

    pthread_mutex_unlock(&e->lock);
    rc = e->be->hdd_write(e->be, smr_sp_byte_off(e, new_phys), e->fold_2m_buf, BTL_SP_BYTES, false);
    if (rc == 0 && e->t0_enabled) {
        /* Stabilize folded SMR superpage outside lock so foreground Optane FLUSH stays HDD-free! */
        rc = e->be->hdd_flush(e->be);
    }
    pthread_mutex_lock(&e->lock);
    e->smr_io_busy = false;
    pthread_cond_broadcast(&e->sync_cv);

    if (rc < 0) return rc;
    e->stats.hdd_bytes_written += BTL_SP_BYTES;
    if (!e->t0_enabled) e->hdd_media_unflushed = true;

    /* If old_phys was superseded by a direct 2M stream write while we wrote new_phys, retire new_phys */
    if (e->l1[sp].phys_sp != old_phys) {
        retire_old_smr_sp(e, new_phys);
        return 0;
    }

    uint16_t surviving_exc = 0;
    for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
        uint32_t cur_loc = 0;
        if (!l2_lookup(e, base_lba + i, &cur_loc)) continue;
        if (has_snap[i] && cur_loc == snap_locs[i]) {
            uint32_t old_loc = 0;
            if (l2_remove(e, base_lba + i, &old_loc)) {
                if (old_loc == L2_LOC_ZERO) {
                    /* nothing */
                } else if (old_loc & L2_LOC_T0_BIT) {
                    uint32_t t0_s = old_loc & ~L2_LOC_T0_BIT;
                    if (e->t0_flags[t0_s] & T0F_DIRTY) {
                        e->t0_flags[t0_s] &= ~T0F_DIRTY;
                        if (e->t0_dirty_count > 0) e->t0_dirty_count--;
                    }
                } else {
                    t1_free_slot(e, old_loc);
                }
            }
        } else {
            /* Concurrent 4K delta arrived while fold was in flight: keep it overlaid on new_phys! */
            surviving_exc++;
        }
    }

    retire_old_smr_sp(e, old_phys);
    e->l1[sp].phys_sp = new_phys;
    e->l1[sp].exc_count = surviving_exc;
    e->l1[sp].flags &= ~(BTL_SP_FLAG_ZERO | BTL_SP_FLAG_DEFRAG);
    append_wal_item(e, 3U, sp, new_phys);

    if (surviving_exc > 0) {
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            uint32_t cur_loc = 0;
            if (l2_lookup(e, base_lba + i, &cur_loc)) {
                if (cur_loc == L2_LOC_ZERO) {
                    append_wal_item(e, 5U, base_lba + i, 1U);
                } else if (cur_loc & L2_LOC_T0_BIT) {
                    append_wal_item(e, 2U, base_lba + i, cur_loc & ~L2_LOC_T0_BIT);
                } else {
                    append_wal_item(e, 1U, base_lba + i, cur_loc);
                }
            }
        }
    }
    e->stats.folds_completed++;
    return 0;
}

/* =========================================================================
 * Sequential Write Stream Buffer Management
 * ========================================================================= */
static bool stream_buf_lookup_4k(const btl_engine_t *e, uint32_t lba4k, void *out_buf) {
    uint32_t sp = lba4k / BTL_SP_BLKS;
    uint32_t off = lba4k % BTL_SP_BLKS;
    for (uint32_t s = 0; s < NR_SEQ_STREAMS; s++) {
        const seq_stream_t *st = &e->streams[s];
        if (st->active && st->sp_idx == sp &&
            (st->valid_bitmap[off >> 6] & (1ULL << (off & 63U)))) {
            memcpy(out_buf, st->buf + (size_t)off * BTL_BLK_BYTES, BTL_BLK_BYTES);
            return true;
        }
    }
    return false;
}

static void stream_buf_invalidate_4k(btl_engine_t *e, uint32_t lba4k) {
    uint32_t sp = lba4k / BTL_SP_BLKS;
    uint32_t off = lba4k % BTL_SP_BLKS;
    uint64_t bit = 1ULL << (off & 63U);
    for (uint32_t s = 0; s < NR_SEQ_STREAMS; s++) {
        seq_stream_t *st = &e->streams[s];
        if (st->active && st->sp_idx == sp && (st->valid_bitmap[off >> 6] & bit)) {
            st->valid_bitmap[off >> 6] &= ~bit;
            if (st->valid_cnt > 0) st->valid_cnt--;
        }
    }
}

static bool stream_is_complete_2m(const seq_stream_t *st) {
    return st->valid_cnt == BTL_SP_BLKS;
}

static int btl_read_locked(btl_engine_t *e, uint64_t byte_off, void *buf, size_t len, uint32_t flags);
static int write_extent_exceptions(btl_engine_t *e, uint32_t start_lba, const uint8_t *src,
                                   uint32_t nr_blks, uint32_t flags);

static int commit_complete_stream_superpage(btl_engine_t *e, seq_stream_t *st) {
    uint32_t sp = st->sp_idx;
    uint32_t base_lba = sp * BTL_SP_BLKS;
    bool can_unlock = e->be->geom.thread_safe_reads && e->cfg.enable_sp_coalesce_v2;

    if (can_unlock) {
        st->in_flight = true;
        while (e->smr_io_busy) {
            pthread_cond_wait(&e->sync_cv, &e->lock);
        }
        e->smr_io_busy = true;
    }

    /* Clear superseded L2/T0 entries before SMR write while st->buf serves reads in RAM */
    for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
        uint32_t old_loc = 0;
        if (l2_remove(e, base_lba + i, &old_loc)) {
            if (old_loc == L2_LOC_ZERO) {
                /* nothing */
            } else if (old_loc & L2_LOC_T0_BIT) {
                t0_free_slot(e, old_loc & ~L2_LOC_T0_BIT);
            } else {
                t1_free_slot(e, old_loc);
            }
        } else if (e->t0_enabled) {
            uint32_t cs = 0;
            if (t0_hash_find(e, base_lba + i, &cs)) t0_free_slot(e, cs);
        }
    }
    e->l1[sp].exc_count = 0;

    uint32_t new_phys = 0;
    int rc = alloc_smr_superpage(e, false, sp, &new_phys); /* Direct stream -> OD SMR! */
    if (rc < 0) {
        if (can_unlock) {
            st->in_flight = false;
            e->smr_io_busy = false;
            pthread_cond_broadcast(&e->sync_cv);
        }
        return rc;
    }

    if (can_unlock) {
        pthread_mutex_unlock(&e->lock);
        rc = e->be->hdd_write(e->be, smr_sp_byte_off(e, new_phys), st->buf, BTL_SP_BYTES, false);
        pthread_mutex_lock(&e->lock);
        e->smr_io_busy = false;
        pthread_cond_broadcast(&e->sync_cv);
    } else {
        rc = e->be->hdd_write(e->be, smr_sp_byte_off(e, new_phys), st->buf, BTL_SP_BYTES, false);
    }
    if (rc < 0) {
        st->in_flight = false;
        return rc;
    }

    e->stats.hdd_bytes_written += BTL_SP_BYTES;
    e->stats.seq_bypass_superpages++;
    e->hdd_media_unflushed = true;

    retire_old_smr_sp(e, e->l1[sp].phys_sp);
    e->l1[sp].phys_sp = new_phys;
    e->l1[sp].flags &= ~(BTL_SP_FLAG_ZERO | BTL_SP_FLAG_DEFRAG);
    append_wal_item(e, 3U, sp, new_phys);

    /* Re-log any 4K deltas that arrived concurrently during the unlocked 2 MiB write */
    if (e->l1[sp].exc_count > 0) {
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            uint32_t cur_loc = 0;
            if (l2_lookup(e, base_lba + i, &cur_loc)) {
                if (cur_loc == L2_LOC_ZERO) append_wal_item(e, 5U, base_lba + i, 1U);
                else if (cur_loc & L2_LOC_T0_BIT) append_wal_item(e, 2U, base_lba + i, cur_loc & ~L2_LOC_T0_BIT);
                else append_wal_item(e, 1U, base_lba + i, cur_loc);
            }
        }
    }

    st->active = false;
    st->in_flight = false;
    st->valid_cnt = 0;
    memset(st->valid_bitmap, 0, sizeof(st->valid_bitmap));
    return 0;
}

static int flush_one_stream_buf(btl_engine_t *e, seq_stream_t *st) {
    if (!st->active || st->in_flight) return 0;
    if (stream_is_complete_2m(st)) {
        return commit_complete_stream_superpage(e, st);
    }

    uint32_t sp = st->sp_idx;
    bool merge_direct_2m = false;
    if (e->cfg.enable_sp_coalesce_v2) {
        if (e->t0_enabled && !e->cfg.optane_write_through) {
            merge_direct_2m = (st->valid_cnt >= 384U);
        } else {
            merge_direct_2m = (st->valid_cnt >= 128U) ||
                              (e->l1[sp].phys_sp == BTL_L1_UNMAPPED && e->l1[sp].exc_count == 0 && st->valid_cnt >= 64U);
        }
    }

    if (merge_direct_2m) {
        if (e->l1[sp].phys_sp == BTL_L1_UNMAPPED && e->l1[sp].exc_count == 0) {
            for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
                if (!(st->valid_bitmap[i >> 6] & (1ULL << (i & 63U)))) {
                    memset(st->buf + (size_t)i * BTL_BLK_BYTES, 0, BTL_BLK_BYTES);
                }
            }
        } else {
            uint8_t *tmp2m = alloc_aligned4k(BTL_SP_BYTES);
            if (tmp2m) {
                st->active = false; /* Read underlying base/L2 for missing blocks */
                int rrc = btl_read_locked(e, (uint64_t)sp * BTL_SP_BYTES, tmp2m, BTL_SP_BYTES, 0);
                st->active = true;
                if (rrc == 0) {
                    for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
                        if (!(st->valid_bitmap[i >> 6] & (1ULL << (i & 63U)))) {
                            memcpy(st->buf + (size_t)i * BTL_BLK_BYTES,
                                   tmp2m + (size_t)i * BTL_BLK_BYTES, BTL_BLK_BYTES);
                        }
                    }
                }
                free(tmp2m);
            }
        }
        for (int w = 0; w < 8; w++) st->valid_bitmap[w] = UINT64_MAX;
        st->valid_cnt = BTL_SP_BLKS;
        return commit_complete_stream_superpage(e, st);
    }

    /* Spill contiguous buffered runs into T0 / T1 */
    uint32_t base_lba = sp * BTL_SP_BLKS;
    st->active = false;
    uint32_t i = 0;
    while (i < BTL_SP_BLKS) {
        if (!(st->valid_bitmap[i >> 6] & (1ULL << (i & 63U)))) {
            i++;
            continue;
        }
        uint32_t run = 1U;
        while (i + run < BTL_SP_BLKS &&
               (st->valid_bitmap[(i + run) >> 6] & (1ULL << ((i + run) & 63U)))) {
            run++;
        }
        int rc = write_extent_exceptions(e, base_lba + i,
                                         st->buf + (size_t)i * BTL_BLK_BYTES, run, 0);
        if (rc < 0) return rc;
        i += run;
    }
    st->valid_cnt = 0;
    memset(st->valid_bitmap, 0, sizeof(st->valid_bitmap));
    return 0;
}

static int spill_partial_streams(btl_engine_t *e) {
    uint32_t n_st = e->cfg.enable_sp_coalesce_v2 ? NR_SEQ_STREAMS : NR_SEQ_STREAMS_V1;
    for (uint32_t s = 0; s < n_st; s++) {
        int rc = flush_one_stream_buf(e, &e->streams[s]);
        if (rc < 0) return rc;
    }
    return 0;
}

/* =========================================================================
 * Core 4 KiB & Contiguous Extent Exception Write (v2 Group-FUA & Batch I/O)
 * ========================================================================= */
static int submit_pmr_group_fua_4k(btl_engine_t *e, uint32_t lba4k, const void *buf) {
    pmr_gfua_item_t my_item = {
        .lba4k = lba4k,
        .src4k = (const uint8_t *)buf,
        .done = false,
        .rc = 0,
    };
    while (e->pmr_gfua_cnt >= 64U) {
        pthread_cond_wait(&e->sync_cv, &e->lock);
    }
    e->pmr_gfua_waiters[e->pmr_gfua_cnt++] = &my_item;

    while (!my_item.done) {
        if (e->pmr_gfua_busy) {
            pthread_cond_wait(&e->sync_cv, &e->lock);
            continue;
        }
        /* Become Group-FUA Leader: pop up to PMR_GFUA_MAX (8) queued 4K FUA requests */
        uint32_t k = (e->pmr_gfua_cnt > PMR_GFUA_MAX) ? PMR_GFUA_MAX : e->pmr_gfua_cnt;
        pmr_gfua_item_t *batch[PMR_GFUA_MAX];
        for (uint32_t i = 0; i < k; i++) batch[i] = e->pmr_gfua_waiters[i];
        e->pmr_gfua_cnt -= k;
        if (e->pmr_gfua_cnt > 0) {
            memmove(e->pmr_gfua_waiters, e->pmr_gfua_waiters + k,
                    e->pmr_gfua_cnt * sizeof(pmr_gfua_item_t *));
        }
        if (k > 1U) e->stats.group_commit_saves += (k - 1U);

        uint32_t base_jslot = next_pmr_jrnl_slot(e);
        if (base_jslot + k > BTL_PMR_JRNL_SLOTS) base_jslot = 0;

        for (uint32_t i = 0; i < k; i++) {
            uint32_t jslot = base_jslot + i;
            if (e->t1_owner_lba[jslot] < OWNER_RESERVED) {
                uint32_t live_lba = e->t1_owner_lba[jslot];
                uint32_t cur_loc = 0;
                if (l2_lookup(e, live_lba, &cur_loc) && cur_loc == jslot) {
                    uint32_t new_s = 0;
                    if (t1_alloc_heap_slot(e, live_lba, &new_s) == 0) {
                        uint8_t tmp[4096] __attribute__((aligned(4096)));
                        if (e->be->hdd_read(e->be, t1_slot_byte_off(e, jslot), tmp, 4096) == 0 &&
                            e->be->hdd_write(e->be, t1_slot_byte_off(e, new_s), tmp, 4096, false) == 0) {
                            e->stats.hdd_bytes_read += 4096;
                            e->stats.hdd_bytes_written += 4096;
                            l2_upsert(e, live_lba, new_s, NULL);
                            e->hdd_media_unflushed = true;
                        }
                    }
                }
            }
            e->t1_owner_lba[jslot] = OWNER_RESERVED;

            uint8_t *rec = e->pmr_group_buf + (size_t)i * 8192ULL;
            btl_wal_page_t *hdr = (btl_wal_page_t *)rec;
            memset(hdr, 0, sizeof(*hdr));
            hdr->magic = BTL_WAL_MAGIC;
            hdr->kind = WAL_REC_FUA_4K;
            hdr->seq = ++e->wal_seq;
            hdr->ckpt_gen_floor = e->ckpt_gen;
            hdr->fua_lba4k = batch[i]->lba4k;
            hdr->fua_slot_id = jslot;
            hdr->payload_crc32 = btl_crc32(0, batch[i]->src4k, BTL_BLK_BYTES);
            hdr->rec_crc32 = 0;
            hdr->rec_crc32 = btl_crc32(0, hdr, sizeof(*hdr));
            memcpy(rec + BTL_BLK_BYTES, batch[i]->src4k, BTL_BLK_BYTES);
        }

        e->pmr_gfua_busy = true;
        pthread_mutex_unlock(&e->lock);

        uint64_t joff = BTL_PMR_JRNL_OFF + (uint64_t)base_jslot * 8192ULL;
        int wrc = e->be->hdd_write(e->be, joff, e->pmr_group_buf, (size_t)k * 8192ULL, true);

        pthread_mutex_lock(&e->lock);
        e->pmr_gfua_busy = false;
        if (wrc == 0) {
            e->stats.hdd_bytes_written += (size_t)k * 8192ULL;
            e->stats.t1_fua_journal_writes++;
        }

        for (uint32_t i = 0; i < k; i++) {
            uint32_t jslot = base_jslot + i;
            uint32_t lb = batch[i]->lba4k;
            uint32_t sp = lb / BTL_SP_BLKS;
            if (wrc == 0) {
                stream_buf_invalidate_4k(e, lb);
                uint32_t prev_loc = 0;
                bool had_l2 = l2_lookup(e, lb, &prev_loc);
                e->t1_owner_lba[jslot] = lb;
                bool was_new = false;
                l2_upsert(e, lb, jslot, &was_new);
                if (was_new) e->l1[sp].exc_count++;
                else if (had_l2 && prev_loc != jslot) {
                    if (prev_loc & L2_LOC_T0_BIT) t0_free_slot(e, prev_loc & ~L2_LOC_T0_BIT);
                    else t1_free_slot(e, prev_loc);
                }
            } else {
                e->t1_owner_lba[jslot] = UINT32_MAX;
            }
            batch[i]->rc = wrc;
            batch[i]->done = true;
        }
        pthread_cond_broadcast(&e->sync_cv);
    }
    return my_item.rc;
}

static int alloc_t0_contiguous_slots(btl_engine_t *e, uint32_t count, bool is_dirty, bool is_meta, uint32_t *out_base) {
    if (count == 0 || count > e->t0_cap_slots) return -ENOSPC;
    if (is_dirty && e->t0_dirty_count + count >= e->t0_dirty_hwm) {
        drain_t0_dirty_batch(e, 64U);
    }
    for (int pass = 0; pass < 3; pass++) {
        uint32_t run = 0, run_start = 0;
        for (uint32_t n = 0; n < e->t0_cap_slots + count; n++) {
            uint32_t s = (e->t0_hand + n) % e->t0_cap_slots;
            if (s == 0 && run > 0) run = 0;
            bool usable = false;
            if (e->t0_pins[s] == 0) {
                if (e->t0_owner_lba[s] == UINT32_MAX) {
                    usable = true;
                } else if (!(e->t0_flags[s] & T0F_DIRTY)) {
                    if (pass >= 2 || (!(e->t0_flags[s] & T0F_META) && ((e->t0_flags[s] >> 2) & 3U) <= pass)) {
                        usable = true;
                    }
                }
            }
            if (usable) {
                if (run == 0) run_start = s;
                run++;
                if (run == count) {
                    for (uint32_t k = 0; k < count; k++) {
                        uint32_t cs = run_start + k;
                        t0_free_slot(e, cs);
                        e->t0_owner_lba[cs] = OWNER_RESERVED;
                        uint8_t fl = 0;
                        if (is_dirty) { fl |= T0F_DIRTY; e->t0_dirty_count++; }
                        if (is_meta && e->t0_meta_count < e->t0_meta_cap) {
                            fl |= T0F_META | (2U << 2);
                            e->t0_meta_count++;
                        }
                        e->t0_flags[cs] = fl;
                        e->t0_pins[cs] = 1U;
                    }
                    e->t0_hand = (run_start + count) % e->t0_cap_slots;
                    *out_base = run_start;
                    return 0;
                }
            } else {
                run = 0;
            }
        }
    }
    return -ENOSPC;
}

static int write_single_exception_4k(btl_engine_t *e, uint32_t lba4k, const void *buf, uint32_t flags) {
    bool is_fua = (flags & BTL_REQ_FUA) != 0;
    bool is_meta = (flags & BTL_REQ_META) != 0;
    bool can_unlock = e->be->geom.thread_safe_reads && e->cfg.enable_batch_drain_v2;
    uint32_t sp = lba4k / BTL_SP_BLKS;

    stream_buf_invalidate_4k(e, lba4k);
    if (e->l1[sp].heat < 250) e->l1[sp].heat += 4;

    /* Background pressure check */
    if (e->l2_live >= e->l2_max_live || e->t1_used >= (e->t1_heap_slots * 88U) / 100U) {
        fold_one_superpage(e, -1);
    }

    /* Mode A: Optane Write-Back Mode */
    if (e->t0_enabled && !e->cfg.optane_write_through) {
        uint32_t prev_loc = 0;
        bool had_l2 = l2_lookup(e, lba4k, &prev_loc);

        /* Hot-dirty in-place coalescing for non-FUA updates already dirty in T0 (and not draining)! */
        if (!is_fua && had_l2 && (prev_loc & L2_LOC_T0_BIT)) {
            uint32_t s = prev_loc & ~L2_LOC_T0_BIT;
            if (!(e->t0_flags[s] & T0F_DRAINING) && e->t0_pins[s] == 0) {
                if (can_unlock) {
                    e->t0_pins[s] = 1U;
                    pthread_mutex_unlock(&e->lock);
                }
                int rc = e->be->opt_write(e->be, t0_slot_byte_off(e, s), buf, BTL_BLK_BYTES, false);
                if (can_unlock) {
                    pthread_mutex_lock(&e->lock);
                    if (e->t0_pins[s] > 0) e->t0_pins[s]--;
                }
                if (rc < 0) return rc;
                e->stats.optane_bytes_written += BTL_BLK_BYTES;
                e->stats.t0_dirty_coalesced_blks++;
                if (e->t0_owner_lba[s] == lba4k) {
                    uint8_t freq = (e->t0_flags[s] >> 2) & 3U;
                    if (freq < 3U) freq++;
                    if (!(e->t0_flags[s] & T0F_DIRTY)) {
                        e->t0_flags[s] |= T0F_DIRTY;
                        e->t0_dirty_count++;
                    }
                    e->t0_flags[s] = (e->t0_flags[s] & 3U) | (freq << 2);
                }
                e->opt_media_unflushed = true;
                return 0;
            }
        }

        uint32_t new_t0 = 0;
        int rc = alloc_t0_slot(e, can_unlock ? OWNER_RESERVED : lba4k, true, is_meta, &new_t0);
        if (rc < 0) return rc;

        if (can_unlock) {
            e->t0_pins[new_t0] = 1U;
            pthread_mutex_unlock(&e->lock);
        }
        rc = e->be->opt_write(e->be, t0_slot_byte_off(e, new_t0), buf, BTL_BLK_BYTES, is_fua);
        if (can_unlock) {
            pthread_mutex_lock(&e->lock);
            if (e->t0_pins[new_t0] > 0) e->t0_pins[new_t0]--;
        }
        if (rc < 0) { t0_free_slot(e, new_t0); return rc; }
        e->stats.optane_bytes_written += BTL_BLK_BYTES;

        stream_buf_invalidate_4k(e, lba4k);
        had_l2 = l2_lookup(e, lba4k, &prev_loc);
        uint32_t existing_clean_s = UINT32_MAX;
        if (!had_l2 && t0_hash_find(e, lba4k, &existing_clean_s) && existing_clean_s != new_t0) {
            t0_free_slot(e, existing_clean_s);
        }

        e->t0_owner_lba[new_t0] = lba4k;
        t0_hash_insert(e, lba4k, new_t0);

        bool was_new = false;
        l2_upsert(e, lba4k, L2_LOC_T0_BIT | new_t0, &was_new);
        if (was_new) e->l1[sp].exc_count++;
        else if (had_l2) {
            if (prev_loc & L2_LOC_T0_BIT) {
                if ((prev_loc & ~L2_LOC_T0_BIT) != new_t0) t0_free_slot(e, prev_loc & ~L2_LOC_T0_BIT);
            } else {
                t1_free_slot(e, prev_loc);
            }
        }

        append_wal_item(e, 2U, lba4k, new_t0);
        if (is_fua) {
            rc = flush_pending_wal(e, false);
            if (rc < 0) return rc;
        } else {
            e->opt_media_unflushed = true;
        }

        if (!e->cfg.enable_sp_coalesce_v2 &&
            e->l1[sp].exc_count >= e->cfg.fold_exc_thresh && e->t0_dirty_count >= e->t0_dirty_target) {
            fold_one_superpage(e, (int32_t)sp);
        }
        return 0;
    }

    /* Mode B: No-Optane Standalone Mode (or Optane Write-Through Ablation) */
    if (is_fua) {
        if (!e->t0_enabled && e->cfg.enable_group_commit && e->be->geom.thread_safe_reads) {
            return submit_pmr_group_fua_4k(e, lba4k, buf);
        }
        uint32_t prev_loc = 0;
        bool had_l2 = l2_lookup(e, lba4k, &prev_loc);
        uint32_t jslot = next_pmr_jrnl_slot(e);
        btl_wal_page_t *hdr = (btl_wal_page_t *)e->io_4k_scratch;
        memset(hdr, 0, sizeof(*hdr));
        hdr->magic = BTL_WAL_MAGIC;
        hdr->kind = WAL_REC_FUA_4K;
        hdr->seq = ++e->wal_seq;
        hdr->ckpt_gen_floor = e->ckpt_gen;
        hdr->fua_lba4k = lba4k;
        hdr->fua_slot_id = jslot;
        hdr->payload_crc32 = btl_crc32(0, buf, BTL_BLK_BYTES);
        hdr->rec_crc32 = 0;
        hdr->rec_crc32 = btl_crc32(0, hdr, sizeof(*hdr));
        memcpy(e->io_4k_scratch + BTL_BLK_BYTES, buf, BTL_BLK_BYTES);

        int rc = write_pmr_journal_slot(e, jslot, e->io_4k_scratch, 8192U, true);
        if (rc < 0) return rc;
        e->stats.t1_fua_journal_writes++;
        e->t1_owner_lba[jslot] = lba4k;

        bool was_new = false;
        l2_upsert(e, lba4k, jslot, &was_new);
        if (was_new) e->l1[sp].exc_count++;
        else if (had_l2 && !(prev_loc & L2_LOC_T0_BIT) && prev_loc != jslot) {
            t1_free_slot(e, prev_loc);
        }

        if (e->t0_enabled && e->cfg.optane_write_through) {
            uint32_t cs = 0;
            if (!t0_hash_find(e, lba4k, &cs)) alloc_t0_slot(e, lba4k, false, is_meta, &cs);
            if (cs < e->t0_cap_slots) {
                e->be->opt_write(e->be, t0_slot_byte_off(e, cs), buf, BTL_BLK_BYTES, true);
                e->stats.optane_bytes_written += BTL_BLK_BYTES;
            }
        }
        return 0;
    }

    /* Non-FUA write into T1 PMR Heap */
    uint32_t prev_loc = 0;
    bool had_l2 = l2_lookup(e, lba4k, &prev_loc);
    uint32_t t1_s = 0;
    if (!e->cfg.enable_batch_drain_v2 && had_l2 && !(prev_loc & L2_LOC_T0_BIT) &&
        prev_loc >= BTL_PMR_JRNL_SLOTS && prev_loc != L2_LOC_ZERO) {
        t1_s = prev_loc; /* v1 random in-place overwrite */
    } else {
        uint32_t init_owner = can_unlock ? OWNER_RESERVED : lba4k;
        if (t1_alloc_heap_slot(e, init_owner, &t1_s) < 0) {
            int rc = fold_one_superpage(e, -1);
            if (rc < 0) return rc;
            if (t1_alloc_heap_slot(e, init_owner, &t1_s) < 0) return -ENOSPC;
        }
    }

    if (can_unlock) pthread_mutex_unlock(&e->lock);
    int rc = e->be->hdd_write(e->be, t1_slot_byte_off(e, t1_s), buf, BTL_BLK_BYTES, false);
    if (can_unlock) pthread_mutex_lock(&e->lock);
    if (rc < 0) { if (can_unlock) t1_free_slot(e, t1_s); return rc; }

    e->stats.hdd_bytes_written += BTL_BLK_BYTES;
    e->stats.t1_heap_writes++;
    e->hdd_media_unflushed = true;

    stream_buf_invalidate_4k(e, lba4k);
    had_l2 = l2_lookup(e, lba4k, &prev_loc);
    e->t1_owner_lba[t1_s] = lba4k;

    bool was_new = false;
    l2_upsert(e, lba4k, t1_s, &was_new);
    if (was_new) e->l1[sp].exc_count++;
    else if (had_l2 && prev_loc != t1_s) {
        if (prev_loc & L2_LOC_T0_BIT) t0_free_slot(e, prev_loc & ~L2_LOC_T0_BIT);
        else t1_free_slot(e, prev_loc);
    }
    append_wal_item(e, 1U, lba4k, t1_s);

    if (e->t0_enabled && e->cfg.optane_write_through) {
        uint32_t cs = 0;
        if (!t0_hash_find(e, lba4k, &cs)) alloc_t0_slot(e, lba4k, false, is_meta, &cs);
        if (cs < e->t0_cap_slots) {
            e->be->opt_write(e->be, t0_slot_byte_off(e, cs), buf, BTL_BLK_BYTES, false);
            e->stats.optane_bytes_written += BTL_BLK_BYTES;
            e->opt_media_unflushed = true;
        }
    }

    if (!e->cfg.enable_sp_coalesce_v2 && e->l1[sp].exc_count >= e->cfg.fold_exc_thresh) {
        fold_one_superpage(e, (int32_t)sp);
    }
    return 0;
}

static int write_extent_exceptions(btl_engine_t *e, uint32_t start_lba, const uint8_t *src,
                                   uint32_t nr_blks, uint32_t flags) {
    bool is_fua = (flags & BTL_REQ_FUA) != 0;
    bool is_meta = (flags & BTL_REQ_META) != 0;
    bool can_unlock = e->be->geom.thread_safe_reads && e->cfg.enable_batch_drain_v2;

    /* v2 Contiguous Multi-Block Extent Staging (8-128 KiB -> 1 NVMe/PMR write syscall!) */
    if (e->cfg.enable_batch_drain_v2 && nr_blks >= 2U && nr_blks <= 64U && !e->cfg.optane_write_through) {
        if (e->t0_enabled) {
            uint32_t base_t0 = 0;
            if (alloc_t0_contiguous_slots(e, nr_blks, true, is_meta, &base_t0) == 0) {
                if (can_unlock) pthread_mutex_unlock(&e->lock);
                int rc = e->be->opt_write(e->be, t0_slot_byte_off(e, base_t0),
                                          src, (size_t)nr_blks * BTL_BLK_BYTES, is_fua);
                if (can_unlock) pthread_mutex_lock(&e->lock);
                if (rc < 0) {
                    for (uint32_t i = 0; i < nr_blks; i++) {
                        e->t0_pins[base_t0 + i] = 0;
                        t0_free_slot(e, base_t0 + i);
                    }
                    return rc;
                }
                e->stats.optane_bytes_written += (size_t)nr_blks * BTL_BLK_BYTES;
                for (uint32_t i = 0; i < nr_blks; i++) {
                    uint32_t lb = start_lba + i;
                    uint32_t sp = lb / BTL_SP_BLKS;
                    uint32_t s = base_t0 + i;
                    e->t0_pins[s] = 0;
                    stream_buf_invalidate_4k(e, lb);
                    if (e->l1[sp].heat < 250) e->l1[sp].heat += 2;
                    uint32_t prev_loc = 0;
                    bool had_l2 = l2_lookup(e, lb, &prev_loc);
                    uint32_t cs = UINT32_MAX;
                    if (!had_l2 && t0_hash_find(e, lb, &cs) && cs != s) t0_free_slot(e, cs);
                    e->t0_owner_lba[s] = lb;
                    t0_hash_insert(e, lb, s);
                    bool wn = false;
                    l2_upsert(e, lb, L2_LOC_T0_BIT | s, &wn);
                    if (wn) e->l1[sp].exc_count++;
                    else if (had_l2) {
                        if (prev_loc & L2_LOC_T0_BIT) {
                            if ((prev_loc & ~L2_LOC_T0_BIT) != s) t0_free_slot(e, prev_loc & ~L2_LOC_T0_BIT);
                        } else {
                            t1_free_slot(e, prev_loc);
                        }
                    }
                    append_wal_item(e, 2U, lb, s);
                }
                if (is_fua) return flush_pending_wal(e, false);
                e->opt_media_unflushed = true;
                return 0;
            }
        } else if (!is_fua) {
            if (e->l2_live + nr_blks >= e->l2_max_live || e->t1_used + nr_blks >= (e->t1_heap_slots * 88U) / 100U) {
                fold_one_superpage(e, -1);
            }
            uint32_t base_t1 = 0;
            if (t1_alloc_contiguous_heap(e, nr_blks, &base_t1) == 0) {
                if (can_unlock) pthread_mutex_unlock(&e->lock);
                int rc = e->be->hdd_write(e->be, t1_slot_byte_off(e, base_t1),
                                          src, (size_t)nr_blks * BTL_BLK_BYTES, false);
                if (can_unlock) pthread_mutex_lock(&e->lock);
                if (rc < 0) {
                    for (uint32_t i = 0; i < nr_blks; i++) t1_free_slot(e, base_t1 + i);
                    return rc;
                }
                e->stats.hdd_bytes_written += (size_t)nr_blks * BTL_BLK_BYTES;
                e->stats.t1_heap_writes++;
                e->hdd_media_unflushed = true;
                for (uint32_t i = 0; i < nr_blks; i++) {
                    uint32_t lb = start_lba + i;
                    uint32_t sp = lb / BTL_SP_BLKS;
                    uint32_t t1_s = base_t1 + i;
                    stream_buf_invalidate_4k(e, lb);
                    uint32_t prev_loc = 0;
                    bool had_l2 = l2_lookup(e, lb, &prev_loc);
                    e->t1_owner_lba[t1_s] = lb;
                    bool wn = false;
                    l2_upsert(e, lb, t1_s, &wn);
                    if (wn) e->l1[sp].exc_count++;
                    else if (had_l2 && prev_loc != t1_s) {
                        if (prev_loc & L2_LOC_T0_BIT) t0_free_slot(e, prev_loc & ~L2_LOC_T0_BIT);
                        else t1_free_slot(e, prev_loc);
                    }
                    append_wal_item(e, 1U, lb, t1_s);
                }
                return 0;
            }
        }
    }

    for (uint32_t b = 0; b < nr_blks; b++) {
        uint32_t blk_fl = (is_fua && (b + 1U == nr_blks)) ? flags : (flags & ~BTL_REQ_FUA);
        if (is_fua && nr_blks > 1U && (b + 1U == nr_blks)) {
            int rc = write_single_exception_4k(e, start_lba + b, src + (size_t)b * BTL_BLK_BYTES, blk_fl);
            if (rc < 0) return rc;
            return flush_pending_wal(e, !e->t0_enabled);
        }
        int rc = write_single_exception_4k(e, start_lba + b, src + (size_t)b * BTL_BLK_BYTES, blk_fl);
        if (rc < 0) return rc;
    }
    return 0;
}

static int btl_write_locked(btl_engine_t *e, uint64_t byte_off, const void *buf, size_t len, uint32_t flags) {
    if (len == 0) return 0;
    if (byte_off + len > btl_exported_bytes(e)) return -ENOSPC;

    e->stats.host_write_ops++;
    if (flags & BTL_REQ_FUA) e->stats.host_fua_ops++;
    e->stats.host_write_bytes += len;
    e->op_seq++;

    /* Handle unaligned sub-4K writes via RMW if ever issued */
    if ((byte_off & 4095ULL) != 0 || (len & 4095ULL) != 0) {
        uint64_t cur = byte_off;
        const uint8_t *src = (const uint8_t *)buf;
        size_t rem = len;
        uint8_t rmw[4096] __attribute__((aligned(4096)));
        while (rem > 0) {
            uint64_t blk_off = cur & ~4095ULL;
            size_t in_blk = (size_t)(cur & 4095ULL);
            size_t take = 4096ULL - in_blk;
            if (take > rem) take = rem;
            if (in_blk != 0 || take < 4096ULL) {
                int rc = btl_read_locked(e, blk_off, rmw, 4096ULL, 0);
                if (rc < 0) return rc;
            }
            memcpy(rmw + in_blk, src, take);
            int rc = write_single_exception_4k(e, (uint32_t)(blk_off >> 12), rmw, flags);
            if (rc < 0) return rc;
            cur += take;
            src += take;
            rem -= take;
        }
        return 0;
    }

    uint32_t start_lba = (uint32_t)(byte_off >> 12);
    uint32_t nr_blks = (uint32_t)(len >> 12);
    const uint8_t *src = (const uint8_t *)buf;

    /* Fast Path: 16-Way Out-of-Order & Sequential Superpage Coalescer -> 2 MiB OD SMR */
    bool is_fua = (flags & BTL_REQ_FUA) != 0;
    bool is_meta = (flags & BTL_REQ_META) != 0;
    if (e->cfg.enable_seq_bypass && !is_fua) {
        uint32_t n_st = e->cfg.enable_sp_coalesce_v2 ? NR_SEQ_STREAMS : NR_SEQ_STREAMS_V1;
        uint32_t min_trigger = (e->cfg.enable_sp_coalesce_v2 && !is_meta) ? 16U : 32U; /* >=64K in v2 */
        bool matches_stream = (nr_blks >= min_trigger);
        if (!matches_stream) {
            uint32_t start_sp = start_lba / BTL_SP_BLKS;
            for (uint32_t s = 0; s < n_st; s++) {
                if (!e->streams[s].active || e->streams[s].in_flight) continue;
                if (e->cfg.enable_sp_coalesce_v2) {
                    if (e->streams[s].sp_idx == start_sp) { matches_stream = true; break; }
                } else {
                    if (e->streams[s].sp_idx * BTL_SP_BLKS + e->streams[s].next_off_in_sp == start_lba) {
                        matches_stream = true;
                        break;
                    }
                }
            }
        }
        if (matches_stream) {
            uint32_t b = 0;
            while (b < nr_blks) {
                uint32_t cur_lba = start_lba + b;
                uint32_t sp = cur_lba / BTL_SP_BLKS;
                uint32_t off = cur_lba % BTL_SP_BLKS;
                uint32_t take = BTL_SP_BLKS - off;
                if (take > nr_blks - b) take = nr_blks - b;

                /* Whole aligned 2 MiB superpage in one request: emit directly without copy! */
                if (off == 0 && take == BTL_SP_BLKS) {
                    for (uint32_t s = 0; s < n_st; s++) {
                        if (e->streams[s].active && !e->streams[s].in_flight && e->streams[s].sp_idx == sp) {
                            e->streams[s].active = false;
                            e->streams[s].valid_cnt = 0;
                            memset(e->streams[s].valid_bitmap, 0, sizeof(e->streams[s].valid_bitmap));
                        }
                    }
                    bool can_ul = e->be->geom.thread_safe_reads && e->cfg.enable_sp_coalesce_v2;
                    if (can_ul) {
                        while (e->smr_io_busy) pthread_cond_wait(&e->sync_cv, &e->lock);
                        e->smr_io_busy = true;
                    }
                    uint32_t new_phys = 0;
                    int rc = alloc_smr_superpage(e, false, sp, &new_phys);
                    if (rc < 0) {
                        if (can_ul) { e->smr_io_busy = false; pthread_cond_broadcast(&e->sync_cv); }
                        return rc;
                    }
                    if (can_ul) {
                        pthread_mutex_unlock(&e->lock);
                        rc = e->be->hdd_write(e->be, smr_sp_byte_off(e, new_phys),
                                              src + (size_t)b * BTL_BLK_BYTES, BTL_SP_BYTES, false);
                        pthread_mutex_lock(&e->lock);
                        e->smr_io_busy = false;
                        pthread_cond_broadcast(&e->sync_cv);
                    } else {
                        rc = e->be->hdd_write(e->be, smr_sp_byte_off(e, new_phys),
                                              src + (size_t)b * BTL_BLK_BYTES, BTL_SP_BYTES, false);
                    }
                    if (rc < 0) return rc;
                    e->stats.hdd_bytes_written += BTL_SP_BYTES;
                    e->stats.seq_bypass_superpages++;
                    e->hdd_media_unflushed = true;
                    for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
                        uint32_t old_loc = 0;
                        if (l2_remove(e, sp * BTL_SP_BLKS + i, &old_loc)) {
                            if (old_loc == L2_LOC_ZERO) {}
                            else if (old_loc & L2_LOC_T0_BIT) t0_free_slot(e, old_loc & ~L2_LOC_T0_BIT);
                            else t1_free_slot(e, old_loc);
                        } else if (e->t0_enabled) {
                            uint32_t cs = 0;
                            if (t0_hash_find(e, sp * BTL_SP_BLKS + i, &cs)) t0_free_slot(e, cs);
                        }
                    }
                    retire_old_smr_sp(e, e->l1[sp].phys_sp);
                    e->l1[sp].phys_sp = new_phys;
                    e->l1[sp].exc_count = 0;
                    e->l1[sp].flags &= ~(BTL_SP_FLAG_ZERO | BTL_SP_FLAG_DEFRAG);
                    append_wal_item(e, 3U, sp, new_phys);
                    b += take;
                    continue;
                }

                /* Find or allocate stream buffer for `sp` */
                int32_t sid = -1, lru_sid = -1;
                uint64_t oldest = UINT64_MAX;
                for (uint32_t s = 0; s < n_st; s++) {
                    if (e->streams[s].in_flight) continue;
                    if (e->streams[s].active && e->streams[s].sp_idx == sp) { sid = (int32_t)s; break; }
                    if (!e->streams[s].active) { lru_sid = (int32_t)s; oldest = 0; }
                    else if (e->streams[s].last_touch_seq < oldest) {
                        oldest = e->streams[s].last_touch_seq;
                        lru_sid = (int32_t)s;
                    }
                }
                if (sid < 0 && lru_sid < 0) break; /* All buffers in flight -> fall back to extent write */
                if (sid < 0) {
                    sid = lru_sid;
                    seq_stream_t *ev = &e->streams[sid];
                    if (ev->active) {
                        int frc = flush_one_stream_buf(e, ev);
                        if (frc < 0) return frc;
                    }
                    ev->active = true;
                    ev->sp_idx = sp;
                    ev->next_off_in_sp = off;
                    ev->valid_cnt = 0;
                    memset(ev->valid_bitmap, 0, sizeof(ev->valid_bitmap));
                }

                seq_stream_t *st = &e->streams[sid];
                st->last_touch_seq = e->op_seq;
                memcpy(st->buf + (size_t)off * BTL_BLK_BYTES,
                       src + (size_t)b * BTL_BLK_BYTES, (size_t)take * BTL_BLK_BYTES);
                for (uint32_t i = 0; i < take; i++) {
                    uint32_t bi = off + i;
                    uint64_t bit = 1ULL << (bi & 63U);
                    if (!(st->valid_bitmap[bi >> 6] & bit)) {
                        st->valid_bitmap[bi >> 6] |= bit;
                        st->valid_cnt++;
                    }
                    uint32_t old_loc = 0;
                    if (l2_remove(e, sp * BTL_SP_BLKS + bi, &old_loc)) {
                        if (e->l1[sp].exc_count > 0) e->l1[sp].exc_count--;
                        if (old_loc == L2_LOC_ZERO) {}
                        else if (old_loc & L2_LOC_T0_BIT) t0_free_slot(e, old_loc & ~L2_LOC_T0_BIT);
                        else t1_free_slot(e, old_loc);
                    } else if (e->t0_enabled) {
                        uint32_t cs = 0;
                        if (t0_hash_find(e, sp * BTL_SP_BLKS + bi, &cs)) t0_free_slot(e, cs);
                    }
                }
                st->next_off_in_sp = off + take;
                if (stream_is_complete_2m(st)) {
                    int rc = commit_complete_stream_superpage(e, st);
                    if (rc < 0) return rc;
                }
                b += take;
            }
            if (b >= nr_blks) return 0;
            start_lba += b;
            src += (size_t)b * BTL_BLK_BYTES;
            nr_blks -= b;
        }
    }

    return write_extent_exceptions(e, start_lba, src, nr_blks, flags);
}

int btl_write(btl_engine_t *e, uint64_t byte_off, const void *buf, size_t len, uint32_t flags) {
    pthread_mutex_lock(&e->lock);
    int rc = btl_write_locked(e, byte_off, buf, len, flags);
    pthread_mutex_unlock(&e->lock);
    return rc;
}

static bool has_stream_buf_4k(const btl_engine_t *e, uint32_t lba4k) {
    uint32_t sp = lba4k / BTL_SP_BLKS;
    uint32_t off = lba4k % BTL_SP_BLKS;
    for (uint32_t s = 0; s < NR_SEQ_STREAMS; s++) {
        const seq_stream_t *st = &e->streams[s];
        if (st->active && st->sp_idx == sp &&
            (st->valid_bitmap[off >> 6] & (1ULL << (off & 63U)))) {
            return true;
        }
    }
    return false;
}

static bool detect_seq_read_scan(btl_engine_t *e, uint32_t start_lba, uint32_t nr_blks, bool is_meta) {
    if (!e->cfg.enable_seq_read_bypass || is_meta) return false;
    if (!e->cfg.enable_batch_drain_v2) {
        if (start_lba == e->last_rd_end_lba) e->seq_rd_run_blks += nr_blks;
        else e->seq_rd_run_blks = nr_blks;
        e->last_rd_end_lba = start_lba + nr_blks;
        return e->seq_rd_run_blks >= 64U;
    }
    /* v2 16-Way Multi-Stream Sequential Read Detector (handles RocksDB N-way SST compaction!) */
    if (nr_blks >= 64U) return true;
    for (uint32_t i = 0; i < 16U; i++) {
        uint32_t end = e->rd_streams[i].end_lba;
        if (e->rd_streams[i].run_blks > 0 &&
            start_lba >= end && start_lba <= end + 8U) {
            e->rd_streams[i].end_lba = start_lba + nr_blks;
            e->rd_streams[i].run_blks += nr_blks;
            return e->rd_streams[i].run_blks >= 64U;
        }
    }
    uint32_t slot = e->rd_stream_rr++ & 15U;
    e->rd_streams[slot].end_lba = start_lba + nr_blks;
    e->rd_streams[slot].run_blks = nr_blks;
    return false;
}

static void maybe_admit_read_run_t0(btl_engine_t *e, uint32_t start_lba, const uint8_t *buf,
                                    uint32_t run, bool is_meta, bool is_seq_scan, bool can_unlock_io) {
    if (!e->t0_enabled) return;
    if (is_seq_scan) {
        e->stats.t0_seq_read_bypassed_blks += run;
        return;
    }
    /* Orthus-inspired Write-Congestion Gate: skip speculative data fills when M10 write pipe is busy */
    if (e->cfg.enable_batch_drain_v2 && !is_meta &&
        e->be->opt_is_congested && e->be->opt_is_congested(e->be)) {
        e->stats.orthus_bypass_fills += run;
        return;
    }

    for (uint32_t r = 0; r < run; r++) {
        uint32_t rlba = start_lba + r;
        uint32_t dummy = 0;
        if (l2_lookup(e, rlba, &dummy) || t0_hash_find(e, rlba, &dummy)) continue;
        if ((is_meta && e->cfg.enable_meta_pin) || ghost_check_and_record(e, rlba)) {
            uint32_t ns = 0;
            if (alloc_t0_slot(e, can_unlock_io ? OWNER_RESERVED : rlba, false, is_meta, &ns) == 0) {
                if (can_unlock_io) {
                    e->t0_pins[ns] = 1U;
                    pthread_mutex_unlock(&e->lock);
                }
                int wrc = e->be->opt_write(e->be, t0_slot_byte_off(e, ns),
                                           buf + (size_t)r * BTL_BLK_BYTES, BTL_BLK_BYTES, false);
                if (can_unlock_io) {
                    pthread_mutex_lock(&e->lock);
                    if (e->t0_pins[ns] > 0) e->t0_pins[ns]--;
                }
                if (wrc == 0 && !l2_lookup(e, rlba, &dummy) && !t0_hash_find(e, rlba, &dummy)) {
                    e->t0_owner_lba[ns] = rlba;
                    t0_hash_insert(e, rlba, ns);
                    e->stats.optane_bytes_written += BTL_BLK_BYTES;
                    e->stats.t0_read_admit_blks++;
                    if (is_meta) e->stats.t0_meta_pin_admit_blks++;
                } else if (can_unlock_io) {
                    t0_free_slot(e, ns);
                }
            }
        }
    }
}

static int btl_read_locked(btl_engine_t *e, uint64_t byte_off, void *buf, size_t len, uint32_t flags) {
    if (len == 0) return 0;
    if (byte_off + len > btl_exported_bytes(e)) return -EINVAL;

    e->stats.host_read_ops++;
    e->stats.host_read_bytes += len;
    bool is_meta = (flags & BTL_REQ_META) != 0;
    bool can_unlock_io = e->be->geom.thread_safe_reads;

    if ((byte_off & 4095ULL) != 0 || (len & 4095ULL) != 0) {
        uint64_t cur = byte_off;
        uint8_t *dst = (uint8_t *)buf;
        size_t rem = len;
        uint8_t tmp[4096] __attribute__((aligned(4096)));
        while (rem > 0) {
            uint64_t bo = cur & ~4095ULL;
            size_t in_b = (size_t)(cur & 4095ULL);
            size_t take = 4096ULL - in_b;
            if (take > rem) take = rem;
            int rc = btl_read_locked(e, bo, tmp, 4096ULL, flags);
            if (rc < 0) return rc;
            memcpy(dst, tmp + in_b, take);
            cur += take;
            dst += take;
            rem -= take;
        }
        return 0;
    }

    uint32_t start_lba = (uint32_t)(byte_off >> 12);
    uint32_t nr_blks = (uint32_t)(len >> 12);
    uint8_t *dst = (uint8_t *)buf;
    bool is_seq_scan = detect_seq_read_scan(e, start_lba, nr_blks, is_meta);

    uint32_t b = 0;
    while (b < nr_blks) {
        uint32_t cur_lba = start_lba + b;
        uint8_t *cur_dst = dst + (size_t)b * BTL_BLK_BYTES;
        uint32_t sp = cur_lba / BTL_SP_BLKS;
        uint32_t off_in_sp = cur_lba % BTL_SP_BLKS;
        uint32_t max_in_sp = BTL_SP_BLKS - off_in_sp;
        if (max_in_sp > nr_blks - b) max_in_sp = nr_blks - b;

        /* v2 Fast Path A: Coalesce contiguous Optane T0 hits into ONE NVMe pread! */
        if (e->cfg.enable_span_read_patch && e->t0_enabled && max_in_sp >= 2U) {
            uint32_t s0 = 0, l0 = 0;
            bool hit0 = false, dirty0 = false;
            if (!has_stream_buf_4k(e, cur_lba)) {
                if (l2_lookup(e, cur_lba, &l0) && (l0 & L2_LOC_T0_BIT)) {
                    s0 = l0 & ~L2_LOC_T0_BIT;
                    hit0 = true;
                    dirty0 = true;
                } else if (!l2_lookup(e, cur_lba, &l0) && t0_hash_find(e, cur_lba, &s0)) {
                    hit0 = true;
                } else if (l2_lookup(e, cur_lba, &l0) && l0 != L2_LOC_ZERO && t0_hash_find(e, cur_lba, &s0)) {
                    hit0 = true;
                }
            }
            if (hit0) {
                uint32_t crun = 1U;
                uint32_t dcnt = dirty0 ? 1U : 0U;
                while (crun < max_in_sp && s0 + crun < e->t0_cap_slots) {
                    uint32_t nlba = cur_lba + crun;
                    if (has_stream_buf_4k(e, nlba)) break;
                    uint32_t nl = 0, ns = 0;
                    if (l2_lookup(e, nlba, &nl)) {
                        if ((nl & L2_LOC_T0_BIT) && (nl & ~L2_LOC_T0_BIT) == s0 + crun) {
                            dcnt++;
                            crun++;
                            continue;
                        }
                        if (nl != L2_LOC_ZERO && t0_hash_find(e, nlba, &ns) && ns == s0 + crun) {
                            crun++;
                            continue;
                        }
                        break;
                    }
                    if (t0_hash_find(e, nlba, &ns) && ns == s0 + crun) {
                        crun++;
                        continue;
                    }
                    break;
                }
                if (crun >= 2U) {
                    if (can_unlock_io) {
                        for (uint32_t k = 0; k < crun; k++) {
                            if (e->t0_pins[s0 + k] < 255U) e->t0_pins[s0 + k]++;
                        }
                        pthread_mutex_unlock(&e->lock);
                    }
                    int rc = e->be->opt_read(e->be, t0_slot_byte_off(e, s0),
                                             cur_dst, (size_t)crun * BTL_BLK_BYTES);
                    if (can_unlock_io) {
                        pthread_mutex_lock(&e->lock);
                        for (uint32_t k = 0; k < crun; k++) {
                            if (e->t0_pins[s0 + k] > 0) e->t0_pins[s0 + k]--;
                        }
                    }
                    if (rc < 0) return rc;
                    e->stats.optane_bytes_read += (size_t)crun * BTL_BLK_BYTES;
                    e->stats.t0_dirty_hit_blks += dcnt;
                    e->stats.t0_clean_hit_blks += (crun - dcnt);
                    for (uint32_t k = 0; k < crun; k++) {
                        uint32_t sk = s0 + k;
                        if (e->t0_owner_lba[sk] == cur_lba + k) {
                            uint8_t fq = (e->t0_flags[sk] >> 2) & 3U;
                            if (fq < 3U) e->t0_flags[sk] = (e->t0_flags[sk] & 3U) | ((fq + 1U) << 2);
                        }
                    }
                    b += crun;
                    continue;
                }
            }
        }

        /* v2 Fast Path B: Span-Coalesced Base SMR Read + In-RAM Overlay Patch!
         * Eliminates 8.33 ms rotational slips & back-and-forth seeks on fragmented superpages! */
        uint32_t phys_sp = e->l1[sp].phys_sp;
        if (e->cfg.enable_span_read_patch && max_in_sp >= 2U && phys_sp != BTL_L1_UNMAPPED) {
            int32_t first_smr = -1, last_smr = -1;
            bool has_interleaved_overlay = false;
            bool has_t1_exc = false;
            for (uint32_t r = 0; r < max_in_sp; r++) {
                uint32_t rlba = cur_lba + r;
                uint32_t loc = 0, cs = 0;
                if (has_stream_buf_4k(e, rlba)) {
                    has_interleaved_overlay = true;
                } else if (l2_lookup(e, rlba, &loc)) {
                    has_interleaved_overlay = true;
                    if (!(loc & L2_LOC_T0_BIT) && loc != L2_LOC_ZERO) has_t1_exc = true;
                } else if (e->t0_enabled && t0_hash_find(e, rlba, &cs)) {
                    has_interleaved_overlay = true;
                } else {
                    if (first_smr < 0) first_smr = (int32_t)r;
                    last_smr = (int32_t)r;
                }
            }

            if (first_smr >= 0 && has_interleaved_overlay) {
                uint32_t smr_s = (uint32_t)first_smr;
                uint32_t smr_cnt = (uint32_t)(last_smr - first_smr + 1);
                uint64_t hdd_off = smr_sp_byte_off(e, phys_sp) +
                                   (uint64_t)(off_in_sp + smr_s) * BTL_BLK_BYTES;
                uint64_t gen0 = e->op_seq;

                if (has_t1_exc) {
                    if (e->l1[sp].heat < 245U) e->l1[sp].heat += 8U;
                    if (e->l1[sp].heat >= 64U) e->l1[sp].flags |= BTL_SP_FLAG_DEFRAG;
                }

                if (can_unlock_io) {
                    e->active_readers++;
                    pthread_mutex_unlock(&e->lock);
                }
                int rc = e->be->hdd_read(e->be, hdd_off,
                                         cur_dst + (size_t)smr_s * BTL_BLK_BYTES,
                                         (size_t)smr_cnt * BTL_BLK_BYTES);
                if (can_unlock_io) {
                    pthread_mutex_lock(&e->lock);
                    e->active_readers--;
                }
                if (rc < 0) return rc;
                if (can_unlock_io && e->op_seq != gen0 && e->l1[sp].phys_sp != phys_sp) {
                    continue; /* Superpage remapped concurrently -> retry cleanly */
                }

                e->stats.hdd_bytes_read += (size_t)smr_cnt * BTL_BLK_BYTES;
                e->stats.hdd_smr_read_blks += smr_cnt;
                e->stats.l1_direct_read_blks += smr_cnt;
                e->stats.span_coalesced_reads++;

                /* Patch overlays across [0 .. max_in_sp) */
                bool retry_span = false;
                for (uint32_t r = 0; r < max_in_sp; r++) {
                    uint32_t rlba = cur_lba + r;
                    uint8_t *rdst = cur_dst + (size_t)r * BTL_BLK_BYTES;
                    bool in_smr_span = (r >= smr_s && r < smr_s + smr_cnt);

                    if (stream_buf_lookup_4k(e, rlba, rdst)) continue;

                    uint32_t loc = 0;
                    if (l2_lookup(e, rlba, &loc)) {
                        if (loc == L2_LOC_ZERO) {
                            memset(rdst, 0, BTL_BLK_BYTES);
                        } else if (loc & L2_LOC_T0_BIT) {
                            uint32_t s = loc & ~L2_LOC_T0_BIT;
                            uint64_t o_off = t0_slot_byte_off(e, s);
                            if (can_unlock_io) {
                                if (e->t0_pins[s] < 255U) e->t0_pins[s]++;
                                pthread_mutex_unlock(&e->lock);
                            }
                            rc = e->be->opt_read(e->be, o_off, rdst, BTL_BLK_BYTES);
                            if (can_unlock_io) {
                                pthread_mutex_lock(&e->lock);
                                if (e->t0_pins[s] > 0) e->t0_pins[s]--;
                            }
                            if (rc < 0) return rc;
                            e->stats.optane_bytes_read += BTL_BLK_BYTES;
                            e->stats.t0_dirty_hit_blks++;
                        } else {
                            uint32_t cs = 0;
                            if (e->t0_enabled && t0_hash_find(e, rlba, &cs)) {
                                uint64_t o_off = t0_slot_byte_off(e, cs);
                                if (can_unlock_io) {
                                    if (e->t0_pins[cs] < 255U) e->t0_pins[cs]++;
                                    pthread_mutex_unlock(&e->lock);
                                }
                                rc = e->be->opt_read(e->be, o_off, rdst, BTL_BLK_BYTES);
                                if (can_unlock_io) {
                                    pthread_mutex_lock(&e->lock);
                                    if (e->t0_pins[cs] > 0) e->t0_pins[cs]--;
                                }
                                if (rc < 0) return rc;
                                e->stats.optane_bytes_read += BTL_BLK_BYTES;
                                e->stats.t0_clean_hit_blks++;
                            } else {
                                uint64_t t1_off = t1_slot_byte_off(e, loc);
                                uint64_t g1 = e->op_seq;
                                if (can_unlock_io) {
                                    e->active_readers++;
                                    pthread_mutex_unlock(&e->lock);
                                }
                                rc = e->be->hdd_read(e->be, t1_off, rdst, BTL_BLK_BYTES);
                                if (can_unlock_io) {
                                    pthread_mutex_lock(&e->lock);
                                    e->active_readers--;
                                }
                                if (rc < 0) return rc;
                                uint32_t now_loc = 0;
                                if (can_unlock_io && e->op_seq != g1 &&
                                    (!l2_lookup(e, rlba, &now_loc) || now_loc != loc)) {
                                    retry_span = true;
                                    break;
                                }
                                e->stats.hdd_bytes_read += BTL_BLK_BYTES;
                                e->stats.t1_exc_hit_blks++;
                            }
                        }
                        continue;
                    }

                    /* Clean block: if outside [smr_s .. smr_s+smr_cnt), fetch from T0 clean cache */
                    if (!in_smr_span) {
                        uint32_t cs = 0;
                        if (e->t0_enabled && t0_hash_find(e, rlba, &cs)) {
                            uint64_t o_off = t0_slot_byte_off(e, cs);
                            if (can_unlock_io) {
                                if (e->t0_pins[cs] < 255U) e->t0_pins[cs]++;
                                pthread_mutex_unlock(&e->lock);
                            }
                            rc = e->be->opt_read(e->be, o_off, rdst, BTL_BLK_BYTES);
                            if (can_unlock_io) {
                                pthread_mutex_lock(&e->lock);
                                if (e->t0_pins[cs] > 0) e->t0_pins[cs]--;
                            }
                            if (rc < 0) return rc;
                            e->stats.optane_bytes_read += BTL_BLK_BYTES;
                            e->stats.t0_clean_hit_blks++;
                        } else {
                            retry_span = true;
                            break;
                        }
                    } else if (e->t0_enabled) {
                        uint32_t cs = 0;
                        if (t0_hash_find(e, rlba, &cs) && e->t0_owner_lba[cs] == rlba) {
                            uint8_t fq = (e->t0_flags[cs] >> 2) & 3U;
                            if (fq < 3U) e->t0_flags[cs] = (e->t0_flags[cs] & 3U) | ((fq + 1U) << 2);
                        }
                    }
                }
                if (retry_span) continue;

                maybe_admit_read_run_t0(e, cur_lba, cur_dst, max_in_sp, is_meta, is_seq_scan, can_unlock_io);
                b += max_in_sp;
                continue;
            }
        }

        /* 1. Active DRAM sequential write stream buffer */
        if (stream_buf_lookup_4k(e, cur_lba, cur_dst)) {
            b++;
            continue;
        }

        /* 2. L2 Exception Table (L2_LOC_ZERO, T0 dirty/unfolded, OR T1 PMR exception) */
        uint32_t loc = 0;
        if (l2_lookup(e, cur_lba, &loc)) {
            if (loc == L2_LOC_ZERO) {
                memset(cur_dst, 0, BTL_BLK_BYTES);
                e->stats.l1_unmapped_zero_blks++;
            } else if (loc & L2_LOC_T0_BIT) {
                uint32_t s = loc & ~L2_LOC_T0_BIT;
                uint64_t o_off = t0_slot_byte_off(e, s);
                if (can_unlock_io) {
                    if (e->t0_pins[s] < 255U) e->t0_pins[s]++;
                    pthread_mutex_unlock(&e->lock);
                }
                int rc = e->be->opt_read(e->be, o_off, cur_dst, BTL_BLK_BYTES);
                if (can_unlock_io) {
                    pthread_mutex_lock(&e->lock);
                    if (e->t0_pins[s] > 0) e->t0_pins[s]--;
                }
                if (rc < 0) return rc;
                e->stats.optane_bytes_read += BTL_BLK_BYTES;
                e->stats.t0_dirty_hit_blks++;
                if (e->t0_owner_lba[s] == cur_lba) {
                    uint8_t freq = (e->t0_flags[s] >> 2) & 3U;
                    if (freq < 3U) e->t0_flags[s] = (e->t0_flags[s] & 3U) | ((freq + 1U) << 2);
                }
            } else {
                uint32_t cs = 0;
                if (e->t0_enabled && t0_hash_find(e, cur_lba, &cs)) {
                    uint64_t o_off = t0_slot_byte_off(e, cs);
                    if (can_unlock_io) {
                        if (e->t0_pins[cs] < 255U) e->t0_pins[cs]++;
                        pthread_mutex_unlock(&e->lock);
                    }
                    int rc = e->be->opt_read(e->be, o_off, cur_dst, BTL_BLK_BYTES);
                    if (can_unlock_io) {
                        pthread_mutex_lock(&e->lock);
                        if (e->t0_pins[cs] > 0) e->t0_pins[cs]--;
                    }
                    if (rc < 0) return rc;
                    e->stats.optane_bytes_read += BTL_BLK_BYTES;
                    e->stats.t0_clean_hit_blks++;
                    if (e->t0_owner_lba[cs] == cur_lba) {
                        uint8_t freq = (e->t0_flags[cs] >> 2) & 3U;
                        if (freq < 3U) e->t0_flags[cs] = (e->t0_flags[cs] & 3U) | ((freq + 1U) << 2);
                    }
                } else {
                    uint64_t h_off = t1_slot_byte_off(e, loc);
                    uint64_t gen0 = e->op_seq;
                    if (can_unlock_io) {
                        e->active_readers++;
                        pthread_mutex_unlock(&e->lock);
                    }
                    int rc = e->be->hdd_read(e->be, h_off, cur_dst, BTL_BLK_BYTES);
                    if (can_unlock_io) {
                        pthread_mutex_lock(&e->lock);
                        e->active_readers--;
                    }
                    if (rc < 0) return rc;
                    uint32_t cur_loc_now = 0;
                    if (can_unlock_io && e->op_seq != gen0 &&
                        (!l2_lookup(e, cur_lba, &cur_loc_now) || cur_loc_now != loc)) {
                        continue;
                    }
                    e->stats.hdd_bytes_read += BTL_BLK_BYTES;
                    e->stats.t1_exc_hit_blks++;
                    maybe_admit_read_run_t0(e, cur_lba, cur_dst, 1U, is_meta, is_seq_scan, can_unlock_io);
                }
            }
            b++;
            continue;
        }

        /* 3. T0 Optane Clean Read Cache */
        uint32_t cs = 0;
        if (e->t0_enabled && t0_hash_find(e, cur_lba, &cs)) {
            uint64_t o_off = t0_slot_byte_off(e, cs);
            if (can_unlock_io) {
                if (e->t0_pins[cs] < 255U) e->t0_pins[cs]++;
                pthread_mutex_unlock(&e->lock);
            }
            int rc = e->be->opt_read(e->be, o_off, cur_dst, BTL_BLK_BYTES);
            if (can_unlock_io) {
                pthread_mutex_lock(&e->lock);
                if (e->t0_pins[cs] > 0) e->t0_pins[cs]--;
            }
            if (rc < 0) return rc;
            e->stats.optane_bytes_read += BTL_BLK_BYTES;
            e->stats.t0_clean_hit_blks++;
            if (e->t0_owner_lba[cs] == cur_lba) {
                uint8_t freq = (e->t0_flags[cs] >> 2) & 3U;
                if (freq < 3U) e->t0_flags[cs] = (e->t0_flags[cs] & 3U) | ((freq + 1U) << 2);
            }
            b++;
            continue;
        }

        /* 4. L1 2 MiB Superpage Direct Read (coalesce contiguous direct blocks!) */
        if (phys_sp == BTL_L1_UNMAPPED) {
            memset(cur_dst, 0, BTL_BLK_BYTES);
            e->stats.l1_unmapped_zero_blks++;
            b++;
            continue;
        }

        uint32_t run = 1U;
        while (b + run < nr_blks && off_in_sp + run < BTL_SP_BLKS) {
            uint32_t nxt_lba = cur_lba + run;
            uint32_t dummy = 0;
            if (l2_lookup(e, nxt_lba, &dummy)) break;
            if (e->t0_enabled && t0_hash_find(e, nxt_lba, &dummy)) break;
            if (has_stream_buf_4k(e, nxt_lba)) break;
            run++;
        }

        uint64_t hdd_off = smr_sp_byte_off(e, phys_sp) + (uint64_t)off_in_sp * BTL_BLK_BYTES;
        uint64_t gen0 = e->op_seq;
        if (can_unlock_io) {
            e->active_readers++;
            pthread_mutex_unlock(&e->lock);
        }
        int rc = e->be->hdd_read(e->be, hdd_off, cur_dst, (size_t)run * BTL_BLK_BYTES);
        if (can_unlock_io) {
            pthread_mutex_lock(&e->lock);
            e->active_readers--;
        }
        if (rc < 0) return rc;

        /* Verify no concurrent write superseded this span during unlocked hdd_read */
        if (can_unlock_io && e->op_seq != gen0) {
            if (e->l1[sp].phys_sp != phys_sp) continue;
            bool dirty_race = false;
            for (uint32_t r = 0; r < run; r++) {
                uint32_t dummy = 0;
                if (l2_lookup(e, cur_lba + r, &dummy) || has_stream_buf_4k(e, cur_lba + r)) {
                    dirty_race = true;
                    break;
                }
            }
            if (dirty_race) continue;
        }

        e->stats.hdd_bytes_read += (size_t)run * BTL_BLK_BYTES;
        e->stats.hdd_smr_read_blks += run;
        e->stats.l1_direct_read_blks += run;

        maybe_admit_read_run_t0(e, cur_lba, cur_dst, run, is_meta, is_seq_scan, can_unlock_io);
        b += run;
    }
    return 0;
}

int btl_read(btl_engine_t *e, uint64_t byte_off, void *buf, size_t len, uint32_t flags) {
    pthread_mutex_lock(&e->lock);
    int rc = btl_read_locked(e, byte_off, buf, len, flags);
    pthread_mutex_unlock(&e->lock);
    return rc;
}

static int btl_flush_locked(btl_engine_t *e) {
    e->stats.host_flush_ops++;
    int rc = spill_partial_streams(e);
    if (rc < 0) return rc;
    return flush_pending_wal(e, e->hdd_media_unflushed);
}

int btl_flush(btl_engine_t *e) {
    pthread_mutex_lock(&e->lock);
    int rc = btl_flush_locked(e);
    pthread_mutex_unlock(&e->lock);
    return rc;
}

int btl_discard(btl_engine_t *e, uint64_t byte_off, size_t len) {
    pthread_mutex_lock(&e->lock);
    e->stats.host_discard_ops++;
    if (byte_off >= btl_exported_bytes(e) || len == 0) {
        pthread_mutex_unlock(&e->lock);
        return 0;
    }
    if (byte_off + len > btl_exported_bytes(e)) len = btl_exported_bytes(e) - byte_off;

    uint64_t aligned_s = (byte_off + BTL_SP_BYTES - 1ULL) & ~(uint64_t)(BTL_SP_BYTES - 1ULL);
    uint64_t aligned_e = (byte_off + len) & ~(uint64_t)(BTL_SP_BYTES - 1ULL);
    if (aligned_e <= aligned_s) {
        pthread_mutex_unlock(&e->lock);
        return 0;
    }

    uint32_t sp_s = (uint32_t)(aligned_s / BTL_SP_BYTES);
    uint32_t sp_e = (uint32_t)(aligned_e / BTL_SP_BYTES);
    for (uint32_t sp = sp_s; sp < sp_e; sp++) {
        for (uint32_t s = 0; s < NR_SEQ_STREAMS; s++) {
            if (e->streams[s].active && e->streams[s].sp_idx == sp) {
                e->streams[s].active = false;
                memset(e->streams[s].valid_bitmap, 0, sizeof(e->streams[s].valid_bitmap));
            }
        }
        uint32_t base_lba = sp * BTL_SP_BLKS;
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            uint32_t old_loc = 0;
            if (l2_remove(e, base_lba + i, &old_loc)) {
                if (old_loc & L2_LOC_T0_BIT) t0_free_slot(e, old_loc & ~L2_LOC_T0_BIT);
                else t1_free_slot(e, old_loc);
            } else if (e->t0_enabled) {
                uint32_t cs = 0;
                if (t0_hash_find(e, base_lba + i, &cs)) t0_free_slot(e, cs);
            }
        }
        retire_old_smr_sp(e, e->l1[sp].phys_sp);
        e->l1[sp].phys_sp = BTL_L1_UNMAPPED;
        e->l1[sp].exc_count = 0;
        e->l1[sp].flags |= BTL_SP_FLAG_ZERO;
        append_wal_item(e, 4U, sp, 0U);
    }
    pthread_mutex_unlock(&e->lock);
    return 0;
}

int btl_background_step(btl_engine_t *e, uint32_t max_superpages) {
    pthread_mutex_lock(&e->lock);
    if (e->t0_enabled && e->t0_dirty_count > e->t0_dirty_target) {
        drain_t0_dirty_batch(e, 128U);
    }
    for (uint32_t i = 0; i < max_superpages; i++) {
        if (fold_one_superpage(e, -1) < 0) break;
    }
    pthread_mutex_unlock(&e->lock);
    return 0;
}

static int btl_checkpoint_locked(btl_engine_t *e);
int btl_checkpoint(btl_engine_t *e) {
    pthread_mutex_lock(&e->lock);
    int rc = btl_checkpoint_locked(e);
    pthread_mutex_unlock(&e->lock);
    return rc;
}

static int btl_checkpoint_locked(btl_engine_t *e) {
    int rc = spill_partial_streams(e);
    if (rc < 0) return rc;

    /* Fold or drain all L2 exceptions only if clean shutdown wants empty L2?
     * Even faster: flush all pending WAL & media, OR drain T0 dirty to T1 and fold
     * remaining L2 exceptions if small, OR persist WAL floor!
     * Let's drain T0 dirty and fold dirty superpages if <= 64, otherwise flush WAL + L1! */
    if (e->t0_enabled && e->t0_dirty_count > 0) {
        drain_t0_dirty_batch(e, e->t0_cap_slots);
    }
    rc = flush_pending_wal(e, true);
    if (rc < 0) return rc;

    e->ckpt_gen++;
    uint64_t slot_off = (e->ckpt_gen & 1ULL) ? BTL_CKPT_A_OFF : BTL_CKPT_B_OFF;
    uint32_t l1_bytes = e->nr_exported_sps * (uint32_t)sizeof(btl_l1_entry_t);
    uint32_t l1_al_bytes = (l1_bytes + 4095U) & ~4095U;

    if (4096ULL + l1_al_bytes <= 64ULL * 1024ULL * 1024ULL) {
        rc = e->be->hdd_write(e->be, slot_off + 4096ULL, e->l1, l1_al_bytes, false);
        if (rc < 0) return rc;
        rc = e->be->hdd_flush(e->be);
        if (rc < 0) return rc;
    }

    btl_super_t sb;
    memset(&sb, 0, sizeof(sb));
    sb.magic = BTL_SB_MAGIC;
    sb.version = BTL_VERSION;
    sb.ckpt_gen = e->ckpt_gen;
    sb.committed_seq = e->wal_seq;
    sb.nr_zones = e->nr_zones;
    sb.nr_pmr_zones = e->nr_pmr_zones;
    sb.nr_exported_sps = e->nr_exported_sps;
    sb.l1_bytes = l1_bytes;
    sb.l1_crc32 = btl_crc32(0, e->l1, l1_bytes);
    sb.pmr_jrnl_step = e->t1_jrnl_step;
    sb.optane_bytes = e->t0_enabled ? e->be->geom.optane_bytes : 0ULL;
    sb.sb_crc32 = 0;
    sb.sb_crc32 = btl_crc32(0, &sb, sizeof(sb));

    memcpy(e->io_4k_scratch, &sb, sizeof(sb));
    rc = e->be->hdd_write(e->be, slot_off, e->io_4k_scratch, sizeof(sb), true);
    if (rc < 0) return rc;
    return e->be->hdd_flush(e->be);
}

typedef struct {
    uint64_t seq;
    uint16_t kind;
    uint16_t nr_items;
    uint32_t fua_lba4k;
    uint32_t fua_slot_id;
    wal_item_t *items;
} replay_rec_t;

static int cmp_replay_seq(const void *a, const void *b) {
    uint64_t x = ((const replay_rec_t *)a)->seq;
    uint64_t y = ((const replay_rec_t *)b)->seq;
    return (x > y) - (x < y);
}

static void apply_wal_item_recovery(btl_engine_t *e, const wal_item_t *it) {
    if (it->op == 1U) { /* L2_T1_SLOT */
        uint32_t lba = it->key, s = it->val;
        if (lba >= e->exported_blks4k || s >= e->t1_total_slots) return;
        uint32_t prev = 0;
        bool had = l2_lookup(e, lba, &prev);
        bool wn = false;
        l2_upsert(e, lba, s, &wn);
        if (wn) e->l1[lba / BTL_SP_BLKS].exc_count++;
        else if (had && !(prev & L2_LOC_T0_BIT) && prev != s) t1_free_slot(e, prev);
        if (e->t1_owner_lba[s] == UINT32_MAX && s >= BTL_PMR_JRNL_SLOTS) e->t1_used++;
        e->t1_owner_lba[s] = lba;
    } else if (it->op == 2U && e->t0_enabled) { /* L2_T0_SLOT */
        uint32_t lba = it->key, s = it->val;
        if (lba >= e->exported_blks4k || s >= e->t0_cap_slots) return;
        uint32_t prev = 0;
        bool had = l2_lookup(e, lba, &prev);
        bool wn = false;
        l2_upsert(e, lba, L2_LOC_T0_BIT | s, &wn);
        if (wn) e->l1[lba / BTL_SP_BLKS].exc_count++;
        else if (had) {
            if (prev & L2_LOC_T0_BIT) {
                if ((prev & ~L2_LOC_T0_BIT) != s) t0_free_slot(e, prev & ~L2_LOC_T0_BIT);
            } else {
                t1_free_slot(e, prev);
            }
        }
        e->t0_owner_lba[s] = lba;
        if (!(e->t0_flags[s] & T0F_DIRTY)) {
            e->t0_flags[s] |= T0F_DIRTY;
            e->t0_dirty_count++;
        }
        t0_hash_insert(e, lba, s);
    } else if (it->op == 3U) { /* L1_DIRECT_SP */
        uint32_t sp = it->key, phys = it->val;
        if (sp >= e->nr_exported_sps) return;
        uint32_t base = sp * BTL_SP_BLKS;
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            uint32_t ol = 0;
            if (l2_remove(e, base + i, &ol)) {
                if (ol & L2_LOC_T0_BIT) t0_free_slot(e, ol & ~L2_LOC_T0_BIT);
                else t1_free_slot(e, ol);
            }
        }
        e->l1[sp].phys_sp = phys;
        e->l1[sp].exc_count = 0;
    } else if (it->op == 4U) { /* DISCARD_SP */
        uint32_t sp = it->key;
        if (sp >= e->nr_exported_sps) return;
        uint32_t base = sp * BTL_SP_BLKS;
        for (uint32_t i = 0; i < BTL_SP_BLKS; i++) {
            uint32_t ol = 0;
            if (l2_remove(e, base + i, &ol)) {
                if (ol & L2_LOC_T0_BIT) t0_free_slot(e, ol & ~L2_LOC_T0_BIT);
                else t1_free_slot(e, ol);
            }
        }
        e->l1[sp].phys_sp = BTL_L1_UNMAPPED;
        e->l1[sp].exc_count = 0;
    }
}

static int recover_from_media(btl_engine_t *e) {
    btl_super_t sba, sbb, best_sb;
    memset(&best_sb, 0, sizeof(best_sb));
    bool valid_a = false, valid_b = false;

    if (e->be->hdd_read(e->be, BTL_CKPT_A_OFF, e->io_4k_scratch, 4096) == 0) {
        memcpy(&sba, e->io_4k_scratch, sizeof(sba));
        uint32_t c = sba.sb_crc32;
        sba.sb_crc32 = 0;
        if (sba.magic == BTL_SB_MAGIC && btl_crc32(0, &sba, sizeof(sba)) == c &&
            sba.nr_exported_sps == e->nr_exported_sps) {
            valid_a = true;
        }
    }
    if (e->be->hdd_read(e->be, BTL_CKPT_B_OFF, e->io_4k_scratch, 4096) == 0) {
        memcpy(&sbb, e->io_4k_scratch, sizeof(sbb));
        uint32_t c = sbb.sb_crc32;
        sbb.sb_crc32 = 0;
        if (sbb.magic == BTL_SB_MAGIC && btl_crc32(0, &sbb, sizeof(sbb)) == c &&
            sbb.nr_exported_sps == e->nr_exported_sps) {
            valid_b = true;
        }
    }
    if (!valid_a && !valid_b) return -EINVAL;

    uint64_t best_off = BTL_CKPT_A_OFF;
    if (valid_a && (!valid_b || sba.ckpt_gen >= sbb.ckpt_gen)) {
        best_sb = sba;
        best_off = BTL_CKPT_A_OFF;
    } else {
        best_sb = sbb;
        best_off = BTL_CKPT_B_OFF;
    }

    uint32_t l1_al = (best_sb.l1_bytes + 4095U) & ~4095U;
    uint8_t *l1_tmp = alloc_aligned4k(l1_al);
    if (e->be->hdd_read(e->be, best_off + 4096ULL, l1_tmp, l1_al) < 0) {
        free(l1_tmp);
        return -EIO;
    }
    if (btl_crc32(0, l1_tmp, best_sb.l1_bytes) != best_sb.l1_crc32) {
        free(l1_tmp);
        return -EIO;
    }
    memcpy(e->l1, l1_tmp, best_sb.l1_bytes);
    free(l1_tmp);
    for (uint32_t sp = 0; sp < e->nr_exported_sps; sp++) e->l1[sp].exc_count = 0;

    e->ckpt_gen = best_sb.ckpt_gen;
    e->wal_seq = best_sb.committed_seq;
    e->t1_jrnl_step = best_sb.pmr_jrnl_step;

    /* Collect all valid WAL records from PMR journal ring + (if enabled) Optane WAL ring */
    uint32_t max_recs = BTL_PMR_JRNL_SLOTS + (e->t0_enabled ? e->t0_wal_pages : 0U);
    replay_rec_t *recs = calloc(max_recs, sizeof(replay_rec_t));
    uint32_t nrecs = 0;

    for (uint32_t s = 0; s < BTL_PMR_JRNL_SLOTS; s++) {
        uint64_t off = BTL_PMR_JRNL_OFF + (uint64_t)s * 8192ULL;
        if (e->be->hdd_read(e->be, off, e->io_4k_scratch, 8192U) < 0) continue;
        btl_wal_page_t wp;
        memcpy(&wp, e->io_4k_scratch, sizeof(wp));
        if (wp.magic != BTL_WAL_MAGIC || wp.ckpt_gen_floor < e->ckpt_gen) continue;
        uint32_t rcrc = wp.rec_crc32;
        wp.rec_crc32 = 0;
        if (btl_crc32(0, &wp, sizeof(wp)) != rcrc) continue;
        if (wp.kind == WAL_REC_FUA_4K) {
            if (btl_crc32(0, e->io_4k_scratch + 4096, 4096) != wp.payload_crc32) continue;
        }
        recs[nrecs].seq = wp.seq;
        recs[nrecs].kind = wp.kind;
        recs[nrecs].nr_items = wp.nr_items;
        recs[nrecs].fua_lba4k = wp.fua_lba4k;
        recs[nrecs].fua_slot_id = s;
        if (wp.nr_items > 0 && wp.nr_items <= WAL_MAX_ITEMS) {
            recs[nrecs].items = malloc(wp.nr_items * sizeof(wal_item_t));
            memcpy(recs[nrecs].items, wp.items, wp.nr_items * sizeof(wal_item_t));
        }
        nrecs++;
    }

    if (e->t0_enabled) {
        for (uint32_t p = 0; p < e->t0_wal_pages; p++) {
            if (e->be->opt_read(e->be, (uint64_t)p * BTL_BLK_BYTES, e->io_4k_scratch, 4096) < 0) continue;
            btl_wal_page_t wp;
            memcpy(&wp, e->io_4k_scratch, sizeof(wp));
            if (wp.magic != BTL_WAL_MAGIC || wp.ckpt_gen_floor < e->ckpt_gen) continue;
            uint32_t rcrc = wp.rec_crc32;
            wp.rec_crc32 = 0;
            if (btl_crc32(0, &wp, sizeof(wp)) != rcrc) continue;
            recs[nrecs].seq = wp.seq;
            recs[nrecs].kind = wp.kind;
            recs[nrecs].nr_items = wp.nr_items;
            if (wp.nr_items > 0 && wp.nr_items <= WAL_MAX_ITEMS) {
                recs[nrecs].items = malloc(wp.nr_items * sizeof(wal_item_t));
                memcpy(recs[nrecs].items, wp.items, wp.nr_items * sizeof(wal_item_t));
            }
            nrecs++;
        }
    }

    qsort(recs, nrecs, sizeof(replay_rec_t), cmp_replay_seq);
    for (uint32_t i = 0; i < nrecs; i++) {
        if (recs[i].seq > e->wal_seq) e->wal_seq = recs[i].seq;
        if (recs[i].kind == WAL_REC_FUA_4K) {
            wal_item_t it = { .op = 1U, .key = recs[i].fua_lba4k, .val = recs[i].fua_slot_id };
            apply_wal_item_recovery(e, &it);
            e->t1_jrnl_step++;
        } else if (recs[i].kind == WAL_REC_BATCH_MAP) {
            for (uint16_t k = 0; k < recs[i].nr_items; k++) {
                apply_wal_item_recovery(e, &recs[i].items[k]);
            }
            if (e->t0_enabled) e->t0_wal_cursor++;
            else e->t1_jrnl_step++;
        }
        free(recs[i].items);
    }
    free(recs);

    /* Reconcile reverse SMR map & actual ZBC zone write pointers (treating uncommitted tails as dead) */
    for (uint32_t z = 0; z < e->nr_smr_zones; z++) {
        uint64_t wp_b = 0;
        if (e->be->hdd_report_wp(e->be, e->nr_pmr_zones + z, &wp_b) == 0) {
            uint64_t rel_b = wp_b - (uint64_t)(e->nr_pmr_zones + z) * BTL_ZONE_BYTES;
            e->smr_zones[z].wp_sp = (uint16_t)((rel_b + BTL_SP_BYTES - 1ULL) / BTL_SP_BYTES);
        }
        e->smr_zones[z].valid_sps = 0;
    }
    for (uint32_t sp = 0; sp < e->nr_exported_sps; sp++) {
        uint32_t phys = e->l1[sp].phys_sp;
        if (phys == BTL_L1_UNMAPPED) continue;
        uint32_t flat = phys - 1U;
        uint32_t z = flat / BTL_SPS_PER_ZONE;
        if (z < e->nr_smr_zones) {
            e->rev_smr_sp[flat] = sp;
            e->smr_zones[z].valid_sps++;
        }
    }
    return 0;
}

/* =========================================================================
 * Engine Creation, Destruction & Stats JSON
 * ========================================================================= */
btl_engine_t *btl_create(btl_backend_t *be, const btl_config_t *cfg_in, bool format_fresh) {
    if (!be || be->geom.nr_pmr_zones < 2 || be->geom.nr_zones <= be->geom.nr_pmr_zones + 4) {
        return NULL;
    }

    btl_engine_t *e = calloc(1, sizeof(*e));
    pthread_mutex_init(&e->lock, NULL);
    e->be = be;
    if (cfg_in) e->cfg = *cfg_in;
    else btl_default_config(&e->cfg);

    e->nr_zones = be->geom.nr_zones;
    e->nr_pmr_zones = be->geom.nr_pmr_zones;
    e->nr_smr_zones = e->nr_zones - e->nr_pmr_zones;
    e->reserve_smr_zones = e->cfg.reserve_smr_zones
                           ? e->cfg.reserve_smr_zones
                           : ((e->nr_smr_zones / 20U >= 6U) ? (e->nr_smr_zones / 20U) : 6U);
    if (e->reserve_smr_zones >= e->nr_smr_zones) e->reserve_smr_zones = 2U;

    uint32_t exported_zones = e->nr_smr_zones - e->reserve_smr_zones;
    e->nr_exported_sps = exported_zones * BTL_SPS_PER_ZONE;
    e->exported_blks4k = e->nr_exported_sps * BTL_SP_BLKS;

    /* PMR radial co-location band (~74% of SMR capacity -> u ~ u_PMR = 0.673!) */
    e->coloc_smr_start = e->cfg.pmr_coloc_smr_zone
                         ? e->cfg.pmr_coloc_smr_zone
                         : (uint32_t)(((uint64_t)e->nr_smr_zones * 74ULL) / 100ULL);
    if (e->coloc_smr_start >= e->nr_smr_zones) e->coloc_smr_start = e->nr_smr_zones / 2U;

    e->open_od_zone = -1;
    e->open_hot_zone = -1;

    /* Allocate L1 & Reverse SMR tables */
    size_t l1_sz = (size_t)e->nr_exported_sps * sizeof(btl_l1_entry_t);
    e->l1 = alloc_aligned4k(l1_sz);
    size_t rev_sz = (size_t)e->nr_smr_zones * BTL_SPS_PER_ZONE * sizeof(uint32_t);
    e->rev_smr_sp = malloc(rev_sz);
    memset(e->rev_smr_sp, 0xff, rev_sz);
    e->smr_zones = calloc(e->nr_smr_zones, sizeof(smr_zone_t));

    /* Tier T1 PMR slots */
    e->t1_jrnl_slots = BTL_PMR_JRNL_SLOTS;
    e->t1_heap_slots = (e->nr_pmr_zones - 1U) * BTL_ZONE_BLKS;
    /* Cap T1 owner table at 16M slots (64 GiB PMR heap) for bounded DRAM at full 14 TB scale */
    if (e->t1_heap_slots > 16777216U) e->t1_heap_slots = 16777216U;
    e->t1_total_slots = e->t1_jrnl_slots + e->t1_heap_slots;
    e->t1_owner_lba = malloc((size_t)e->t1_total_slots * sizeof(uint32_t));
    memset(e->t1_owner_lba, 0xff, (size_t)e->t1_total_slots * sizeof(uint32_t));

    /* Tier T0 Optional Intel Optane NVMe */
    if (e->cfg.enable_optane && be->geom.optane_bytes >= (8ULL * 1024ULL * 1024ULL)) {
        e->t0_enabled = true;
        uint64_t wal_b = be->geom.optane_bytes / 16ULL;
        if (wal_b < 2ULL * 1024ULL * 1024ULL) wal_b = 2ULL * 1024ULL * 1024ULL;
        if (wal_b > 256ULL * 1024ULL * 1024ULL) wal_b = 256ULL * 1024ULL * 1024ULL;
        wal_b &= ~4095ULL;
        e->t0_wal_bytes = wal_b;
        e->t0_wal_pages = (uint32_t)(wal_b / BTL_BLK_BYTES);
        e->t0_data_base = wal_b;
        e->t0_cap_slots = (uint32_t)((be->geom.optane_bytes - wal_b) / BTL_BLK_BYTES);
        e->t0_dirty_target = (e->t0_cap_slots * 25U) / 100U;
        e->t0_dirty_hwm = (e->t0_cap_slots * 45U) / 100U;
        e->t0_meta_cap = (e->t0_cap_slots * 25U) / 100U;

        e->t0_owner_lba = malloc((size_t)e->t0_cap_slots * sizeof(uint32_t));
        memset(e->t0_owner_lba, 0xff, (size_t)e->t0_cap_slots * sizeof(uint32_t));
        e->t0_flags = calloc(e->t0_cap_slots, 1);
        e->t0_pins = calloc(e->t0_cap_slots, 1);

        uint32_t hcap = next_pow2_u32(e->t0_cap_slots * 2U);
        e->t0_hash = malloc((size_t)hcap * sizeof(uint32_t));
        memset(e->t0_hash, 0xff, (size_t)hcap * sizeof(uint32_t));
        e->t0_hash_mask = hcap - 1U;

        uint32_t gcap = next_pow2_u32(e->t0_cap_slots * 4U);
        if (gcap < 256U) gcap = 256U;
        e->ghost_ring = malloc((size_t)gcap * sizeof(uint32_t));
        memset(e->ghost_ring, 0xff, (size_t)gcap * sizeof(uint32_t));
        e->ghost_mask = gcap - 1U;
    }

    /* Bounded L2 Exception Hash Table */
    uint32_t def_max_exc = e->cfg.max_l2_exceptions
                           ? e->cfg.max_l2_exceptions
                           : (e->t1_heap_slots + e->t0_cap_slots);
    if (def_max_exc > 16777216U) def_max_exc = 16777216U; /* <= 16M exceptions -> 256 MiB hash */
    if (def_max_exc < 32768U) def_max_exc = 32768U;
    e->l2_max_live = def_max_exc;
    e->l2_cap = next_pow2_u32((uint32_t)((uint64_t)def_max_exc * 2ULL));
    e->l2_mask = e->l2_cap - 1U;
    e->l2_tbl = malloc((size_t)e->l2_cap * sizeof(l2_slot_t));
    for (uint32_t i = 0; i < e->l2_cap; i++) {
        e->l2_tbl[i].lba4k = L2_KEY_EMPTY;
        e->l2_tbl[i].loc = 0;
    }

    for (uint32_t s = 0; s < NR_SEQ_STREAMS; s++) {
        e->streams[s].buf = alloc_aligned4k(BTL_SP_BYTES);
    }
    e->pending_wal = alloc_aligned4k(sizeof(btl_wal_page_t));
    e->io_4k_scratch = alloc_aligned4k(8192U);
    e->fold_2m_buf = alloc_aligned4k(BTL_SP_BYTES);

    /* Record exact DRAM index footprint */
    e->stats.dram_l1_bytes = l1_sz;
    e->stats.dram_rev_bytes = rev_sz + (size_t)e->nr_smr_zones * sizeof(smr_zone_t);
    e->stats.dram_l2_bytes = (size_t)e->l2_cap * sizeof(l2_slot_t);
    e->stats.dram_total_index_bytes = e->stats.dram_l1_bytes + e->stats.dram_rev_bytes +
                                      e->stats.dram_l2_bytes +
                                      (e->t0_enabled ? ((size_t)e->t0_cap_slots * 5ULL +
                                                        (size_t)(e->t0_hash_mask + 1U) * 4ULL +
                                                        (size_t)(e->ghost_mask + 1U) * 4ULL) : 0ULL);

    if (format_fresh) {
        if (be->geom.has_data_store) {
            /* Zero WAL headers so recovery never sees stale pages on fresh format */
            uint8_t *zbuf = alloc_aligned4k(65536U);
            for (uint64_t off = 0; off < BTL_PMR_JRNL_BYTES; off += 65536ULL) {
                be->hdd_write(be, BTL_PMR_JRNL_OFF + off, zbuf, 65536U, false);
            }
            if (e->t0_enabled) {
                for (uint64_t off = 0; off < e->t0_wal_bytes; off += 65536ULL) {
                    size_t step = (e->t0_wal_bytes - off > 65536ULL) ? 65536U : (size_t)(e->t0_wal_bytes - off);
                    be->opt_write(be, off, zbuf, step, false);
                }
                be->opt_flush(be);
            }
            free(zbuf);
            /* Reset SMR zones only if non-empty (instant on fresh disk) */
            for (uint32_t z = 0; z < e->nr_smr_zones; z++) {
                uint64_t wp_b = 0;
                if (be->hdd_report_wp(be, e->nr_pmr_zones + z, &wp_b) == 0 &&
                    wp_b > (uint64_t)(e->nr_pmr_zones + z) * BTL_ZONE_BYTES) {
                    be->hdd_reset_zone(be, e->nr_pmr_zones + z);
                }
            }
            btl_checkpoint(e);
        }
        btl_reset_stats(e);
    } else {
        if (recover_from_media(e) < 0) {
            btl_destroy(e, false);
            return NULL;
        }
    }
    return e;
}

void btl_destroy(btl_engine_t *e, bool clean_checkpoint) {
    if (!e) return;
    if (clean_checkpoint) {
        btl_checkpoint(e);
    }
    free(e->l1);
    free(e->rev_smr_sp);
    free(e->smr_zones);
    free(e->l2_tbl);
    free(e->t1_owner_lba);
    free(e->t0_owner_lba);
    free(e->t0_flags);
    free(e->t0_pins);
    free(e->t0_hash);
    free(e->ghost_ring);
    for (uint32_t s = 0; s < NR_SEQ_STREAMS; s++) free(e->streams[s].buf);
    free(e->pending_wal);
    free(e->io_4k_scratch);
    free(e->fold_2m_buf);
    pthread_mutex_destroy(&e->lock);
    free(e);
}

uint64_t btl_exported_bytes(const btl_engine_t *e) {
    return (uint64_t)e->nr_exported_sps * BTL_SP_BYTES;
}

uint32_t btl_exported_blocks4k(const btl_engine_t *e) {
    return e->exported_blks4k;
}

uint16_t btl_peek_sp_exc_count(const btl_engine_t *e, uint64_t byte_off) {
    uint32_t sp = (uint32_t)(byte_off / BTL_SP_BYTES);
    if (!e || sp >= e->nr_exported_sps) return 0;
    return e->l1[sp].exc_count;
}

void btl_get_stats(const btl_engine_t *e, btl_stats_t *out) {
    *out = e->stats;
}

void btl_reset_stats(btl_engine_t *e) {
    size_t l1 = e->stats.dram_l1_bytes;
    size_t rv = e->stats.dram_rev_bytes;
    size_t l2 = e->stats.dram_l2_bytes;
    size_t tot = e->stats.dram_total_index_bytes;
    memset(&e->stats, 0, sizeof(e->stats));
    e->stats.dram_l1_bytes = l1;
    e->stats.dram_rev_bytes = rv;
    e->stats.dram_l2_bytes = l2;
    e->stats.dram_total_index_bytes = tot;
}

int btl_write_stats_json(const btl_engine_t *e, const char *path) {
    FILE *fp = fopen(path, "w");
    if (!fp) return -errno;
    const btl_stats_t *s = &e->stats;
    double hdd_wa = (s->host_write_bytes > 0) ? ((double)s->hdd_bytes_written / (double)s->host_write_bytes) : 0.0;
    double opt_wa = (s->host_write_bytes > 0) ? ((double)s->optane_bytes_written / (double)s->host_write_bytes) : 0.0;
    fprintf(fp, "{\n"
        "  \"host_read_ops\": %llu,\n"
        "  \"host_write_ops\": %llu,\n"
        "  \"host_fua_ops\": %llu,\n"
        "  \"host_flush_ops\": %llu,\n"
        "  \"host_discard_ops\": %llu,\n"
        "  \"host_read_mib\": %.3f,\n"
        "  \"host_write_mib\": %.3f,\n"
        "  \"hdd_write_mib\": %.3f,\n"
        "  \"hdd_read_mib\": %.3f,\n"
        "  \"optane_write_mib\": %.3f,\n"
        "  \"optane_read_mib\": %.3f,\n"
        "  \"hdd_wa\": %.4f,\n"
        "  \"optane_wa\": %.4f,\n"
        "  \"l1_direct_read_blks\": %llu,\n"
        "  \"l1_unmapped_zero_blks\": %llu,\n"
        "  \"t0_dirty_hit_blks\": %llu,\n"
        "  \"t0_clean_hit_blks\": %llu,\n"
        "  \"t1_exc_hit_blks\": %llu,\n"
        "  \"hdd_smr_read_blks\": %llu,\n"
        "  \"seq_bypass_superpages\": %llu,\n"
        "  \"t0_wal_fua_writes\": %llu,\n"
        "  \"t0_dirty_coalesced_blks\": %llu,\n"
        "  \"t0_read_admit_blks\": %llu,\n"
        "  \"t0_meta_pin_admit_blks\": %llu,\n"
        "  \"t0_seq_read_bypassed_blks\": %llu,\n"
        "  \"t0_to_t1_drained_blks\": %llu,\n"
        "  \"t1_fua_journal_writes\": %llu,\n"
        "  \"t1_heap_writes\": %llu,\n"
        "  \"folds_completed\": %llu,\n"
        "  \"smr_zones_reset_free\": %llu,\n"
        "  \"smr_gc_compactions\": %llu,\n"
        "  \"smr_od_superpages\": %llu,\n"
        "  \"smr_coloc_superpages\": %llu,\n"
        "  \"dram_l1_mib\": %.3f,\n"
        "  \"dram_total_index_mib\": %.3f\n"
        "}\n",
        (unsigned long long)s->host_read_ops,
        (unsigned long long)s->host_write_ops,
        (unsigned long long)s->host_fua_ops,
        (unsigned long long)s->host_flush_ops,
        (unsigned long long)s->host_discard_ops,
        (double)s->host_read_bytes / 1048576.0,
        (double)s->host_write_bytes / 1048576.0,
        (double)s->hdd_bytes_written / 1048576.0,
        (double)s->hdd_bytes_read / 1048576.0,
        (double)s->optane_bytes_written / 1048576.0,
        (double)s->optane_bytes_read / 1048576.0,
        hdd_wa, opt_wa,
        (unsigned long long)s->l1_direct_read_blks,
        (unsigned long long)s->l1_unmapped_zero_blks,
        (unsigned long long)s->t0_dirty_hit_blks,
        (unsigned long long)s->t0_clean_hit_blks,
        (unsigned long long)s->t1_exc_hit_blks,
        (unsigned long long)s->hdd_smr_read_blks,
        (unsigned long long)s->seq_bypass_superpages,
        (unsigned long long)s->t0_wal_fua_writes,
        (unsigned long long)s->t0_dirty_coalesced_blks,
        (unsigned long long)s->t0_read_admit_blks,
        (unsigned long long)s->t0_meta_pin_admit_blks,
        (unsigned long long)s->t0_seq_read_bypassed_blks,
        (unsigned long long)s->t0_to_t1_drained_blks,
        (unsigned long long)s->t1_fua_journal_writes,
        (unsigned long long)s->t1_heap_writes,
        (unsigned long long)s->folds_completed,
        (unsigned long long)s->smr_zones_reset_free,
        (unsigned long long)s->smr_gc_compactions,
        (unsigned long long)s->smr_od_superpages,
        (unsigned long long)s->smr_coloc_superpages,
        (double)s->dram_l1_bytes / 1048576.0,
        (double)s->dram_total_index_bytes / 1048576.0);
    fclose(fp);
    return 0;
}

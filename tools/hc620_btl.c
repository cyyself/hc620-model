/*
 * tools/hc620_btl.c — Linux `ublk` (`ublk_drv` + `liburing`) Block-Level
 * Translation Layer Daemon & Control Utility for HC620 ZBC SMR HDDs.
 *
 * Exposes a standard 4 KiB conventional random-R/W block device `/dev/ublkb<N>`
 * supporting READ, WRITE, FUA, FLUSH, DISCARD, WRITE_ZEROES, and REQ_META hints,
 * backed by a ZBC SMR HDD (`/dev/sda` or `/dev/sdc`) plus optional Intel Optane
 * NVMe cache (`--optane /dev/nvme... --optane-mib 64` or `--optane none`).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <linux/ublk_cmd.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../btl/btl.h"

#define BTL_UBLK_QD         64U
#define BTL_UBLK_MAX_IO     (512U * 1024U)
#define BTL_NR_WORKERS      8U
#define BTL_EVFD_UDATA      0xffffULL
#define BTL_MAX_TRACE_EVS   2000000U

typedef struct {
    uint64_t t_ns;
    uint32_t lba4k;
    uint32_t blks4k;
    uint16_t sp_exc_cnt;
    uint16_t qd;
    uint8_t  op;
    uint8_t  flags; /* bit0: FUA, bit1: META */
    uint16_t pad;
} __attribute__((packed)) btl_trace_ev_t; /* 24 bytes */

static uint64_t trace_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

typedef struct {
    int                         char_fd;
    int                         ev_fd;
    btl_engine_t               *eng;
    const struct ublksrv_io_desc *iods;
    void                       *tag_bufs[BTL_UBLK_QD];

    pthread_mutex_t             q_mu;
    pthread_cond_t              q_cv;
    bool                        shutdown;
    uint16_t                    work_q[BTL_UBLK_QD * 2U];
    uint32_t                    wq_head;
    uint32_t                    wq_tail;

    pthread_mutex_t             c_mu;
    struct { uint16_t tag; int32_t res; } comp_q[BTL_UBLK_QD * 2U];
    uint32_t                    cq_head;
    uint32_t                    cq_tail;
} ublk_pool_t;

static void *btl_worker_fn(void *arg) {
    ublk_pool_t *p = (ublk_pool_t *)arg;
    for (;;) {
        pthread_mutex_lock(&p->q_mu);
        while (p->wq_head == p->wq_tail && !p->shutdown) {
            pthread_cond_wait(&p->q_cv, &p->q_mu);
        }
        if (p->wq_head == p->wq_tail && p->shutdown) {
            pthread_mutex_unlock(&p->q_mu);
            break;
        }
        uint16_t tag = p->work_q[p->wq_head++ % (BTL_UBLK_QD * 2U)];
        pthread_mutex_unlock(&p->q_mu);

        const struct ublksrv_io_desc *iod = &p->iods[tag];
        void *io_buf = p->tag_bufs[tag];
        uint8_t op = ublksrv_get_op(iod);
        /* Note: UBLK_IO_F_* constants in <linux/ublk_cmd.h> are defined at bits 8..31
         * directly in iod->op_flags (whereas ublksrv_get_flags() shifts >> 8)! */
        uint32_t raw_op_fl = iod->op_flags;
        uint32_t btl_fl = 0;
        if (raw_op_fl & UBLK_IO_F_FUA)  btl_fl |= BTL_REQ_FUA;
        if (raw_op_fl & UBLK_IO_F_META) btl_fl |= BTL_REQ_META;

        uint64_t byte_off = iod->start_sector << 9;
        size_t bytes = (size_t)iod->nr_sectors << 9;
        off_t ublk_copy_off = (off_t)UBLKSRV_IO_BUF_OFFSET +
                              ((off_t)0 << UBLK_QID_OFF) +
                              ((off_t)tag << UBLK_TAG_OFF);
        int32_t io_res = 0;

        if (op == UBLK_IO_OP_READ) {
            int brc = btl_read(p->eng, byte_off, io_buf, bytes, btl_fl);
            if (brc < 0) {
                io_res = brc;
            } else {
                ssize_t cp = pwrite(p->char_fd, io_buf, bytes, ublk_copy_off);
                io_res = (cp == (ssize_t)bytes) ? (int32_t)bytes : -EIO;
            }
        } else if (op == UBLK_IO_OP_WRITE) {
            ssize_t cp = pread(p->char_fd, io_buf, bytes, ublk_copy_off);
            if (cp != (ssize_t)bytes) {
                io_res = -EIO;
            } else {
                int brc = btl_write(p->eng, byte_off, io_buf, bytes, btl_fl);
                io_res = (brc == 0) ? (int32_t)bytes : brc;
            }
        } else if (op == UBLK_IO_OP_FLUSH) {
            io_res = btl_flush(p->eng);
        } else if (op == UBLK_IO_OP_DISCARD) {
            io_res = btl_discard(p->eng, byte_off, bytes);
        } else if (op == UBLK_IO_OP_WRITE_ZEROES) {
            memset(io_buf, 0, (bytes > BTL_UBLK_MAX_IO) ? BTL_UBLK_MAX_IO : bytes);
            size_t rem = bytes;
            uint64_t cur = byte_off;
            int brc = 0;
            while (rem > 0) {
                size_t step = (rem > BTL_UBLK_MAX_IO) ? BTL_UBLK_MAX_IO : rem;
                brc = btl_write(p->eng, cur, io_buf, step, btl_fl);
                if (brc < 0) break;
                cur += step;
                rem -= step;
            }
            io_res = brc;
        } else {
            io_res = -EOPNOTSUPP;
        }

        pthread_mutex_lock(&p->c_mu);
        uint32_t ci = p->cq_tail++ % (BTL_UBLK_QD * 2U);
        p->comp_q[ci].tag = tag;
        p->comp_q[ci].res = io_res;
        pthread_mutex_unlock(&p->c_mu);

        uint64_t one = 1ULL;
        ssize_t w = write(p->ev_fd, &one, sizeof(one));
        (void)w;
    }
    return NULL;
}

static volatile sig_atomic_t g_stop_flag = 0;
static void on_sigterm(int sig) {
    (void)sig;
    g_stop_flag = 1;
}

static int ublk_ctrl_cmd(int ctrl_fd, uint32_t cmd_op, struct ublksrv_ctrl_cmd *ccmd) {
    struct io_uring ring;
    int rc = io_uring_queue_init(4, &ring, IORING_SETUP_SQE128);
    if (rc < 0) return rc;

    struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
    io_uring_prep_nop(sqe);
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = ctrl_fd;
    sqe->cmd_op = cmd_op;
    memset(sqe->cmd, 0, 80);
    memcpy(sqe->cmd, ccmd, sizeof(*ccmd));

    rc = io_uring_submit(&ring);
    if (rc < 0) {
        io_uring_queue_exit(&ring);
        return rc;
    }
    struct io_uring_cqe *cqe = NULL;
    rc = io_uring_wait_cqe(&ring, &cqe);
    if (rc == 0 && cqe) {
        rc = cqe->res;
        io_uring_cqe_seen(&ring, cqe);
    }
    io_uring_queue_exit(&ring);
    return rc;
}

static void prep_ublk_io_cmd(struct io_uring_sqe *sqe, int char_fd, uint32_t cmd_op,
                             uint16_t tag, int32_t res) {
    io_uring_prep_nop(sqe);
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = char_fd;
    sqe->cmd_op = cmd_op;
    sqe->user_data = tag;
    struct ublksrv_io_cmd ioc = {
        .q_id = 0,
        .tag = tag,
        .result = res,
        .addr = 0,
    };
    memset(sqe->cmd, 0, 80);
    memcpy(sqe->cmd, &ioc, sizeof(ioc));
}

typedef struct {
    int      ctrl_fd;
    uint32_t dev_id;
    pid_t    srv_pid;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool     io_ready;
    int      start_rc;
} start_sync_t;

static void *starter_thread_fn(void *arg) {
    start_sync_t *ss = (start_sync_t *)arg;
    pthread_mutex_lock(&ss->mu);
    while (!ss->io_ready) {
        pthread_cond_wait(&ss->cv, &ss->mu);
    }
    pthread_mutex_unlock(&ss->mu);

    struct ublksrv_ctrl_cmd ccmd;
    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = ss->dev_id;
    ccmd.queue_id = 0xffff;
    ccmd.data[0] = (uint64_t)ss->srv_pid;
    ss->start_rc = ublk_ctrl_cmd(ss->ctrl_fd, UBLK_U_CMD_START_DEV, &ccmd);
    return NULL;
}

static int do_stop_dev(int dev_id) {
    int ctrl_fd = open("/dev/ublk-control", O_RDWR);
    if (ctrl_fd < 0) {
        perror("open /dev/ublk-control");
        return 1;
    }
    struct ublksrv_ctrl_cmd ccmd;
    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = 0xffff;
    ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_STOP_DEV, &ccmd);

    /* Give daemon up to 5s to flush checkpoint and stats JSON before DEL_DEV returns */
    for (int i = 0; i < 50; i++) {
        char cpath[64];
        snprintf(cpath, sizeof(cpath), "/tmp/hc620_btl_%d.pid", dev_id);
        FILE *pf = fopen(cpath, "r");
        if (!pf) break;
        int pid = 0;
        if (fscanf(pf, "%d", &pid) == 1 && pid > 0) {
            if (kill(pid, 0) != 0) { fclose(pf); unlink(cpath); break; }
        }
        fclose(pf);
        usleep(100000);
    }

    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = 0xffff;
    ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_DEL_DEV, &ccmd);
    close(ctrl_fd);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage:\n"
        "  %s start --hdd <zbc-dev> [--dev-id 0] [--optane <nvme-dev|none>] [--optane-off-mib 16]\n"
        "           [--optane-mib 64] [--optane-wr-cap-mibs 0] [--format] [--daemon]\n"
        "           [--stats-out <path.json>] [--trace-bin <path.bin>] [--discard-4k]\n"
        "           [--write-through] [--no-larc] [--no-phaseskip] [--no-radial-tier] [--no-seq-bypass]\n"
        "  %s stop  [--dev-id 0]\n", prog, prog);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 1; }
    const char *sub = argv[1];
    int dev_id = 0;

    if (strcmp(sub, "stop") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--dev-id") == 0 && i + 1 < argc) dev_id = atoi(argv[++i]);
        }
        return do_stop_dev(dev_id);
    }
    if (strcmp(sub, "start") != 0) { usage(argv[0]); return 1; }

    const char *hdd_path = NULL;
    const char *opt_path = "none";
    const char *stats_out = NULL;
    const char *trace_out = NULL;
    uint64_t opt_off_mib = 16;
    double opt_mib = 0.0;
    double opt_wr_cap = 0.0;
    bool format_fresh = false;
    bool daemonize = false;
    bool discard_4k = false;
    btl_config_t cfg;
    btl_default_config(&cfg);

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--dev-id") == 0 && i + 1 < argc) dev_id = atoi(argv[++i]);
        else if (strcmp(argv[i], "--hdd") == 0 && i + 1 < argc) hdd_path = argv[++i];
        else if (strcmp(argv[i], "--optane") == 0 && i + 1 < argc) opt_path = argv[++i];
        else if (strcmp(argv[i], "--optane-off-mib") == 0 && i + 1 < argc) opt_off_mib = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--optane-mib") == 0 && i + 1 < argc) opt_mib = atof(argv[++i]);
        else if (strcmp(argv[i], "--optane-wr-cap-mibs") == 0 && i + 1 < argc) opt_wr_cap = atof(argv[++i]);
        else if (strcmp(argv[i], "--stats-out") == 0 && i + 1 < argc) stats_out = argv[++i];
        else if (strcmp(argv[i], "--trace-bin") == 0 && i + 1 < argc) trace_out = argv[++i];
        else if (strcmp(argv[i], "--discard-4k") == 0) discard_4k = true;
        else if (strcmp(argv[i], "--format") == 0) format_fresh = true;
        else if (strcmp(argv[i], "--daemon") == 0) daemonize = true;
        else if (strcmp(argv[i], "--write-through") == 0) cfg.optane_write_through = true;
        else if (strcmp(argv[i], "--no-larc") == 0) cfg.enable_larc_ghost = false;
        else if (strcmp(argv[i], "--no-phaseskip") == 0) cfg.enable_pmr_phaseskip = false;
        else if (strcmp(argv[i], "--no-radial-tier") == 0) cfg.enable_radial_tiering = false;
        else if (strcmp(argv[i], "--no-seq-bypass") == 0) cfg.enable_seq_bypass = false;
        else { fprintf(stderr, "Unknown arg: %s\n", argv[i]); return 1; }
    }

    if (!hdd_path) { usage(argv[0]); return 1; }
    uint64_t opt_bytes = (uint64_t)(opt_mib * 1048576.0) & ~4095ULL;
    if (strcmp(opt_path, "none") == 0 || opt_bytes == 0) {
        cfg.enable_optane = false;
        opt_bytes = 0;
    }

    int ready_pipe[2] = {-1, -1};
    if (daemonize) {
        if (pipe(ready_pipe) < 0) { perror("pipe"); return 1; }
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid > 0) {
            close(ready_pipe[1]);
            char st = 0;
            ssize_t n = read(ready_pipe[0], &st, 1);
            close(ready_pipe[0]);
            if (n == 1 && st == 'K') return 0;
            fprintf(stderr, "hc620_btl daemon failed to start\n");
            return 1;
        }
        close(ready_pipe[0]);
        setsid();
    }

    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);

    btl_backend_t *be = btl_backend_posix_create(hdd_path, opt_path,
                                                 opt_off_mib * 1048576ULL,
                                                 opt_bytes, opt_wr_cap);
    if (!be) return 1;

    btl_engine_t *eng = btl_create(be, &cfg, format_fresh);
    if (!eng) {
        fprintf(stderr, "btl_create failed\n");
        be->destroy(be);
        return 1;
    }

    int ctrl_fd = open("/dev/ublk-control", O_RDWR);
    if (ctrl_fd < 0) {
        perror("open /dev/ublk-control (did you modprobe ublk_drv?)");
        btl_destroy(eng, false);
        be->destroy(be);
        return 1;
    }

    /* Clean up any stale device with same dev_id */
    {
        struct ublksrv_ctrl_cmd dcmd = { .dev_id = (uint32_t)dev_id, .queue_id = 0xffff };
        ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_STOP_DEV, &dcmd);
        ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_DEL_DEV, &dcmd);
    }

    struct ublksrv_ctrl_dev_info dinfo;
    memset(&dinfo, 0, sizeof(dinfo));
    dinfo.nr_hw_queues = 1;
    dinfo.queue_depth = BTL_UBLK_QD;
    dinfo.max_io_buf_bytes = BTL_UBLK_MAX_IO;
    dinfo.dev_id = (uint32_t)dev_id;
    dinfo.ublksrv_pid = getpid();
    dinfo.flags = UBLK_F_USER_COPY | UBLK_F_CMD_IOCTL_ENCODE;

    struct ublksrv_ctrl_cmd ccmd;
    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = 0xffff;
    ccmd.addr = (uint64_t)(uintptr_t)&dinfo;
    ccmd.len = sizeof(dinfo);

    int rc = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_ADD_DEV, &ccmd);
    if (rc < 0) {
        fprintf(stderr, "UBLK_U_CMD_ADD_DEV failed: %d (%s)\n", rc, strerror(-rc));
        close(ctrl_fd);
        btl_destroy(eng, false);
        be->destroy(be);
        return 1;
    }

    struct ublk_params params;
    memset(&params, 0, sizeof(params));
    params.len = sizeof(params);
    params.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_DISCARD;
    params.basic.attrs = UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA;
    params.basic.logical_bs_shift = 12;
    params.basic.physical_bs_shift = 12;
    params.basic.io_opt_shift = 21; /* 2 MiB superpage optimal IO */
    params.basic.io_min_shift = 12;
    params.basic.max_sectors = BTL_UBLK_MAX_IO >> 9;
    params.basic.dev_sectors = btl_exported_bytes(eng) >> 9;
    params.discard.discard_granularity = discard_4k ? BTL_BLK_BYTES : BTL_SP_BYTES;
    params.discard.max_discard_sectors = BTL_ZONE_BYTES >> 9;
    params.discard.max_write_zeroes_sectors = BTL_UBLK_MAX_IO >> 9;
    params.discard.max_discard_segments = 1;

    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = dinfo.dev_id;
    ccmd.queue_id = 0xffff;
    ccmd.addr = (uint64_t)(uintptr_t)&params;
    ccmd.len = sizeof(params);
    rc = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_SET_PARAMS, &ccmd);
    if (rc < 0) {
        fprintf(stderr, "UBLK_U_CMD_SET_PARAMS failed: %d (%s)\n", rc, strerror(-rc));
        ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_DEL_DEV, &ccmd);
        close(ctrl_fd);
        btl_destroy(eng, false);
        be->destroy(be);
        return 1;
    }

    char char_path[64];
    snprintf(char_path, sizeof(char_path), "/dev/ublkc%u", dinfo.dev_id);
    int char_fd = open(char_path, O_RDWR);
    if (char_fd < 0) {
        perror("open /dev/ublkcN");
        close(ctrl_fd);
        return 1;
    }

    size_t cmd_buf_sz = ((size_t)BTL_UBLK_QD * sizeof(struct ublksrv_io_desc) + 4095ULL) & ~4095ULL;
    struct ublksrv_io_desc *iods = mmap(NULL, cmd_buf_sz, PROT_READ, MAP_SHARED | MAP_POPULATE,
                                        char_fd, UBLKSRV_CMD_BUF_OFFSET);
    if (iods == MAP_FAILED) {
        perror("mmap ublk cmd_buf");
        close(char_fd);
        close(ctrl_fd);
        return 1;
    }

    struct io_uring io_ring;
    rc = io_uring_queue_init(BTL_UBLK_QD * 4U, &io_ring, IORING_SETUP_SQE128);
    if (rc < 0) {
        fprintf(stderr, "io_uring_queue_init failed: %d\n", rc);
        return 1;
    }

    int ev_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ev_fd < 0) { perror("eventfd"); return 1; }
    uint64_t ev_val = 0;

    ublk_pool_t pool;
    memset(&pool, 0, sizeof(pool));
    pool.char_fd = char_fd;
    pool.ev_fd = ev_fd;
    pool.eng = eng;
    pool.iods = iods;
    pthread_mutex_init(&pool.q_mu, NULL);
    pthread_cond_init(&pool.q_cv, NULL);
    pthread_mutex_init(&pool.c_mu, NULL);
    for (uint16_t t = 0; t < BTL_UBLK_QD; t++) {
        if (posix_memalign(&pool.tag_bufs[t], 4096, BTL_UBLK_MAX_IO) != 0) return 1;
        memset(pool.tag_bufs[t], 0, 4096);
    }

    pthread_t workers[BTL_NR_WORKERS];
    for (uint32_t w = 0; w < BTL_NR_WORKERS; w++) {
        pthread_create(&workers[w], NULL, btl_worker_fn, &pool);
    }

    for (uint16_t tag = 0; tag < BTL_UBLK_QD; tag++) {
        struct io_uring_sqe *sqe = io_uring_get_sqe(&io_ring);
        prep_ublk_io_cmd(sqe, char_fd, UBLK_U_IO_FETCH_REQ, tag, 0);
    }
    {
        struct io_uring_sqe *esqe = io_uring_get_sqe(&io_ring);
        io_uring_prep_read(esqe, ev_fd, &ev_val, sizeof(ev_val), 0);
        esqe->user_data = BTL_EVFD_UDATA;
    }
    io_uring_submit(&io_ring);

    start_sync_t ss = {
        .ctrl_fd = ctrl_fd,
        .dev_id = dinfo.dev_id,
        .srv_pid = getpid(),
        .mu = PTHREAD_MUTEX_INITIALIZER,
        .cv = PTHREAD_COND_INITIALIZER,
        .io_ready = true,
        .start_rc = 1,
    };
    pthread_t starter_th;
    pthread_create(&starter_th, NULL, starter_thread_fn, &ss);

    char pid_path[64];
    snprintf(pid_path, sizeof(pid_path), "/tmp/hc620_btl_%u.pid", dinfo.dev_id);
    {
        FILE *pf = fopen(pid_path, "w");
        if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
    }

    bool notified_parent = false;
    uint32_t active_tags = BTL_UBLK_QD;
    uint32_t inflight_workers = 0;
    bool ev_armed = true;
    struct __kernel_timespec idle_ts = { .tv_sec = 0, .tv_nsec = 15000000L }; /* 15 ms idle gate */
    btl_trace_ev_t *trace_buf = trace_out ? calloc(BTL_MAX_TRACE_EVS, sizeof(btl_trace_ev_t)) : NULL;
    uint32_t trace_cnt = 0;

    while (active_tags > 0 || inflight_workers > 0) {
        if (!notified_parent && ss.start_rc <= 0) {
            notified_parent = true;
            if (ss.start_rc < 0) {
                fprintf(stderr, "UBLK_U_CMD_START_DEV failed: %d (%s)\n",
                        ss.start_rc, strerror(-ss.start_rc));
                if (daemonize && ready_pipe[1] >= 0) {
                    char errc = 'E';
                    ssize_t w = write(ready_pipe[1], &errc, 1);
                    (void)w;
                    close(ready_pipe[1]);
                    ready_pipe[1] = -1;
                }
                break;
            }
            if (daemonize) {
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) {
                    dup2(dn, STDIN_FILENO);
                    dup2(dn, STDOUT_FILENO);
                    dup2(dn, STDERR_FILENO);
                    if (dn > 2) close(dn);
                }
                if (ready_pipe[1] >= 0) {
                    char ok = 'K';
                    ssize_t w = write(ready_pipe[1], &ok, 1);
                    (void)w;
                    close(ready_pipe[1]);
                    ready_pipe[1] = -1;
                }
            }
        }
        if (g_stop_flag) {
            struct ublksrv_ctrl_cmd sc = { .dev_id = dinfo.dev_id, .queue_id = 0xffff };
            ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_STOP_DEV, &sc);
            g_stop_flag = 0;
        }

        struct io_uring_cqe *cqe = NULL;
        rc = io_uring_wait_cqe_timeout(&io_ring, &cqe, &idle_ts);
        if (rc == -ETIME) {
            if (inflight_workers == 0) {
                btl_background_step(eng, 1U);
            }
            continue;
        }
        if (rc < 0) {
            if (rc == -EINTR) continue;
            break;
        }

        unsigned head = 0, nr_seen = 0;
        bool need_submit = false;
        bool dispatched_work = false;

        io_uring_for_each_cqe(&io_ring, head, cqe) {
            nr_seen++;
            if (cqe->user_data == BTL_EVFD_UDATA) {
                ev_armed = false;
                continue;
            }
            uint16_t tag = (uint16_t)cqe->user_data;
            int32_t cqe_res = cqe->res;
            if (cqe_res == UBLK_IO_RES_ABORT || cqe_res == -ENODEV || cqe_res < 0) {
                if (active_tags > 0) active_tags--;
                continue;
            }
            if (trace_buf && trace_cnt < BTL_MAX_TRACE_EVS) {
                const struct ublksrv_io_desc *td = &iods[tag];
                uint32_t raw_fl = td->op_flags;
                uint8_t tfl = 0;
                if (raw_fl & UBLK_IO_F_FUA)  tfl |= 1U;
                if (raw_fl & UBLK_IO_F_META) tfl |= 2U;
                trace_buf[trace_cnt++] = (btl_trace_ev_t){
                    .t_ns = trace_mono_ns(),
                    .lba4k = (uint32_t)(td->start_sector >> 3),
                    .blks4k = (uint32_t)((td->nr_sectors + 7U) >> 3),
                    .sp_exc_cnt = btl_peek_sp_exc_count(eng, td->start_sector << 9),
                    .qd = (uint16_t)(inflight_workers + 1U),
                    .op = ublksrv_get_op(td),
                    .flags = tfl,
                    .pad = 0,
                };
            }
            pthread_mutex_lock(&pool.q_mu);
            pool.work_q[pool.wq_tail++ % (BTL_UBLK_QD * 2U)] = tag;
            inflight_workers++;
            dispatched_work = true;
            pthread_mutex_unlock(&pool.q_mu);
        }
        io_uring_cq_advance(&io_ring, nr_seen);
        if (dispatched_work) {
            pthread_cond_broadcast(&pool.q_cv);
        }

        /* Drain all completed worker items and submit COMMIT_AND_FETCH_REQ */
        pthread_mutex_lock(&pool.c_mu);
        while (pool.cq_head != pool.cq_tail) {
            uint32_t ci = pool.cq_head++ % (BTL_UBLK_QD * 2U);
            uint16_t ctag = pool.comp_q[ci].tag;
            int32_t cres = pool.comp_q[ci].res;
            if (inflight_workers > 0) inflight_workers--;
            struct io_uring_sqe *sqe = io_uring_get_sqe(&io_ring);
            prep_ublk_io_cmd(sqe, char_fd, UBLK_U_IO_COMMIT_AND_FETCH_REQ, ctag, cres);
            need_submit = true;
        }
        pthread_mutex_unlock(&pool.c_mu);

        if (!ev_armed && active_tags > 0) {
            /* Drain any residual eventfd counter */
            uint64_t tmp_v = 0;
            while (read(ev_fd, &tmp_v, sizeof(tmp_v)) > 0) {}
            struct io_uring_sqe *esqe = io_uring_get_sqe(&io_ring);
            io_uring_prep_read(esqe, ev_fd, &ev_val, sizeof(ev_val), 0);
            esqe->user_data = BTL_EVFD_UDATA;
            ev_armed = true;
            need_submit = true;
        }

        if (need_submit) {
            io_uring_submit(&io_ring);
        }
    }

    pthread_mutex_lock(&pool.q_mu);
    pool.shutdown = true;
    pthread_cond_broadcast(&pool.q_cv);
    pthread_mutex_unlock(&pool.q_mu);
    for (uint32_t w = 0; w < BTL_NR_WORKERS; w++) {
        pthread_join(workers[w], NULL);
    }
    pthread_join(starter_th, NULL);

    /* Persist clean checkpoint and optional JSON stats */
    btl_checkpoint(eng);
    if (stats_out) {
        btl_write_stats_json(eng, stats_out);
    }
    if (trace_out && trace_buf) {
        FILE *tf = fopen(trace_out, "wb");
        if (tf) {
            fwrite(trace_buf, sizeof(btl_trace_ev_t), trace_cnt, tf);
            fclose(tf);
        }
    }
    free(trace_buf);

    btl_destroy(eng, false);
    be->destroy(be);
    for (uint16_t t = 0; t < BTL_UBLK_QD; t++) free(pool.tag_bufs[t]);
    pthread_mutex_destroy(&pool.q_mu);
    pthread_cond_destroy(&pool.q_cv);
    pthread_mutex_destroy(&pool.c_mu);
    close(ev_fd);
    munmap(iods, cmd_buf_sz);
    io_uring_queue_exit(&io_ring);
    close(char_fd);
    close(ctrl_fd);
    unlink(pid_path);
    return 0;
}

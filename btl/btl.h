/*
 * HC620-BTL v2 ("SpindleTier"): Workload-Driven Three-Tier Block Translation Layer
 * for Host-Managed ZBC SMR HDDs (with Optional 0.1% Intel Optane NVMe Cache
 * AND Standalone No-Optane PMR+SMR Operation).
 *
 * Tiers:
 *   T0 (Optional): Intel Optane NVMe (e.g., 14 GiB M10 on 14 TB HDD = 0.1%)
 *                  Lock-dropped Group-Commit WAL + contiguous dirty extent staging
 *                  + zero-write dirty->clean promotion + REQ_META first-touch pin
 *                  + Orthus congestion-gated LARC/S3-FIFO cache + 16-stream scan bypass.
 *   T1 (Native):   HC620 CONV PMR Zones (u_PMR ~ 0.673, 1% of disk)
 *                  Dual A/B checkpoints + coprime +648 KiB multi-slot Group-FUA journal
 *                  + log-sequential PMR staging heap (256 KiB batched T0->T1 drains).
 *   T2 (Native):   HC620 SWR SMR Zones (99% of disk, 256 MiB/zone)
 *                  Receives ONLY whole 2 MiB superpages (immune to K=2 <512K ABAB cliff):
 *                    - 16-way out-of-order superpage coalescer -> Outer Diameter (OD)
 *                    - Lock-dropped preemptible 2 MiB folds    -> PMR-Colocated SMR
 *                  With 4 KiB L2_LOC_ZERO fine-grained TRIM & span-coalesced base reads.
 */
#ifndef HC620_BTL_H
#define HC620_BTL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BTL_BLK_SHIFT       12U
#define BTL_BLK_BYTES       4096U
#define BTL_SEC_PER_BLK     8U
#define BTL_SP_BLKS         512U                    /* 2 MiB superpage = 512 x 4 KiB */
#define BTL_SP_BYTES        (BTL_SP_BLKS * BTL_BLK_BYTES)
#define BTL_ZONE_BYTES      (256ULL * 1024ULL * 1024ULL)
#define BTL_ZONE_BLKS       65536U                  /* 256 MiB = 65,536 x 4 KiB */
#define BTL_SPS_PER_ZONE    128U                    /* 256 MiB = 128 x 2 MiB superpages */

/* Request flags */
#define BTL_REQ_FUA         (1U << 0)
#define BTL_REQ_META        (1U << 1)

/* L1 2 MiB Superpage Descriptor (8 bytes -> 47.9 MiB for 13.17 TB exported!) */
#define BTL_L1_UNMAPPED     0U
#define BTL_SP_FLAG_ZERO    (1U << 0)
#define BTL_SP_FLAG_DEFRAG  (1U << 1)               /* Priority read-defrag candidate */

typedef struct {
    uint32_t phys_sp;       /* 0 = unmapped; otherwise 1 + smr_sp_idx */
    uint16_t exc_count;     /* Live 4 KiB exceptions (incl. L2_LOC_ZERO) overlaying this SP */
    uint8_t  flags;
    uint8_t  heat;          /* Write/fragmented-read temperature (0..255) */
} btl_l1_entry_t;

/* Pluggable Backend Interface (POSIX Block/ZBC Devices OR In-Process libhddsim) */
typedef struct btl_backend btl_backend_t;

typedef struct {
    uint32_t nr_zones;
    uint32_t nr_pmr_zones;
    uint64_t optane_bytes;      /* 0 when running in No-Optane standalone mode */
    bool     has_data_store;    /* false only in metadata-only 14TB scale simulation */
    bool     thread_safe_reads; /* true on POSIX pread/pwrite backends for parallel I/O */
} btl_backend_geom_t;

struct btl_backend {
    void *priv;
    btl_backend_geom_t geom;

    int (*hdd_read)(btl_backend_t *be, uint64_t byte_off, void *buf, size_t len);
    int (*hdd_write)(btl_backend_t *be, uint64_t byte_off, const void *buf, size_t len, bool fua);
    int (*hdd_flush)(btl_backend_t *be);
    int (*hdd_reset_zone)(btl_backend_t *be, uint32_t zone_idx);
    int (*hdd_report_wp)(btl_backend_t *be, uint32_t zone_idx, uint64_t *out_wp_bytes);

    int (*opt_read)(btl_backend_t *be, uint64_t byte_off, void *buf, size_t len);
    int (*opt_write)(btl_backend_t *be, uint64_t byte_off, const void *buf, size_t len, bool fua);
    int (*opt_flush)(btl_backend_t *be);

    uint64_t (*now_ns)(btl_backend_t *be);
    bool (*opt_is_congested)(btl_backend_t *be);
    void (*destroy)(btl_backend_t *be);
};

/* Configuration Knobs */
typedef struct {
    bool     enable_optane;             /* Use T0 if backend has optane_bytes > 0 */
    bool     enable_seq_bypass;         /* Bypass T0/T1 via 2 MiB superpage coalescers */
    bool     enable_larc_ghost;         /* Second-hit LARC ghost filter + S3-FIFO on T0 */
    bool     enable_meta_pin;           /* First-touch admit BTL_REQ_META into T0 */
    bool     enable_seq_read_bypass;    /* Skip T0 admission on sequential scan reads */
    bool     enable_pmr_phaseskip;      /* +648 KiB rotational phase-skip on standalone PMR FUA */
    bool     enable_radial_tiering;     /* Direct streams -> OD; folds -> PMR-colocated SMR */
    bool     optane_write_through;      /* Baseline ablation: write-through LRU cache instead of WB */

    /* HC620-BTL v2 Workload-Driven Redesign Knobs (true by default; false in --v1-compat) */
    bool     enable_sp_coalesce_v2;     /* 16-way out-of-order >=64K SP coalescer + deferred active fold */
    bool     enable_span_read_patch;    /* Contiguous SMR span read + in-RAM L2/T0 overlay patching */
    bool     enable_fine_trim_4k;       /* 4 KiB DISCARD/TRIM with zero-storage L2_LOC_ZERO tombstones */
    bool     enable_group_commit;       /* Lock-dropped Optane WAL & PMR multi-slot Group-FUA batching */
    bool     enable_batch_drain_v2;     /* Contiguous extent writes + 256K T0->T1 drain + Orthus gate + 16-way scan */

    uint32_t pmr_coloc_smr_zone;        /* 0 = auto (~74% stroke, matching u_PMR = 0.673) */
    uint32_t reserve_smr_zones;         /* 0 = auto (~5% min 6 zones) */
    uint32_t fold_exc_thresh;           /* Fold superpage when exc_count >= thresh (default 128) */
    uint32_t max_l2_exceptions;         /* Max 4K exceptions before background fold (0 = auto) */
} btl_config_t;

/* Detailed Telemetry Counters */
typedef struct {
    uint64_t host_read_ops;
    uint64_t host_write_ops;
    uint64_t host_fua_ops;
    uint64_t host_flush_ops;
    uint64_t host_discard_ops;
    uint64_t host_read_bytes;
    uint64_t host_write_bytes;

    uint64_t l1_direct_read_blks;
    uint64_t l1_unmapped_zero_blks;
    uint64_t t0_dirty_hit_blks;
    uint64_t t0_clean_hit_blks;
    uint64_t t1_exc_hit_blks;
    uint64_t hdd_smr_read_blks;

    uint64_t seq_bypass_superpages;     /* 2 MiB superpages streamed directly to OD SMR */
    uint64_t t0_wal_fua_writes;
    uint64_t t0_dirty_coalesced_blks;   /* Hot overwrites absorbed in T0 without HDD I/O */
    uint64_t t0_read_admit_blks;
    uint64_t t0_meta_pin_admit_blks;
    uint64_t t0_seq_read_bypassed_blks;
    uint64_t t0_to_t1_drained_blks;

    uint64_t t1_fua_journal_writes;
    uint64_t t1_heap_writes;

    uint64_t folds_completed;
    uint64_t smr_zones_reset_free;      /* WA=0 instant zone resets */
    uint64_t smr_gc_compactions;
    uint64_t smr_od_superpages;
    uint64_t smr_coloc_superpages;

    /* v2 Redesign Telemetry */
    uint64_t trim_sub2m_freed_blks;     /* Zombie T0/T1 blocks freed by <2 MiB TRIM */
    uint64_t span_coalesced_reads;      /* Fragmented multi-block reads served in 1 SMR span */
    uint64_t group_commit_saves;        /* FUA/FLUSH sync I/Os coalesced via group commit */
    uint64_t batch_pmr_drains;          /* 256 KiB sequential PMR drain batches */
    uint64_t orthus_bypass_fills;       /* Speculative cache fills skipped under M10 write congestion */

    uint64_t hdd_bytes_written;
    uint64_t hdd_bytes_read;
    uint64_t optane_bytes_written;
    uint64_t optane_bytes_read;

    size_t   dram_l1_bytes;
    size_t   dram_rev_bytes;
    size_t   dram_l2_bytes;
    size_t   dram_total_index_bytes;
} btl_stats_t;

typedef struct btl_engine btl_engine_t;

void btl_default_config(btl_config_t *cfg);
void btl_config_set_v1(btl_config_t *cfg);

/* Backends */
btl_backend_t *btl_backend_posix_create(const char *hdd_path,
                                        const char *optane_path,
                                        uint64_t optane_offset_bytes,
                                        uint64_t optane_cap_bytes,
                                        double optane_wr_cap_mib_s);

/* Forward declare hds_disk for in-process simulation backend */
struct hds_disk;
btl_backend_t *btl_backend_sim_create(uint32_t nr_zones,
                                      uint32_t nr_pmr_zones,
                                      bool head_profile,
                                      uint64_t optane_bytes,
                                      bool optane_m10_profile,
                                      bool allocate_data_ram);
struct hds_disk *btl_backend_sim_get_hds(btl_backend_t *be);
uint64_t         btl_backend_sim_elapsed_ns(btl_backend_t *be);
void             btl_backend_sim_reset_epoch(btl_backend_t *be);
void             btl_backend_sim_cut_power(btl_backend_t *be); /* Drops volatile un-flushed state */

/* Engine Lifecycle & Operations */
btl_engine_t *btl_create(btl_backend_t *be, const btl_config_t *cfg, bool format_fresh);
void          btl_destroy(btl_engine_t *e, bool clean_checkpoint);

uint64_t btl_exported_bytes(const btl_engine_t *e);
uint32_t btl_exported_blocks4k(const btl_engine_t *e);
uint16_t btl_peek_sp_exc_count(const btl_engine_t *e, uint64_t byte_off);

int btl_read(btl_engine_t *e, uint64_t byte_off, void *buf, size_t len, uint32_t flags);
int btl_write(btl_engine_t *e, uint64_t byte_off, const void *buf, size_t len, uint32_t flags);
int btl_flush(btl_engine_t *e);
int btl_discard(btl_engine_t *e, uint64_t byte_off, size_t len);
int btl_checkpoint(btl_engine_t *e);
int btl_background_step(btl_engine_t *e, uint32_t max_superpages);

void btl_get_stats(const btl_engine_t *e, btl_stats_t *out);
void btl_reset_stats(btl_engine_t *e);
int  btl_write_stats_json(const btl_engine_t *e, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* HC620_BTL_H */

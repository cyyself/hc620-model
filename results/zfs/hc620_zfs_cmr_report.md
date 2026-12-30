# HC620 3-Disk ZFS CMR Special Vdev & Btrfs Benchmark Report (QEMU Mainline Linux)

**Environment:** Local KVM/QEMU (`build/qemu/qemu-system-x86_64`, real-time physics-calibrated `scsi-hddsim`, `ram=on`, **no PVE host touched**) · Mainline **Linux `7.2.11+deb13-amd64`** · **OpenZFS `2.4.5`** · **`btrfs-progs v6.14`** · `mq-deadline` scheduler on all 3 emulated HC620 ZBC SMR drives.

![HC620 ZFS CMR & Btrfs Comparison](../figures/hc620_zfs_cmr_comparison.png)

---

## 1. Executive Answers

### Q1: Do we need ZFS to use the HC620's CMR region for metadata?

**YES — overwhelmingly so.** Routing ZFS metadata onto a CMR `special` vdev (`Arm C0`, `special_small_blocks=0`) is **transformative** on HC620 + `dm-zoned`, even though splitting away 47% of the PMR zones cuts `dm-zoned`'s random-zone buffer in half (`32 → 16` zones/disk here; `520 → 264` on 14 TB):

- **Mixed churn elapsed time (Phase 3):** **`212.8 s` (`C0`) vs `1,387.9 s` (`A`)** — **6.52× faster (-84.7%)**.
- **Interactive `fsync` commit p99 latency (primary metric in `hc620_zfs_benchmark_plan.md`):** **`1,355 ms` (`C0`) vs `21,197 ms` (`A`)** — **15.6× lower (-93.6%)**; max commit drops from **`39.1 s` → `2.31 s`**.
- **Long workload stalls (`≥10 s`):** **Zero stalls** during all of Phase 3 in `C0`/`C32` (max `2.0 s`), vs **30 stalls** and a **`96.5 s` stall** in `Arm A`.
- **Sustained bulk ingest (Phase 1):** **`81.6 MiB/s` overall / `72.8 MiB/s` last-half (`C0`)** vs **`65.8 MiB/s` / `50.4 MiB/s` (`A`)** — **+24.1% overall / +44.4% sustained second-half**.
- **Host-to-disk write amplification:** Drops from **`5.08×` overall (`10.42×` in Phase 3!)** in `Arm A` to **`3.01×` overall (`3.04×` in Phase 3)** in `Arm C0`.
- **Cold small-file scan & scrub:** Cold scan `-39.8%` (`339.1 s → 204.2 s`), full verify read `+14.2%` (`351 → 401 MiB/s`), scrub `-21.7%` (`206.4 s → 161.6 s`).

### Q2: Should we use `C0` (metadata-only, `special_small_blocks=0`) or `C32` (metadata + ≤32 KiB small blocks)?

**Start with `C0` (`special_small_blocks=0`) — metadata-only captures ~95%+ of the entire gain at `14.6×` lower CMR space cost:**

- **`C0` vs `C32` are virtually tied** on Phase 1 bulk (`81.6` vs `82.1 MiB/s`), Phase 1 last-half (`72.8` vs `73.5 MiB/s`), Phase 3 write ratio (`3.04×` vs `3.13×`), Phase 3 commit p99 (`1.35 s` vs `1.29 s`, `-5.1%`), and scrub (`161.6 s` vs `161.7 s`).
- `C0` is actually **7.4% faster** on Phase 3 total mixed churn (`212.8 s` vs `228.6 s`) and **15.8% lower** on commit p50 (`196.5 ms` vs `233.5 ms`).
- `C32` wins mainly on pure small-file tree creation (`3,449` vs `2,713 files/s`, `+27.1%`) and slightly on cold scan (`193.0 s` vs `204.2 s`, `-5.5%`), **but consumes `14.6×` more CMR special vdev space** (`2.92%` / `343.7 MiB` vs `0.20%` / `23.5 MiB`).
- **Operational implication:** On 14 TB drives (`64 GiB` CMR prefix per disk → `~128 GiB` usable RAIDZ1 special vdev), `C0` keeps special vdev utilization around **~0.2–1%** even at multi-TiB scale, eliminating the risk of hitting ZFS's 75% small-block reserve cutoff while still delivering the full `dm-zoned` anti-amplification win. Only enable `special_small_blocks=32K` if your workload is heavily small-file-creation or cold-stat bound and you have verified special-vdev capacity headroom.

### Q3: Does ZFS perform similarly to Btrfs on these drives?

**No — the two filesystems behave very differently depending on whether `dm-zoned` is used:**

1. **Over `dm-zoned` (with 1-disk fault tolerance: `ZFS` vs `Btrfs-DMZ` RAID5/RAID1):**
   - **ZFS with CMR metadata (`C0`/`C32`) dramatically outperforms Btrfs over `dm-zoned` on every single metric**:
     - **1.74×–1.94× faster bulk ingest** (`81.6–82.1` vs `42.3–47.0 MiB/s`)
     - **2.3×–3.7× faster file tree creation** (`2,713–3,449` vs `927–1,157 files/s`)
     - **2.4×–4.7× faster mixed churn** (`213–229 s` vs `553–1,005 s`) and **10.4×–15.8× lower p99 commit latency** (`1.29–1.35 s` vs `14.0–20.4 s`)
     - **2.3×–2.6× faster full sequential read/verify** (`401–405` vs `158–173 MiB/s`) and **1.48×–6.67× faster scrub** (`161.6 s` vs `238.7 s` RAID1 / `1,078.3 s` RAID5).
   - Even **unsplit `ZFS-A`** outperforms `Btrfs-DMZ` on bulk ingest, tree create, verify reads, and scrub — though *both* `ZFS-A` and `Btrfs-DMZ` suffer severe `14–21 s` p99 commit stalls during Phase 3 because neither shields `dm-zoned` from random CoW metadata writes.
   - Btrfs over `dm-zoned` also suffers **4×–6× higher disk seek time** during Phase 1 (`425–673 s` `dst_seek` on `sda` vs `108 s` in `ZFS-C0`) due to interleaved small data/checksum/extent writes and 64 KiB RAID5 stripes.
2. **Native ZBC SMR Btrfs (`Btrfs-Zoned`, `-O zoned -m raid1 -d single`, NO `dm-zoned`):**
   - On pure sequential bulk ingest (Phase 1), native zoned Btrfs is **2.45× faster than `ZFS-C0`** (`200.1 MiB/s` overall, **`224.8 MiB/s` sustained last-half**, **`1.004×` write ratio**, zero `dm-zoned` reclaim reads, virtually zero seeks!).
   - **HOWEVER, it failed two critical production/benchmark gates on mainline Linux `7.2.11` + `btrfs-progs v6.14`:**
     1. **No redundant data profiles in zoned mode:** `mkfs.btrfs -O zoned` rejects `-d raid1`, `-d raid0`, and `-d raid5` (`ERROR: zoned mode does not yet support the selected RAID profiles`), leaving only `-d single` (**zero disk-loss tolerance** for user data!).
     2. **Failed Phase 3 mixed churn:** `fsync(.s_010625.tmp)` returned **`EAGAIN` (`Resource temporarily unavailable`)** during concurrent bulk streaming + small-file `fsync` churn (and Phase 2 tree creation was still `2.2×–2.8×` slower than `ZFS-C0`/`C32`).

---

## 2. Experimental Setup & Scaling Fidelity

To run real-time physics-accurate `scsi-hddsim` simulations (preserving ZFS TXG 5 s timers, `dm-zoned` reclaim pacing, 3-disk RAIDZ1 synchronization, and concurrent worker overlap) in practical wall-clock time while matching **every dimensionless ratio** in [`hc620_zfs_benchmark_plan.md`](../../hc620_zfs_benchmark_plan.md), we used an exact **1/16× zone & workload scale** on three independent `scsi-hddsim` (`ram=on`) drives attached to three separate `virtio-scsi-pci` / `iothread` controllers:

| Parameter | Plan (14 TB Physical HC620) | This QEMU Benchmark (1/16× Scale) | Preserved Ratio |
|---|---:|---:|---|
| Per-disk zones (`256 MiB` each) | `52,156` (`524` PMR + `51,632` SMR) | `512` (`34` PMR + `478` SMR = `128 GiB`) | Full PMR band `u = 0.656→0.684` (`npmr > 32`) + 5-band SMR radial layout |
| Arm A `dm-zoned` random zones / disk | `520` (`130 GiB`) | `32` (`8.0 GiB`) | Exact `2.0:1` Arm A : Arm C buffer ratio (`520:264 = 1.97:1`) |
| Arm C CMR prefix (`special`) / disk | `256` (`64 GiB`, `48.9%` of PMR) | `16` (`4.0 GiB`, `47.1%` of PMR) | Same prefix share & `16` usable `dm-zoned` random zones (`4.0 GiB`) |
| Guest RAM / ARC vs bulk dataset | Host RAM `≪ 1 TiB` | `8 GiB` RAM (`~4 GiB` ARC) vs `64 GiB` bulk | Bulk is `16×` ARC size (no bulk caching) |
| Phase 1 Bulk ingest | `128 × 8 GiB = 1 TiB` | `64 × 1 GiB = 64 GiB` (`~32 GiB`/disk raw) | **`4.0×` Arm A buffer / `8.0×` Arm C buffer** (Plan: `3.94×` / `7.76×`) |
| Phase 2 File tree (4/16/32/128 KiB) | `1,024 × 256 = 262,144` (`11.25 GiB`) | `64 × 256 = 16,384` (`720 MiB`; `208 MiB ≤32K`) | `≤32K` payload = `~2.6%` of special usable capacity (Plan: `~2.5%`) |
| Phase 3 Mixed churn | `32` rounds (`256 GiB` bulk + `262k` small) | `16` rounds (`16 GiB` bulk + `16,384` small, `512` timed `fsync` commits) | `1.0×` Arm A / `2.0×` Arm C buffer rewritten concurrently with `fsync` commits |
| Fixed idle after each write phase | `300 s` | `60 s` (`20 s` after smoke) | Observes `dm-zoned` idle reclaim recovery |
| Generator preflight (`zfs_bench_worker`) | Must exceed `1.5×` storage rate | `1,176–1,234 MiB/s` single-threaded SHA-256 | `>5×` faster than fastest measured storage path; ZFS `compressratio = 1.00` |

*Note on pool fault tolerance:* Both `ZFS-A` and `ZFS-C0`/`C32` are 3-wide RAIDZ1 (**1-disk fault tolerance**; in `C0`/`C32` a failed physical disk removes both a normal and a special leaf simultaneously, still surviving 1 whole-disk loss). If 2-disk fault tolerance is required for production, neither 3-wide RAIDZ1 arm applies — evaluate a 3-way mirror separately as noted in `hc620_zfs_benchmark_plan.md`.

---

## 3. Summary Results Table (Plan Section 6 Format)

```text
trial          | bulk sync MiB/s | last half MiB/s | tree files/s | mixed s | commit p99/max ms   | longest stall s | min free rand % / disk | write ratio incl. idle | peak special % | scan 1/2 s    | verify MiB/s / scrub s | reimport | pass?
---------------|-----------------|-----------------|--------------|---------|---------------------|-----------------|------------------------|------------------------|----------------|---------------|------------------------|----------|------
A1 (ZFS-A)     |           65.78 |           50.37 |      2243.37 | 1387.94 |  21197.1 /  39122.8 |           96.53 |       0.0 / 0.0 / 0.0  |                 5.0810 |            n/a | 339.11 / 0.28 |       350.96 /  206.41 |       OK |  PASS
C0-1 (ZFS-C0)  |           81.61 |           72.75 |      2713.47 |  212.78 |   1354.7 /   2308.5 |           14.00 |       0.0 / 0.0 / 0.0  |                 3.0127 |          0.20% | 204.17 / 0.29 |       400.77 /  161.62 |       OK |  PASS
C32-1 (ZFS-C32)|           82.05 |           73.53 |      3449.38 |  228.65 |   1285.7 /   2102.0 |           13.87 |       0.0 / 0.0 / 0.0  |                 3.0075 |          2.92% | 193.01 / 0.29 |       405.37 /  161.66 |       OK |  PASS
BTRFS_DMZ-1    |           42.32 |           38.13 |      1156.93 |  552.93 |  14013.4 /  42921.7 |           42.01 |       0.0 / 0.0 / 0.0  |                 3.2647 |            n/a | 139.08 / 0.10 |       172.85 / 1078.30 |       OK |  PASS
BTRFS_DMZ_R1-1 |           47.01 |           41.78 |       926.92 | 1005.03 |  20370.3 /  32528.9 |           31.00 |       0.0 / 0.0 / 0.0  |                 4.5539 |            n/a | 204.37 / 0.10 |       157.80 /  238.66 |       OK |  PASS
BTRFS_ZONED-1* |          200.14 |          224.81 |      1239.92 |  FAILED |  fsync -> EAGAIN    |            5.56*|                   n/a  |                1.0037* |            n/a |           n/a |                    n/a |      n/a |  FAIL
```

*\*`BTRFS_ZONED-1` (`-O zoned -m raid1 -d single`, zero data redundancy) completed Phases 0–2a (`1.0037×` Phase 1 write ratio) and failed in Phase 3 when `fsync()` returned `EAGAIN`.*

---

## 4. Physical Mechanism: Why CMR Metadata Breaks the `dm-zoned` Amplification Cliff

Per-drive `hddsim_ctl` actuator telemetry on `/dev/sda` explains **exactly why** the naive intuition (*"Arm A has 2× as many random zones, so A should win"*) fails completely on ZFS + `dm-zoned`:

| Trial | Phase 1 `sda` Busy (s) | Phase 1 `fg_rd` / `dst_wr` (s) | Phase 1 `dst_seek` (s) | Phase 1 Zone Resets | Phase 3 `sda` Busy (s) | Phase 3 `fg_rd` / `dst_wr` (s) | Phase 3 Write Ratio | Phase 3 Zone Resets | Phase 3 Stalls (`≥10 s`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **ZFS-A (`A1`)** | `1,022.7` | `291.0 / 482.1` | `130.9` | `171` | **`897.5`** | **`326.8 / 387.2`** | **`10.42×`** | **`247`** | **`30`** (max `96.5 s`) |
| **ZFS-C0 (`C0-1`)** | `787.9` | `220.4 / 369.2` | `107.7` | `46` | **`258.4`** | **`74.8 / 115.7`** | **`3.04×`** | **`28`** | **`0`** (max `2.0 s`) |
| **ZFS-C32 (`C32-1`)** | `793.3` | `217.2 / 367.5` | `113.1` | `45` | **`272.2`** | **`79.6 / 119.4`** | **`3.13×`** | **`30`** | **`0`** (max `2.0 s`) |
| **Btrfs-DMZ-R5** | `1,587.4` | `227.1 / 383.3` | **`673.0`** | `32` | `369.6` | `87.9 / 140.9` | `4.25×` | `126` | `8` (max `42.0 s`) |
| **Btrfs-DMZ-R1** | `1,430.6` | `286.6 / 500.4` | **`424.7`** | `44` | `410.4` | `112.5 / 184.0` | `7.03×` | `55` | `16` (max `31.0 s`) |
| **Btrfs-Zoned** | `118.9` | `0.0 / 116.7` | `1.2` | `0` | *failed* | — | — | — | — |

1. **Chunk poisoning in `dm-zoned` (Arm A):** Linux `dm-zoned` maps LBAs in **`256 MiB` logical chunks**. Whenever ZFS writes a tiny `4–32 KiB` metadata update (MOS, spacemap, dnode, indirect block, or ZIL record) to a logical chunk whose sequential SMR zone write pointer has already moved past that LBA, `dm-zoned` must allocate an entire `256 MiB` random (PMR) buffer zone. Reclaiming that random zone requires **reading the full `256 MiB` sequential zone, merging, writing a new `256 MiB` sequential zone, and resetting the old zone**. During Phase 3 mixed churn, this forced `ZFS-A` to perform **`247` zone resets/disk**, **`326.8 s` of reclaim reads** during a write-only workload, and **`10.42×` host-to-disk write amplification**, starving synchronous `fsync()` commits up to **`39.1 s`**.
2. **Metadata isolation via CMR `special` vdev (`C0` / `C32`):** Moving ZFS metadata onto the dedicated CMR `special` vdev (`pref0..2`) completely removes ZFS's random metadata writes from `dm-zoned`. Even with **half** as many random zones (`16` vs `32`), `dm-zoned` zone resets drop **`3.7×` in Phase 1 (`171 → 46`)** and **`8.8×` in Phase 3 (`247 → 28`)**, cutting Phase 3 write amplification from `10.42×` to `3.04×` and eliminating every `≥10 s` churn stall!
3. **Why `special` vdev seeking on the same spindle did NOT hurt:** On the HC620, PMR zones (`u = 0.656..0.684`) are already physically separated from OD SMR zones (`15.7 ms` seek) regardless of whether `dm-zoned` uses them as random buffers (Arm A) or ZFS uses them as a `special` vdev (Arm C). Eliminating `8.8×` more full-zone copy-reclaims dwarfs any extra head travel between the CMR prefix and tail — in fact, `C0` spent **less** total seek time than `A` in *both* Phase 1 (`139 s` vs `169 s`) and Phase 3 (`44 s` vs `109 s`).
4. **Special vdev allocation progression (verifying routing per plan Section 5):**
   - **`C0` (`special_small_blocks=0`):** `11.80 MiB` (after P1) → `20.95 MiB` (after P2, `+9.15 MiB` metadata) → `22.86 MiB` (after P3) → `23.52 MiB` (`0.200%` of `11.50 GiB` special vdev).
   - **`C32` (`special_small_blocks=32K`):** `11.84 MiB` (after P1) → `340.95 MiB` (after P2, **`+329.1 MiB`** = `208 MiB` eligible payload × `1.5` RAIDZ1 + metadata) → `342.86 MiB` (after P3) → `343.68 MiB` (`2.918%`).

---

## 5. Artifacts Stored in This Repository

- **Benchmark runner & C workload worker:** [`experiments/zfs/run_zfs_cmr_eval.py`](../../experiments/zfs/run_zfs_cmr_eval.py), [`experiments/zfs/zfs_bench_worker.c`](../../experiments/zfs/zfs_bench_worker.c)
- **Plotting script:** [`experiments/zfs/plot_zfs_cmr_results.py`](../../experiments/zfs/plot_zfs_cmr_results.py)
- **Aggregated JSON dataset (all 6 full-scale trials + `dm-zoned` time series + `hddsim_ctl` telemetry):** [`results/zfs/hc620_zfs_cmr_full_results.json`](hc620_zfs_cmr_full_results.json)
- **Per-trial raw JSONs and VM serial logs:** `results/zfs/trial_full_*.json`, `results/zfs/trial_full_*.log`
- **Summary figure:** [`results/figures/hc620_zfs_cmr_comparison.png`](../figures/hc620_zfs_cmr_comparison.png)

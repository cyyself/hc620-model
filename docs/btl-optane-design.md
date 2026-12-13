# HC620-BTL: Three-Tier Block Translation Layer With & Without 0.1% Intel Optane

Using the calibrated **14 TB HGST Ultrastar DC HC620** model (`libhddsim` + `scsi-hddsim`, `head_profile=on`) and a physical **Intel Optane NVMe SSD** (`/dev/nvme2n1`, `INTEL SSDPE21D280GA`), we analyzed why conventional filesystems (`Ext4`, `Btrfs`, `SQLite3`) stall on host-managed SMR HDDs and built **`hc620_btl`**—a Linux `ublk` (`ublk_drv` + `io_uring`) block-level translation layer designed specifically for two deployment targets under **one unified codebase**:

1. **0.1% Optane Mode (`14 TB` HDD + `14 GiB` Intel Optane M10 = `1 : 1000` ratio)** — absorbing synchronous `FUA`/`FLUSH` barriers, coalescing hot-dirty overwrites, and caching `REQ_META` filesystem metadata + second-hit `4 KiB` reads while bypassing sequential streams straight to the HDD's fastest Outer-Diameter (`OD`) SMR zones.
2. **Standalone No-Optane Mode (`--optane none`)** — setting Tier `T0 = 0` and running purely on the HC620's native `CONV` PMR zones (`1%` at `u_PMR ≈ 0.673`) + `SWR` SMR zones (`99%`), using coprime rotational phase-skip `FUA` journaling and PMR-colocated `2 MiB` superpage folding to beat upstream Linux `dm-zoned` by **`2.0×–3.0×`** without any external SSD.

---

## 1. Four Physical Laws Uncovered by the HC620 Model

Before writing the translation layer, we ran a 6-part workload study (`experiments/btl/study_hdd_fs_workloads.c`) on the full `52,156`-zone (`14 TB`) HC620 model:

![HC620 Workload Laws Driving BTL & Optane Design](../results/figures/hc620_btl_workload_laws.png)

- **Law 1 — `FLUSH → Adjacent FUA` Costs Two Platter Revolutions (`16.8 ms`), Whereas Phase-Skip `FUA` Costs `4.26 ms` (Panel A)**:
  - Standard filesystems and databases (`Ext4 jbd2`, `Btrfs` tree-log, `SQLite`) commit via `Data Write → FLUSH → Adjacent 4K FUA Commit`, paying **`16.79 ms/tx` (`59.6 tx/s`)** due to post-flush non-volatile commit overhead (`~1.35 ms`) slipping past the adjacent sector.
  - Packing payload + header + CRC32 into **one self-describing `8 KiB FUA` record** cuts commit latency in half (`8.38 ms`, `119.3 tx/s`). Stepping consecutive `FUA` records forward by **`+640..648 KiB`** catches the spinning `7,200 RPM` platter right after write-gate rearm (`2.7 ms`), reaching **`4.26 ms/tx` (`235.0 tx/s`, `3.94×` faster with zero Optane)**.
- **Law 2 — `2 MiB` Superpages Structurally Eliminate the `K = 2` `ABAB` Cliff (Panel B)**:
  - Alternating `< 512 KiB` writes between `K = 2` SMR zones triggers firmware `T240`'s `io06` write-cache bypass (`11.3–28.3 MiB/s`). Enforcing **whole `2 MiB` superpage writes** (`~1` track at OD, `4 × 512 KiB` consecutive CDBs) guarantees **`144–206 MiB/s` with `0` ping-pong flushes** across any number of active streams.
- **Law 3 — `256 MiB` Zone Reclaim (`dm-zoned`) Amplifies Sparse Metadata Churn by `128×` vs. `2 MiB` Superpages (Panel C)**:
  - `Ext4` spreads `~6,370` `flex_bg` metadata clusters across a `14 TB` volume (`12×` more zones than the `524` `CONV` PMR zones). Reclaiming `32` dirty `4 KiB` metadata blocks costs **`3,456 ms` (`108.0 ms/block`)** at `dm-zoned`'s `256 MiB` zone granularity, vs. **`371 ms` (`11.6 ms/block`, `9.3×` faster)** with `2 MiB` superpage folding (`1.25 ms/block` once a superpage accumulates `64+` exceptions).
- **Law 4 — Monolithic Zone GC Destroys Read `p99` (`1.69 s`), and Sequential Scans Destroy Naive `0.1%` Caches (Panel D)**:
  - A `256 MiB` non-preemptible zone sweep spikes foreground `4 KiB` read `p99` latency to **`1,686 ms`**, whereas preempting compaction every **`2 MiB` superpage** bounds `p99` to **`48.2 ms` (`35×` lower)**.

---

## 2. Unified Three-Tier Architecture (`T0 Optane` + `T1 PMR` + `T2 SMR`)

![HC620-BTL Unified Architecture](../results/figures/hc620_btl_architecture.png)

Why can't a `14 TB` translation layer use a flat `4 KiB` L2P array? Because `3.418 × 10^9` blocks × `8 B` = **`27.3 GiB`**—nearly **twice the entire `14 GiB` Intel Optane M10**! Instead, `HC620-BTL` maps **`2 MiB` superpages in L1** (`6,278,528` exported superpages × `8 B` = **`47.9 MiB` DRAM for `13.17 TB`**) and keeps a **bounded `4 KiB` exception hash table in L2** only for un-folded small writes in `T0`/`T1`:

```mermaid
flowchart TB
    Host["Linux Block Layer (/dev/ublkb0)\nExt4 / Btrfs / XFS / SQLite / fio\n8-Worker Parallel ublk + io_uring Pool"] --> Router{"Request Classifier &\nL1 / L2 Sequencer"}

    subgraph Index["Host DRAM Hybrid Index (218.6 MiB @ 14 TB + 14 GiB M10)"]
        L2["L2 4 KiB Exception Hash (8 B/slot)\nlba4k -> T0 Optane or T1 PMR slot\n(Only active un-folded 4K deltas)"]
        L1["L1 2 MiB Superpage Table (47.9 MiB)\nsp_idx = lba4k / 512 -> SMR phys_sp\n+ Reverse SMR Map (25.5 MiB, WA=0 Reset)"]
    end

    Router -.->|"1st: O(1) Probe"| L2
    L2 -.->|"2nd: Base Fallthrough"| L1

    Router -->|"Seq Write >= 128 KiB\n(Coalesced to 2 MiB)"| Stream["8 x 2 MiB DRAM Stream Coalescers\n(Bypasses Optane & PMR: WA = 1.0)"]
    Stream -->|"Whole 2 MiB Superpage"| T2OD["Tier T2a: Outer-Diameter SMR\nZones 524..38699 (235-242 MiB/s)"]

    Router -->|"Small / Random / FUA\n(Optane Enabled)"| T0["Tier T0: Intel Optane NVMe (0.1% = 14 GiB M10)\n- Self-Describing FUA/FLUSH WAL (~15 us)\n- Hot-Dirty Coalescing (jbd2 / SQLite / Superblocks)\n- REQ_META Pin + LARC Ghost S3-FIFO 4K Read Cache"]
    Router -->|"Small / Random / FUA\n(--optane none)"| T1["Tier T1: Native CONV PMR (Zones 0..523, u=0.673)\n- Dual A/B Superblock + L1 Checkpoints\n- Coprime +648 KiB Phase-Skip 8K FUA Journal\n- Write-Anywhere 4 KiB Exception Heap"]

    T0 -->|"Cold Dirty Drain\n(Flips T0 Dirty->Clean In-Place: 0 Extra Write)"| T1
    T1 -->|"Preemptible 2 MiB Superpage Fold\n(When exc_count >= 128 or Idle Gate)"| T2HOT["Tier T2b: PMR-Colocated SMR\nZones 38984+ (u ~ 0.673, 5.6 ms Seek)"]
```

```mermaid
sequenceDiagram
    participant FS as Filesystem / SQLite (/dev/ublkb0)
    participant BTL as HC620-BTL (L1 2M + L2 4K Index)
    participant T0 as Tier T0: 0.1% Optane M10 (14 GiB)
    participant T1 as Tier T1: CONV PMR (u = 0.673)
    participant T2 as Tier T2: SMR (OD + Colocated u~0.673)

    Note over FS,T2: Path 1 - Sequential Write >= 128 KiB (Both Modes)
    FS->>BTL: Sequential Write Stream
    BTL->>T2: Coalesce to Whole 2 MiB Superpage -> Append to OD SMR (205 MiB/s, 0 Optane TBW)
    BTL->>BTL: Update L1[sp_idx] = phys_sp & Invalidate Stale L2 Overlays

    Note over FS,T2: Path 2a - Sync 4 KiB / FUA Commit (With 0.1% Optane M10)
    FS->>BTL: 4 KiB Write + FUA / FLUSH
    BTL->>T0: CoW Slot + Self-Describing WAL Record (RWF_DSYNC ~15-84 us)
    T0-->>FS: Durable Ack (Hot jbd2/SQLite Overwrites Coalesce in T0 with 0 HDD Seeks)
    T0->>T1: Background Cold Drain -> PMR Heap (Flip T0 Dirty->Clean In-Place: 0 Extra Write)

    Note over FS,T2: Path 2b - Sync 4 KiB / FUA Commit (Standalone --optane none)
    FS->>BTL: 4 KiB Write + FUA / FLUSH
    BTL->>T1: 1x 8 KiB Self-Describing FUA @ +81 Slot (+648 KiB Coprime Phase-Skip)
    T1-->>FS: Durable Ack in 4.26 ms (235 tx/s vs 16.8 ms jbd2 2-Rev Slip)

    Note over FS,T2: Path 3 - Preemptible 2 MiB Superpage Fold (exc_cnt >= 128)
    BTL->>T2: Read 2 MiB Base Superpage + Patch L2 4 KiB Deltas in DRAM
    BTL->>T2: Write Contiguous 2 MiB Superpage to PMR-Colocated SMR (5.6 ms Seek)
    BTL->>BTL: Clear L2 Deltas & Reclaim Fully Superseded SMR Zones (WA = 0)
```

### Key Architectural Mechanisms (`btl/btl.c` & `tools/hc620_btl.c`)

| Mechanism | With `0.1%` Optane (`14 GiB` M10) | Without Optane (`--optane none`) |
|---|---|---|
| **L1 Coarse Map (`2 MiB` Superpages)** | `47.9 MiB` DRAM (`8 B/superpage` @ `13.17 TB`), backed by dual CRC32 `A/B` checkpoints in `PMR Zone 0` | Identical (`105.4 MiB` total DRAM index at `14 TB`) |
| **Sequential Bulk Writes (`≥ 128 KiB`)** | Coalesced into `2 MiB` superpages → **bypasses M10's `145 MiB/s` PCIe x2 cap** straight to `OD SMR` (`206 MiB/s`, `0` Optane wear) | Identical (`203 MiB/s` to `OD SMR`, `WA = 1.0`, immune to `K = 2` `ABAB`) |
| **`FUA` / `FLUSH` Sync Durability** | Absorbed in Optane WAL + slot pool in **`~15–84 µs`**; hot journal/metadata blocks coalesce in `T0` with **`0` HDD seeks** | Single aligned `8 KiB` self-describing `FUA` record at coprime `+81` slot stride (`+648 KiB`, $\gcd(81,16384)=1$) → **`235 tx/s`** |
| **Dirty Eviction & Folding** | Drained `T0` slots flip `dirty → clean` **in-place** (`0` second Optane write); dense superpages fold in `2 MiB` quanta to `PMR-Colocated SMR` | Write-anywhere `T1` PMR heap folds `2 MiB` superpages to `PMR-Colocated SMR` (`5.6 ms` seek vs. `15.7 ms` to OD) |
| **Read Path & Scan Resistance** | `8`-thread lock-free `pread()` (`t0_pins` + optimistic `op_seq` retry); `UBLK_IO_F_META` first-touch pin + `LARC` 2nd-hit ghost + `≥ 256 KiB` scan bypass | `8`-thread parallel `NCQ` `pread()` passthrough to HC620's `NCQ = 32` `SPTF` scheduler + `2 MiB` direct contiguous reads |

---

## 3. Live KVM + Physical Intel Optane (`/dev/nvme2n1`) Evaluation

We evaluated six storage configurations inside an 8-vCPU Linux `7.2.11` KVM guest over `scsi-hddsim` (**Real-Time** physics-calibrated HC620, `head_profile=on`) paired with **physical Intel Optane NVMe (`/dev/nvme2n1p1`, `O_DIRECT` / `cache=none`)**, including a `145 MiB/s` write-rate throttle matching the **Intel Optane Memory M10 16GB** PCIe 3.0 x2 specification:

![Live KVM Filesystem & SQLite Evaluation](../results/figures/hc620_btl_kvm_filesystems.png)

| Storage Stack | `mkfs.ext4` `16 GiB` | `Ext4` Atomic KV (`tx/s` / `p99`) | `SQLite3 WAL` `FULL` (`tx/s` / `p99`) | `SQLite3 DEL` `FULL` (`tx/s` / `p99`) | `Btrfs` WAL `fsync` (`tx/s`) | `Ext4` `256M` Seq (`MiB/s`) | `fio` Zipf `4K` (`IOPS` / `p50`) | Total HDD Busy (`s`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **Linux `dm-zoned` (No Optane)** | `8.92 s` | `7.8 tx/s` (`319 ms`) | `15.3 tx/s` (`83.6 ms`) | `7.5 tx/s` (`175 ms`) | `11.5 tx/s` | `118.6` | `1,048` (`146 µs`) | `43.6 s` |
| **`HC620-BTL` Standalone (`--optane none`)** | **`7.52 s`** | **`22.0 tx/s`** (`191 ms`) | **`45.0 tx/s`** (`95.7 ms`) | **`14.9 tx/s`** (`146 ms`) | **`24.0 tx/s`** | **`124.1`** | `777` (`514 µs`) | **`24.3 s` (`-44%`)** |
| **`BTL` + `0.1%` Optane (`WT-LRU` Ablation)** | `7.60 s` | `20.9 tx/s` (`124 ms`) | `44.1 tx/s` (`96.5 ms`) | `14.4 tx/s` (`146 ms`) | `21.5 tx/s` | `124.7` | **`3,981`** (`619 µs`) | `18.3 s` (`-58%`) |
| **`BTL` + `0.1%` Optane M10 (`64M @ 145MB/s`)** | **`4.15 s`** | **`292.1 tx/s` (`23.0 ms`)** | **`451.4 tx/s` (`2.82 ms`)** | **`217.2 tx/s` (`34.8 ms`)** | **`205.3 tx/s`** | **`134.6`** | **`2,183` (`297 µs`)** | **`6.8 s` (`-84%`)** |
| **`BTL` + `0.1%` Optane 900P (`64M` Unthrottled)** | `4.45 s` | `290.6 tx/s` (`24.3 ms`) | `303.2 tx/s` (`3.68 ms`) | `138.9 tx/s` (`50.1 ms`) | `179.4 tx/s` | **`148.1`** | `1,967` (`272 µs`) | `7.0 s` (`-84%`) |
| **`BTL` + Full `14 GiB` Optane M10 Slice** | **`3.56 s`** | `288.1 tx/s` (`23.1 ms`) | `432.9 tx/s` (`2.48 ms`) | `207.9 tx/s` (`37.6 ms`) | `182.7 tx/s` | `147.2` | `1,937` (`259 µs`) | **`6.6 s` (`-85%`)** |

> [!IMPORTANT]
> **Why `0.1%` (`14 GiB` M10 on `14 TB`) Matches a `14 GiB` Slice on `64 GiB` (`6.8 s` vs. `6.6 s` HDD Busy Time):**
> Active filesystem journals (`Ext4 jbd2`, `Btrfs` tree-log), database WALs (`SQLite`), and hot `REQ_META` metadata blocks represent **`< 0.1%` of disk capacity** yet cause **`> 80%` of mechanical seeks and rotational stalls** (`410–537` HDD flushes per workload on `dm-zoned` vs. **`1` flush** on `HC620-BTL + 0.1% Optane M10`, with overall `hdd_wa = 1.098`). Meanwhile, large sequential files bypass Optane straight to `OD SMR`.

---

## 4. Full `14 TB` Scale Verification, Ablations & M10 Endurance

![14 TB Scale Verification, Component Ablations & Optane Wear](../results/figures/hc620_btl_14tb_ablations.png)

- **Panel A — Every Mechanism Carries Its Weight**:
  - Without **`2 MiB` Sequential Bypass**, bulk writes collapse to `6.25 MiB/s` in No-Optane mode and `26.3 MiB/s` on Optane M10; enabling `2 MiB` OD SMR bypass restores **`203–206 MiB/s`** (`7.8×–32.5×` faster, exceeding the M10's own `145 MiB/s` sequential write rate!).
  - Without **Write-Back WAL Absorption**, a naive `0.1%` Optane Write-Through LRU cache accelerates reads (`3,981 IOPS` in `fio`) but gives **zero sync speedup** (`45.2` vs. **`11,939` raw block syncs/s**; `44.1` vs. **`451.4` `SQLite WAL` tx/s**).
  - Without **Optane**, **Coprime `+648 KiB` Phase-Skip `FUA`** nearly doubles standalone `QD=1` `FUA` throughput (`119.3 → 235.0 commits/s`).
- **Panel B — Bounded `218.6 MiB` Host DRAM at `14 TB`**:
  - Across all `52,156` zones (`13.17 TB` exported), `HC620-BTL` uses **`105.4 MiB` DRAM** without Optane and **`218.6 MiB` DRAM** with `14 GiB` Optane M10 (`125×` smaller than a `27.3 GiB` flat `4 KiB` L2P table).
- **Panel C — Protecting Intel Optane M10's `182.5 TBW` Endurance**:
  - Under interleaved `Ext4` metadata + Zipfian reads + `25%` sequential scans, `LARC` second-hit ghost filtering + `REQ_META` pinning + sequential scan bypass lowers mean read latency **`3.77×` (`8.59 → 2.28 ms`)** while slashing Optane cache-fill writes **`8.8×` (`787 → 90 MiB`)**.

---

## 5. Running `hc620_btl` (`ublk` Block Translation Layer)

```bash
# Build hc620_btl, mini_dmzadm, and run all 16 ASan/UBSan + power-cut oracle + 14 TB scale tests
make all test

# 1. Start HC620-BTL WITH 0.1% Intel Optane M10 profile (exposes /dev/ublkb0)
modprobe ublk_drv
./build/bin/hc620_btl start \
    --dev-id 0 \
    --hdd /dev/sda \
    --optane /dev/nvme2n1p1 --optane-off-mib 32 --optane-mib 14336 \
    --optane-wr-cap-mibs 145 \
    --format --stats-out /tmp/btl_stats.json --daemon

# 2. Or start HC620-BTL WITHOUT Optane (pure PMR + SMR standalone mode)
./build/bin/hc620_btl start \
    --dev-id 0 \
    --hdd /dev/sda \
    --optane none \
    --format --stats-out /tmp/btl_stats.json --daemon

# Mount any standard filesystem on /dev/ublkb0
mkfs.ext4 /dev/ublkb0
mount /dev/ublkb0 /mnt/data

# Cleanly checkpoint & tear down /dev/ublkb0 (writes /tmp/btl_stats.json)
umount /mnt/data
./build/bin/hc620_btl stop --dev-id 0
```

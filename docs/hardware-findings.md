# Empirical Hardware Findings on the 14 TB HGST Ultrastar DC HC620

Visual guide to the physical behaviors measured on the **14 TB HGST Ultrastar DC HC620** (`ATA HSH721414ALE6M0`, firmware `T240`, `8` platters / `16` heads, `7,200 RPM`), and how the optional **`head_profile=on`** mode models them.

---

## 1. Logical LBA vs. Physical Platter Layout

Although `Zones 0..523` (`CONV` PMR, `131 GiB`) appear at LBA `0`, firmware physically places them **two-thirds of the way toward the Inner Diameter (`u ≈ 0.673`)**, reserving the fastest Outer Diameter (`OD`, `242 MiB/s`) for `SMR Zone 524+`:

```mermaid
flowchart LR
    subgraph Platter["Physical Platter Radius: Outer Diameter (u=0.00) to Inner Diameter (u=1.00)"]
        direction LR
        OD["OD (u=0.00)\nSMR Zone 524+\n242 MiB/s"] --> MID["Mid Stroke (u=0.35)\nSMR Zone 22500+\n~200 MiB/s"]
        MID --> PMR["67.3% Stroke (u=0.673)\nCONV PMR Zones 0..523\n134-150 MiB/s V-Curve"]
        PMR --> COLOC["70-74% Stroke\nSMR Zone 38984+\n152-174 MiB/s (PMR-Adjacent)"]
        COLOC --> ID["ID (u=1.00)\nSMR Zone 52155\n114 MiB/s"]
    end
```

![HC620 Hardware Characterization](../results/figures/hc620_hardware_characterization.png)

- **Top-Left**: Radial sequential bandwidth across `14 TB`, comparing the default smooth ZBR fit (`R² = 0.920`, green) against the optional 16-head BPI profile (`R² = 1.000`, purple diamonds).
- **Top-Right**: Uncached `4 KiB` seek + rotational access curve (`MAE = 0.28 ms`) and cross-band triangulation placing `PMR` at `u = 0.673`.
- **Bottom-Left**: Hardware NCQ `128 KiB` read bridging (blue) vs. `WCE = 0` write-gate turnaround resonance (`219 ms` spike at `16–128 KiB` stride, orange) vs. `WCE = 1` coalescing (green).
- **Bottom-Right**: `64 KiB` random/mixed throughput scaling from `QD = 1` to `QD = 32` across PMR and SMR ZBD.

---

## 2. Inside the Sawtooth: Single-Surface Zones, Per-Head BPI & Serpentine Bands

![HC620 Serpentine Bands & Per-Head BPI](../results/figures/hc620_serpentine_and_heads.png)

- **Panel A — Flat Inside One Zone, Stepwise Across Zones**: All eight `32 MiB` slices inside `Zone 15000` read at **`177.5 ± 0.2 MiB/s`** (green), proving each `256 MiB` SMR shingle zone stays on **one physical head**. Across consecutive zones (`38984..39015`), Read and Write step together by up to **`+25.6%` over 3 zones** (`139.0 → 174.6 MiB/s`) as firmware switches between weaker and stronger heads.
- **Panel B — Shrinking Head Runs & OD Media Cache**: Firmware allocates **`~340` tracks per head** before stepping to the next head. Because OD tracks hold more sectors (`~1.9 MiB/track`) than `74%`-stroke tracks (`~1.3 MiB/track`), consecutive same-head runs shrink from **`~2.8` zones/head at OD** (blue) to **`~1.7` zones/head at `74%` stroke** (green). Small `32 MiB` flushed writes to open mid-disk zones (`14987..15031`, purple) read back at **`213–230 MiB/s`**, revealing an outer-diameter PMR **Media Cache** staging ring.
- **Panel C — Zero-Seek Electronic Head Switching (`0.28 ms` min)**: Across `36` consecutive zones (`9 GiB`, `Zone 14984 ↔ 14984 + Δz`), minimum `4 KiB` read latency stays flat at **`~0.29 ms`** and mean latency stays below a half-revolution (`3.75 ms < 4.17 ms`), because all `36` zones share one radial cylinder band across the `16` heads.
- **Panel D — Calibrated 16-Head BPI Profile**: Factory-calibrated linear bit density multipliers on `/dev/sdc` span **`0.855×` (`H14`) to `1.091×` (`H6`)** around the drive mean (`1.000×`).

```mermaid
flowchart LR
    subgraph Band0["Cylinder Band 2k (~340 tracks/head, ~9 GiB total)"]
        H0["Head 0\n2-3 SMR Zones"] --> H1["Head 1\n2-3 SMR Zones"] --> Hdots1["..."] --> H15["Head 15\n1-3 SMR Zones"]
    end
    subgraph Band1["Cylinder Band 2k+1 (Next ~340 radial tracks inward)"]
        H15b["Head 15\n1-3 SMR Zones"] --> Hdots2["..."] --> H1b["Head 1\n2-3 SMR Zones"] --> H0b["Head 0\n2-3 SMR Zones"]
    end
    H15 -->|"Step inward (no long seek)"| H15b
```

---

## 3. PMR Co-Location, `FLUSH → FUA` Revolution Slip, & `ABAB` Cliff

![PMR Placement, Flush-FUA Slip & ABAB Cliff](../results/figures/hc620_pmr_and_flush_slip.png)

- **Panel A & B — Adjacent LBA Is `15.7 ms` Away; `10.5 TB` Is Next Door (`5.6 ms`)**: `Zone 523` (`PMR`) and `Zone 524` (`SMR`) are logically adjacent at `140.7 GB` yet require a **`15.69 ms`** long-stroke seek, whereas `PMR Zone 0 ↔ SMR Zone 38984` (`10.5 TB` apart!) takes only **`5.57 ms`**.
- **Panel C — Why Real Hardware Is Slower on `FLUSH → Adjacent FUA` Checkpoints**: On `PMR Zone 1`, an `8 KiB` write + `fdatasync()` takes **`8.27 ms`**, and immediately writing an adjacent `4 KiB` `FUA` commit block (`+8 KiB` offset) adds **`+8.56 ms` (`1.027` revolutions)**. Firmware non-volatile cache-flush bookkeeping (`~1.35 ms`) plus HBA turnaround causes the `7,200 RPM` platter to spin just past the adjacent sector and wait one full `8.33 ms` revolution.
- **Panel D — The `K = 2` `ABAB` Ping-Pong Cliff (`-88%` BW)**: Round-robin `256 KiB` writes sustain `224 MiB/s` on `1` zone and `150–151 MiB/s` across `4–8` zones, **but collapse to `27.1 MiB/s` at `K = 2` (`ABAB`)** where firmware forces synchronous per-switch destaging.

---

## 4. End-to-End Filesystem Consequences

![Zoned Filesystem Design-Space Exploration](../results/figures/hc620_zoned_fs_research.png)

- **Panel A & B — Radial Metadata/Log Co-Location (`-32.7%` Real-Hardware Checkpoint Time)**: Placing `F2FS` active SMR logs at `74%` (`Zone 38984+`, physically next to `PMR`) cuts WCE destage seek time by `3.5×` (`Panel C`) and reduces `100×` atomic checkpoint time from **`5.91 s` to `3.97 s`** on real `/dev/sdc` (`5.73 s → 3.64 s` on `scsi-hddsim`, `5.56 s → 3.40 s` on `scsi-hddsim-fast`).
- **Panel C & D — Avoiding `ABAB` & Fast Design Exploration (`3.5×–12.2×`)**: Batching `2`-stream `ZoneFS` writes to `2 MiB` (`2.30 s → 0.85 s` on `/dev/sdc`) or using `active_logs=6` in `F2FS` eliminates ping-pong seeks, while `scsi-hddsim-fast` (`ram=on` or NVMe SSD) reproduces the busy-time breakdown up to **`12.2×` faster** than real-time SMR hardware.

---

## 5. Enabling the Optional Precision Mode (`head_profile`)

| Setting | Behavior | Best For |
|---|---|---|
| `head_profile=off` *(default)* | Smooth circular ZBR curve (`R² = 0.920`), uniform head density | Generic HC620 SKU modeling & cross-band filesystem studies |
| `head_profile=on` | 16-head adaptive BPI (`R² = 0.9998`), single-surface `340`-track serpentine bands | Exact `/dev/sdc` digital-twin replay & head-switch sensitivity studies |

```bash
# QEMU device flag (supported on both scsi-hddsim and scsi-hddsim-fast)
-device scsi-hddsim-fast,ram=on,bus=scsi0.0,nr_zones=256,pmr_zones=16,head_profile=on

# Standalone KVM script
HDDSIM_MODE=fast-ram HDDSIM_HEAD_PROFILE=on ./vm/run_kvm_hddsim.sh

# Offline validator
./build/bin/hddsim_validate --head-profile
```

---

## 6. Three-Drive Comparison & Model Check (2026-12-09)

Three more HC620 drives were measured side by side: `sdf` and `sdg` (firmware `T10B`) and `sdh` (`T240`). The results are in [`results/hardware/three_disk/`](../results/hardware/three_disk/README.md) and the scripts in [`experiments/hardware/three_disk/`](../experiments/hardware/three_disk/).

- **The drives are the same within about 2%.** This holds for sequential speed averaged over the stroke, full-stroke random reads and CMR random reads. The one difference is cached 4 KiB random writes to the CMR area, where `sdh` is about 6% faster (584 vs 543–550 IOPS at QD1) and has lower p99 latency.
- **Sequential speed.** On these drives, which were not used in calibration, the default `head_profile=off` curve is within about 4% on average (R² 0.94–0.96). `head_profile=on` drops to R² 0.78–0.82, so keep it for replaying the calibration drive only.
- **Model gaps found.** Short seeks were up to 2.6 ms too fast; the CMR zones were folded so that zones 0 and 523 shared a cylinder; a 4 KiB write plus flush was 37% too fast; and cached CMR random writes were 18% too slow over 8 GiB and 52% too slow over all 131 GiB. Section 7 fixes these.

[`docs/explainer/index.html`](explainer/index.html) is an interactive page that shows how the model is built and how its timing compares with these measurements.

---

## 7. Recalibration (2026-12-13)

The default model was refitted against the uncached seek pairs (`results/hardware/hc620_uncached_seek.json`), the calibration drive's O_DSYNC writes, and the three-drive runs in section 6. The scorecard compares the model with the mean of `sdf`, `sdg` and `sdh`, using the same access patterns (`experiments/explainer/model_probe.c`).

| Change | Before | After |
|---|---|---|
| Seek curve | `1.02 + 6.25√du + 7.20du` ms | `2.82 + 4.02√du + 8.08du` ms; below `du = 0.033` it falls as `√du` to `0.85 ms` |
| CMR placement | folded at `u = 0.66–0.74`, 2 heads per zone | linear `u = 0.656 → 0.684` in zone order, all 16 heads |
| Write settle | `0.35 ms` | `0.50 ms` |
| Flush after dirty data | `880 µs` (`1,350 µs` with `head_profile=on`) | `3.2 ms` in both modes |
| Destage search | 6 dirty zones | 128 dirty zones (`destage_scan_zones`) |

| Measure (vs drives) | Before | After |
|---|---|---|
| 32 uncached seek pairs, RMS error | `1.07 ms` | `0.49 ms` |
| Full-stroke 4 KiB random read, QD1 | `+7%` | `0%` |
| Full-stroke 4 KiB random read, QD32 | `+5%` | `−9%` |
| CMR 8 GiB 4 KiB random read, QD1 / QD32 | `+3%` / `−12%` | `+7%` / `−4%` |
| CMR 8 GiB cached random write, QD1 / QD32 | `−18%` / `−15%` | `−9%` / `−6%` |
| CMR all 131 GiB cached random write, QD1 | `−52%` | `−27%` |
| CMR 4 KiB write + flush | `+37%` | `+3%` |
| 250-cell offline matrix, median error / log R² | `14.3%` / `0.954` | `13.5%` / `0.955` |
| 34 cells in QEMU real time (`scsi-hddsim`), median error / log R² | `6.8%` / `0.9886` | `8.6%` / `0.9889` |
| Same cells in `scsi-hddsim-fast` (DRAM), CMR / SMR median error | `15.6%` / `20.7%` | `8.7%` / `14.2%` |

The old offline fit in `results/calibration/hc620_fitted_params.json` had already found a similar seek curve (`3.05 + 4.60√du + 7.17du`, CMR centred at `u = 0.673`), but the library was not using it.

Section 8 follows up every item that was still open here, and replaces several of the values above.

## 8. Second Recalibration: Write Cache, Flush, Queueing and Host Zone Plugging (2026-12-13)

New measurements, all on the three drives in section 6 (scripts in `experiments/hardware/three_disk/`, data in `results/hardware/three_disk/`):

- **Cache fill curves** (`cache_probe.sh`, sdh and sdf). Random writes over 4 GiB of CMR at 4 KiB–1 MiB, QD1 and QD32, with per-IO logs.
  - The drive acks cached writes in about `0.47 ms` and accepts about 2,000 small writes per second until the cache is full.
  - The cache is full after about 3,600 small writes, or about 66–75 MiB of large ones.
  - After that, each write waits for one destage: steady state is `~590` IOPS at 4 KiB, `~400–490` at 64 KiB, `~260–300` at 256 KiB, `~116` at 1 MiB.
  - A sync right after a fill takes `0.4–0.6 s`.
- **Flush cost vs dirty extents** (`flush_probe.sh`, sdg).
  - An empty flush, including `sg_sync`, costs about `2.9 ms`.
  - With 1–2 dirty writes the data has already been destaged by the time the sync arrives.
  - From about 4 dirty extents on, the flush costs `0.76 ms + 0.108 ms` per extent `+` bytes at `159 MiB/s`. That is far faster than destaging each extent to its home location, so the drive must commit to a journal.
  - An idle drive destages about one extent per `2 ms` and is clean after about `1.6 s`.
- **Queue-depth sweep with latency tails** (sdh, sdf). Full-stroke 4 KiB random reads give `82.7 / 97.5 / 118 / 147 / 181 / 227` IOPS at QD `1 / 2 / 4 / 8 / 16 / 32`. At QD32: p50 `~98 ms`, p99 `~590 ms`, max `1.4–1.5 s`.
- **Matrix rerun** (`hc620_heavy_matrix.py --matrix-only`, sdh and sdf). Both 250-cell matrices were rerun, now with block-layer counters per cell (`device_stats`).
  - Per cell, the runs differ from the original sdc run by a median of `4%` (sdh) and `7%` (sdf), and up to `9–11%` for SMR writes. Errors below about 5–10% are within run-to-run noise.
  - The host (kernel 7.3, zone write plugging, `max_sectors_kb = 4096`) keeps one write per zone on the drive and merges the writes queued behind it. At QD64, 4 KiB SMR writes reach the drive as `~33 KiB` commands, and 64 KiB writes as `~370 KiB` ones.
  - The drive takes `1,500–1,800` SMR write commands per second at every queue depth.
- **Mixed QD1 stalls** (`stall_probe.sh`, sdg). See the remaining gaps below.

Model changes (`libhddsim`; the QEMU copy in `qemu/hw/scsi/` is in sync):

| Change | Before | After |
|---|---|---|
| Write cache | `104 MiB`, HWM `76 MiB`, `256` CMR extents | `66 MiB`, HWM `52 MiB`, `3,600` CMR extents |
| Cached-write admission | none (CMR); SMR via the zone-switch pipeline | serial `450 µs` per cached CMR write and per SMR write command (`wce_conv_admit_us`, `wce_smr_admit_us`) |
| Flush | `3.2 ms` after any dirty data | same for 1–3 extents; journal commit from 4 extents (`flush_journal_*`) |
| Read decode delay | none | a read can be scheduled `460 µs` after it arrives (`read_decode_us`) |
| Seek curve | `2.82 + 4.02√du + 8.08du`, knee `0.033`, `0.85 ms` | `2.41 + 4.03√du + 8.07du`, knee `0.034`, `0.82 ms` (refitted together with the decode delay) |
| Scheduler aging / starvation cap | `0.008` / `450 ms` | `0.001` / `1.5 s` |

Validator changes (`tests/hddsim_validate.c`). The validator now follows the hardware procedure:

- Each cell has a `1.5 s` ramp, then `4 s` measured.
- There is no flush between cells, and SMR re-preconditioning happens only on the hardware script's write budget.
- The drain after a cell waits only for commands still in flight. It used to idle the drive until the whole write cache was empty, which the hardware never does.
- SMR cells emulate zone write plugging and merging (up to 4 MiB).
- fio reopens a full zone as an empty one, and SMR reads come from the open zones, as the per-IO logs show.

The QEMU validation (`experiments/kvm/run_qemu_kvm_validation.py`) runs only 34 of the cells, in its own order. Before each CMR cell it now replays, unmeasured, the cell that came before it in the hardware matrix, so the write cache starts in the same state. It then measures from the end of that warm-up. Without the warm-up, a 64 KiB write cell that followed a 4 KiB one spent the whole cell evicting small extents, and fast mode started every cell with an empty cache.

Results against the drives:

| Measure | Before | After |
|---|---|---|
| Full-stroke 4 KiB random read, QD1 / QD32 (vs three-drive mean) | `0%` / `−9%` | `−1%` / `−2.5%` |
| CMR 8 GiB cached 4 KiB random write, QD1 / QD32 | `−9%` / `−6%` | `+5%` / `+7%` |
| CMR all 131 GiB cached random write, QD1 | `−27%` | `−7%` |
| CMR 4 KiB write + flush | `+3%` | `0%` |
| Uncached seek pairs, RMS | `0.49 ms` | `0.66 ms` (the decode delay now carries part of each access) |
| 250-cell matrix vs sdc: median error / log R² | `13.5%` / `0.955` | `12.4%` / `0.970` |
| 250-cell matrix vs the mean of sdc, sdh, sdf: median error | `15.0%` (committed model) | `14.4%` |
| …SMR writes / SMR reads | `40%` / `11%` | `20%` / `6%` |
| …CMR writes / CMR reads | `11%` / `6%` | `11%` / `8%` |
| …SMR mixed / CMR mixed | `17%` / `18%` | `20%` / `17%` |
| 34 cells in QEMU real time (`scsi-hddsim`): median error / log R² (committed model) | `6.8%` / `0.984` | `12.1%` / `0.980` |
| Same cells in `scsi-hddsim-fast` (DRAM): median error | `18.1%` | `12.9%` |

Remaining gaps:

- **CMR 64–256 KiB writes at QD1 are still about 40% fast in the matrix** (was 1.6–2.1×). In the matrix these cells follow 16 KiB writes at QD64, so the drive spends the whole cell evicting thousands of small extents. The model goes through the same transition (it shows it when run alone), but finishes it faster than the drive does. The model's steady-state fill rates are right, except 64 KiB at QD1 (`478` vs `~395` IOPS).
- **Small SMR writes at QD16–32 are now 24–37% slow**, where they used to be 1.3–3.1× fast. The host-merging emulation builds `~6–10 KiB` commands where the drive saw `12–20 KiB`. The kernel holds zone writes back longer than a plain one-write-per-zone plug would.
- **SMR mixed cells with 1 MiB blocks at depth are 20–60% fast**, and pure 1 MiB SMR reads at QD32 are `+28%`. Moving the matrix to the real zone positions (`600–631`) changed nothing, so the cause is not geometry.
- **Some 50%-read SMR cells with 4–16 KiB blocks are 2–3× slow.** The drive serves many of these reads in under 1 ms, mostly from the region just written. The model gets some of that from its caches, but not all.
- **Mixed CMR reads/writes at QD1 with 16–256 KiB blocks stall for about 220 ms on the drive.** The stalls are a constant `~220 ms`, at QD1 only, with neither 4 KiB nor 1 MiB blocks, and only after a write history with no flush or idle period. A clean-start probe on sdg showed none. Their cause is unknown and the model does not reproduce them.
- **QEMU real time is worse than with the committed model: `12.1%` median error, against `6.8%`.** There are two causes:
  - 4 KiB CMR write cells at QD32 run `1.6–2×` faster in real time than the same library gives offline or in `scsi-hddsim-fast` (`3.8–4.8` vs `2.3–2.4 MiB/s`; the drive does `2.1–2.4`). It is neither the parameters (the same in both modes) nor the idle gap between cells (`~0.4 s`). The cause is not found yet.
  - CMR reads at QD32 with 64 KiB–1 MiB blocks are `7–22%` fast in every mode. The decode delay and seek refit that fixed full-stroke QD32 reads make the 4 GiB CMR test area a little too quick at depth. Offline, CMR reads went from `6%` to `8%` median error.
- **QD2 random reads are `11%` slow** (`86` vs `97.5` IOPS); QD1 and QD4–32 are within `3%`.
- **`head_profile=on` is still overfit** (section 6): R² `0.999` on its 31 calibration zones, `0.78–0.82` on 24 new ones. It is left off by default and not refitted.
- **One firmware.** The model follows T240 (sdc/sdh). T10B drives (sdf/sdg) are about `6%` slower on cached random writes; there is no per-firmware switch.

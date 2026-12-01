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
| `head_profile=on` | 16-head adaptive BPI (`R² = 0.9998`), single-surface `340`-track serpentine bands, `1,350 µs` dirty-flush commit | Exact `/dev/sdc` digital-twin replay & head-switch sensitivity studies |

```bash
# QEMU device flag (supported on both scsi-hddsim and scsi-hddsim-fast)
-device scsi-hddsim-fast,ram=on,bus=scsi0.0,nr_zones=256,pmr_zones=16,head_profile=on

# Standalone KVM script
HDDSIM_MODE=fast-ram HDDSIM_HEAD_PROFILE=on ./vm/run_kvm_hddsim.sh

# Offline validator
./build/bin/hddsim_validate --head-profile
```

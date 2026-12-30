# HC620 ZBC SMR Disk Model & QEMU Emulators

A physics-calibrated model of the **14 TB HGST Ultrastar DC HC620** (`HSH721414ALE6M0`, firmware `T240`) host-managed ZBC SMR HDD, with two QEMU (`11.1.92`, submodule branch `hc620-hddsim`) SCSI devices for zoned-storage and filesystem research:

- **`scsi-hddsim`** — **Real-time mode**: paces guest I/O completions to match physical HC620 latency, bandwidth, and NCQ scheduling (`Log-R² = 0.985`, `10.7%–13.6%` median APE vs. hardware; see section 8 of docs/hardware-findings.md).
- **`scsi-hddsim-fast`** — **Fast mode**: executes guest I/O at host DRAM (`ram=on`) or NVMe SSD (`drive=...`) speed while asynchronously accumulating modeled drive busy time (`3.6×` median on the validation cells, up to `12.2×` in filesystem studies).

![Zoned Filesystem Exploration & 4-Way Validation](results/figures/hc620_zoned_fs_research.png)

## Quick Start

```bash
make                # Build host/guest utilities and test binaries
make test           # Run deterministic ASan/UBSan model selftest (no VM needed)
make validate       # Re-run 250-cell offline validation against measured data
make qemu-configure # Configure out-of-tree QEMU build in build/qemu (first time)
make qemu           # Build build/qemu/qemu-system-x86_64
make verify         # Run live KVM ZBC & 3-way parity verification (needs /dev/kvm)
```

See [docs/running.md](docs/running.md) for prerequisites, submodule initialization, and standalone VM launch commands (`./vm/run_kvm_hddsim.sh`).

## Layout

| Path | Contents |
|---|---|
| `libhddsim/` | Standalone discrete-event drive physics and firmware library |
| `btl/` | Unified 3-tier ZBC block translation layer (`HC620-BTL`: optional Optane `T0` + PMR `T1` + `2 MiB` SMR `T2`) |
| `qemu/` | Git submodule (`hc620-hddsim` branch) adding `scsi-hddsim` & `scsi-hddsim-fast` |
| `tools/` | Guest telemetry CLI (`hddsim_ctl`), `ublk` BTL daemon (`hc620_btl`), `mini_dmzadm`, and trace replayer |
| `tests/` | Library selftest and offline parity validation |
| `vm/` | KVM launcher, initramfs builder, and live verification suite |
| `experiments/` | Hardware probes, calibration, KVM benchmarks, and filesystem studies |
| `results/` | Measured datasets, block traces, and summary figures |
| `docs/` | Setup guide and model/device architecture |

## QEMU Device Arguments

Pass these `-object`/`-drive`/`-device` arguments to `build/qemu/qemu-system-x86_64` (create `disk.raw` first with `truncate -s 64G disk.raw` for file-backed modes, or run `./vm/run_kvm_hddsim.sh` directly):

```text
# 1. Real-time hardware timing emulation (scsi-hddsim)
-object iothread,id=io0 \
-device virtio-scsi-pci,id=scsi0,iothread=io0,num_queues=4,cmd_per_lun=32 \
-drive file=disk.raw,if=none,id=drv0,format=raw,cache=writeback,aio=threads \
-device scsi-hddsim,drive=drv0,bus=scsi0.0,nr_zones=256,pmr_zones=16,zmeta=disk.zmeta

# 2. Fast mode backed by host DRAM (attach to scsi0.0 above; no drive file needed)
-device scsi-hddsim-fast,ram=on,bus=scsi0.0,nr_zones=256,pmr_zones=16

# 3. Fast mode backed by NVMe SSD (attach to scsi0.0 + drv0 above; add head_profile=on for per-head BPI twin)
-device scsi-hddsim-fast,drive=drv0,bus=scsi0.0,nr_zones=256,pmr_zones=16,head_profile=off,zmeta=disk.zmeta
```

Inside the guest, reset an epoch before a workload and read modeled drive busy time afterward:

```bash
hddsim_ctl reset /dev/sda
# ... run filesystem or ZBD workload ...
hddsim_ctl stats /dev/sda --settle
```

## ZFS CMR Special Vdev & Btrfs Evaluation (3× Real-Time HC620 KVM)

Using three real-time `scsi-hddsim` drives (`nr_zones=512, pmr_zones=34`, 1/16× HC620 scale) on mainline Linux `7.2.11` + OpenZFS `2.4.5` (`experiments/zfs/run_zfs_cmr_eval.py`), we evaluated whether routing ZFS metadata onto the HC620's CMR/PMR region (`special` vdev) improves `dm-zoned` performance and compared ZFS directly against Btrfs:

![HC620 ZFS CMR & Btrfs Comparison](results/figures/hc620_zfs_cmr_comparison.png)

| Stack (3× HC620) | Bulk Sync (MiB/s) | Last-Half (MiB/s) | Tree (files/s) | Mixed Churn (s) | Commit p99 / max (ms) | Write Ratio (incl. idle) | Peak Special % | Scrub (s) | Pass? |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **ZFS-A** (whole-disk `dm-zoned`, no special) | 65.8 | 50.4 | 2,243 | 1,387.9 | 21,197 / 39,123 | 5.08× | — | 206.4 | PASS |
| **ZFS-C0** (CMR metadata-only `special`, `0K`) | **81.6** | **72.8** | 2,713 | **212.8** | 1,355 / 2,309 | **3.01×** | **0.20%** | **161.6** | PASS |
| **ZFS-C32** (CMR metadata + `≤32K` `special`) | **82.1** | **73.5** | **3,449** | 228.6 | **1,286 / 2,102** | **3.01×** | 2.92% | **161.7** | PASS |
| **Btrfs-DMZ** (`-m raid1 -d raid5` on `dm-zoned`) | 42.3 | 38.1 | 1,157 | 552.9 | 14,013 / 42,922 | 3.26× | — | 1,078.3 | PASS |
| **Btrfs-DMZ-R1** (`-m raid1 -d raid1` on `dm-zoned`) | 47.0 | 41.8 | 927 | 1,005.0 | 20,370 / 32,529 | 4.55× | — | 238.7 | PASS |
| **Btrfs-Zoned\*** (`-O zoned -m raid1 -d single`, native ZBC) | **200.1** | **224.8** | 1,240 | FAILED | `fsync -> EAGAIN` | 1.00×\* | — | — | FAIL |

- **CMR metadata for ZFS is transformative (`ZFS-C0` vs `ZFS-A`):** Isolating ZFS metadata onto a CMR `special` vdev (`special_small_blocks=0`) cuts Phase 3 `dm-zoned` zone resets by **8.8×** (`247 → 28`/disk), slashing mixed churn time by **6.5×** (`1,388 s → 213 s`), commit p99 latency by **15.6×** (`21.2 s → 1.35 s`), and write amplification from `5.08×` (`10.42×` in churn) to `3.01×`, while lifting sustained bulk ingest by **+44.4%**. **`C0` delivers ~95%+ of `C32`'s benefit at `14.6×` lower CMR space usage** (`0.20%` vs `2.92%`).
- **ZFS vs. Btrfs:** Over `dm-zoned`, `ZFS-C0`/`C32` outperforms Btrfs (`RAID5` and `RAID1`) by `1.7×–1.9×` in bulk ingest, `2.4×–4.7×` in mixed churn, `10×–16×` in commit p99, and `2.3×–2.6×` in sequential verify reads. Native zoned Btrfs (`Btrfs-Zoned`) reaches `200–225 MiB/s` (`1.00×` write ratio) on sequential bulk ingest, but `mkfs.btrfs v6.14` lacks redundant zoned data RAID profiles (`-d single` only) and `fsync()` failed with `EAGAIN` under Phase 3 concurrent churn.

See the full report in [results/zfs/hc620_zfs_cmr_report.md](results/zfs/hc620_zfs_cmr_report.md).

## Further Reading

- [ZFS CMR Special Vdev & Btrfs Report](results/zfs/hc620_zfs_cmr_report.md) — 3× HC620 real-time KVM comparison of ZFS (`A` vs `C0` vs `C32`), Btrfs over `dm-zoned`, and native zoned Btrfs
- [HC620-BTL & 0.1% Intel Optane Translation Layer](docs/btl-optane-design.md) — workload laws, 3-tier `2 MiB` superpage architecture (`14 TB` + `14 GiB` Optane M10 & No-Optane modes), and live KVM evaluation vs. `dm-zoned`
- [Empirical Hardware Findings](docs/hardware-findings.md) — per-head BPI sawtooth, serpentine cylinder bands, `u_PMR = 0.673`, flush-`FUA` revolution slip, and `ABAB` cliff
- [Running & Setup Guide](docs/running.md) — prerequisites, out-of-tree QEMU build, QOM properties (`head_profile=on`), and telemetry fields
- [Model & Device Architecture](docs/architecture.md) — HC620 hardware constants, ZBC layer, and crash-consistency design
- [Reproducing Experiments](experiments/README.md) — calibration, KVM fidelity, and zoned filesystem workflows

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

## Further Reading

- [HC620-BTL & 0.1% Intel Optane Translation Layer](docs/btl-optane-design.md) — workload laws, 3-tier `2 MiB` superpage architecture (`14 TB` + `14 GiB` Optane M10 & No-Optane modes), and live KVM evaluation vs. `dm-zoned`
- [Empirical Hardware Findings](docs/hardware-findings.md) — per-head BPI sawtooth, serpentine cylinder bands, `u_PMR = 0.673`, flush-`FUA` revolution slip, and `ABAB` cliff
- [Running & Setup Guide](docs/running.md) — prerequisites, out-of-tree QEMU build, QOM properties (`head_profile=on`), and telemetry fields
- [Model & Device Architecture](docs/architecture.md) — HC620 hardware constants, ZBC layer, and crash-consistency design
- [Reproducing Experiments](experiments/README.md) — calibration, KVM fidelity, and zoned filesystem workflows

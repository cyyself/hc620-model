# Running the QEMU Emulators & Setup Guide

## Prerequisites & First-Time Setup

- **Model selftest & offline tools (`make`, `make test`)**: Linux host with `gcc`, `libasan`/`libubsan`, and static libc (`libc6-dev` on Debian/Ubuntu, `glibc-static` on Fedora/RHEL).
- **Plots (`make validate`, `experiments/*/plot_*.py`)**: `python3` with `numpy`, `scipy`, and `matplotlib`.
- **QEMU submodule & live KVM guest (`make qemu`, `make verify`)**:
  - `qemu/` is a Git submodule tracking the `hc620-hddsim` branch (based on upstream QEMU `11.1.92`, `9cda597`) with self-contained ZBC SMR device sources in `qemu/hw/scsi/`.
  - All QEMU build artifacts are kept **out-of-tree** in `build/qemu/` so the `qemu/` submodule stays clean:
    ```bash
    git submodule update --init qemu
    make qemu-configure   # configures build/qemu against ../../qemu
    make qemu             # builds build/qemu/qemu-system-x86_64
    ```
  - `vm/build_initramfs.sh` builds a lightweight overlayfs initramfs over the host's `/boot/vmlinuz-7.2.11+deb13-amd64` kernel, `/usr/bin/busybox`, and `/usr/bin/kmod`. Guest ZBD tools (`fio`, `mkfs.f2fs`, `mkzonefs`) are searched first in `third_party/` (if populated locally) and fall back to host `/usr/sbin` and `/usr/bin`.

## Standalone KVM Guest Launcher

`vm/run_kvm_hddsim.sh` boots an 8-vCPU Linux KVM guest (`-accel kvm`) with preloaded `f2fs`, `btrfs`, `zonefs`, and `dm-zoned` modules:

```bash
make all qemu initramfs

# Real-time timing emulation (default; creates 64 GiB sparse image in build/vm/)
HDDSIM_MODE=rt ./vm/run_kvm_hddsim.sh

# Fast mode backed by anonymous host DRAM
HDDSIM_MODE=fast-ram ./vm/run_kvm_hddsim.sh

# Fast mode backed by local NVMe SSD image
HDDSIM_MODE=fast-ssd ./vm/run_kvm_hddsim.sh
```

## QOM Device Properties (`scsi-hddsim` & `scsi-hddsim-fast`)

| Property | Default | Description |
|---|---|---|
| `drive` | — | QEMU `BlockBackend` ID (required unless `ram=on` on `scsi-hddsim-fast`) |
| `ram` | `off` | Use anonymous `MAP_NORESERVE` host DRAM backing (`scsi-hddsim-fast` only) |
| `nr_zones` | `256` | Total 256 MiB zones (`8..52156`; `256` = 64 GiB 5-band radial geometry) |
| `pmr_zones` | `16` | Conventional PMR zones at LBA 0 (`< nr_zones`) |
| `max_open_zones` | `128` | Maximum open sequential-write-required zones (`1..4096`) |
| `ncq_depth` | `32` | Device NCQ SPTF queue depth (`1..32`) |
| `wce` / `rcd` | `on` / `off` | Initial Write Cache Enable and Read Cache Disable mode-page bits |
| `head_profile` | `off` | Enable optional 16-head adaptive BPI, `340`-track serpentine shingle layout, & `1,350 µs` dirty-flush commit (`on`/`off`) |
| `zmeta` | `""` | Path to dual-slot CRC32 zone-metadata persistence file |
| `telemetry` | `""` | Optional host JSONL path written on reset, `--settle`, and shutdown |
| `gate_burst_us` | `180` | Fast-mode burst coalescing window in microseconds (`scsi-hddsim-fast`) |
| `think_cap_ms` | `25` | Maximum guest idle gap charged as virtual think time (`scsi-hddsim-fast`) |

## Guest Telemetry CLI (`hddsim_ctl`)

`hddsim_ctl` reads vendor-specific SCSI `LOG SENSE` pages `0x30` (live) and `0x31` (`--settle`, which drains pending WCE extents in virtual time before reporting):

```bash
hddsim_ctl reset /dev/sda
hddsim_ctl stats /dev/sda --settle          # Human-readable summary
hddsim_ctl stats /dev/sda --settle --json   # JSON output (35 metrics)
```

Key output fields:
- `wall_ms`: Host wall-clock time elapsed since `hddsim_ctl reset`.
- `hw_elapsed_ms` / `hw_settled_ms`: Simulated HC620 completion time before and after draining buffered WCE writes.
- `media_busy_ms`: Non-overlapping actuator busy time (`fg_busy_ms + dst_busy_ms`).
- `fg_seek_ms`, `fg_rot_ms`, `fg_rd_xfer_ms`, `fg_wr_xfer_ms`, `fg_rearm_ms`: Foreground positioning, transfer, and sync-write rearm time.
- `dst_seek_ms`, `dst_rot_ms`, `dst_xfer_ms`: WCE destage seek, rotation, and transfer time.
- `speedup_x`: Evaluation speedup (`hw_settled_ms / wall_ms` with `--settle`).

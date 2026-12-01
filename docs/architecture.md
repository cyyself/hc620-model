# Model & QEMU Device Architecture

## 1. End-to-End Architecture

```mermaid
flowchart LR
    Guest["Linux KVM Guest\n(F2FS / Btrfs / ZoneFS / fio)"] --> VSCSI["virtio-scsi-pci\n(iothread)"]
    VSCSI --> Common["hddsim-common.c\nZBC / SBC / SPC + .zmeta"]
    Common --> Engine["libhddsim (hddsim.c)\n7200 RPM + SPTF + WCE + ZBR"]
    Common --> RT["scsi-hddsim\nQEMUTimer Real-Time Pacing"]
    Common --> Fast["scsi-hddsim-fast\nEvent-Jump Busy-Time Collector"]
    Fast --> DRAM["Host DRAM (ram=on)"]
    Fast --> SSD["Host NVMe SSD (drive=...)"]
    RT --> SSD
```

## 2. Calibrated HC620 Hardware Constants (`libhddsim/`)

`libhddsim` (`hddsim.h`, `hddsim.c`) is a discrete-event simulator calibrated against a physical **14 TB HGST Ultrastar DC HC620** (`ATA HSH721414ALE6M0`, firmware `T240`). See [hardware-findings.md](hardware-findings.md) for the empirical plots behind each mechanism.

| Constant / Mechanism | Calibrated Value | Notes |
|---|---|---|
| **Zone Geometry** | `52,156` × `256 MiB` (`27,344,764,928` sectors) | `524` conventional (PMR) zones `0..523` + `51,632` sequential-write-required (SWR) SMR zones `524..52155` |
| **Sector Sizes** | `512 B` logical / `4,096 B` physical | SWR writes must be 4 KiB-aligned; conventional PMR zones allow 512 B RMW |
| **Spindle & Queue** | `7,200 RPM` (`8.333 ms`/rev), `NCQ = 32` | Shortest-Positioning-Time-First (`SPTF`) scheduling with starvation aging |
| **ZBR Transfer Rate** | `242.2 MiB/s` (OD) → `114.8 MiB/s` (ID) | Circular area-to-radius mapping ($\rho \approx 0.470$); optional `head_profile=on` adds 16-head adaptive BPI (`0.855×–1.091×`, `R² = 0.9998`) & `340`-track serpentine bands |
| **PMR Radial Position** | `u_PMR ≈ 0.673` (67.3% stroke) | Physically co-located with SMR `Zones 38700–41500`; `Zone 523 ↔ Zone 524` averages `15.7 ms`, whereas `PMR ↔ Zone 38984` averages `5.6 ms` |
| **Radial Seek Law** | `1.02 + 6.25*sqrt(du) + 7.20*du` ms | Plus `0.65 ms` head switch and `0.35 ms` write settle |
| **Read Cache & Combine** | `32 × 1 MiB` segments; `128 KiB` gap bridge | Merges contiguous NCQ reads and bridges small forward gaps; unwritten SWR reads (`URSWRZ = 1`) return zeros in `~950 µs` |
| **Write Cache (`WCE = 1`)** | `104 MiB` buffer (`76 MiB` HWM) | Coalesces multi-zone extents, except strict 2-zone `256 KiB` `ABAB` alternation triggers synchronous ping-pong flushes (`~27.1 MiB/s`) |

![Offline 250-Cell Model Parity](../results/figures/libhddsim_offline_parity.png)

## 3. Dual QEMU ZBC Devices & Live KVM Fidelity (`qemu/hw/scsi/`)

Both devices share the SCSI ZBC/SBC/SPC layer in `hddsim-common.c` and differ only in their timing backend:

- **`scsi-hddsim` (`scsi-hddsim.c`)**: Schedules a `QEMU_CLOCK_VIRTUAL` timer for each simulated completion time so the guest observes real HC620 latency and throughput (`Log-R² = 0.9886` vs. physical `/dev/sdc`).
- **`scsi-hddsim-fast` (`scsi-hddsim-fast.c`)**: Completes guest I/O immediately once host DRAM (`ram=on`) or NVMe SSD (`drive=...`) transfer finishes, advancing `libhddsim` via an event-jump virtual clock while excluding host storage latency from guest think time (`Log-R² = 0.9862`, `3.5×–12.2×` speedup).

![Live QEMU KVM Heavy-Load Fidelity](../results/figures/qemu_kvm_fidelity_validation.png)

## 4. Crash-Consistency & Pipelined SWR Ordering

- **Write-Pointer Reservation & Rollback**: Concurrent SWR writes reserve write-pointer space on arrival so `QD > 1` ZBD workloads can pipeline requests. Media state commits only after the host backend write succeeds. If a host write fails (`EIO`), the zone write pointer rolls back, higher-LBA followers fail with `05/21/04` (`UNALIGNED WRITE COMMAND`), and replacement writes wait until overlapping invalidated host DMAs complete.
- **Dual-Slot `.zmeta` Persistence**: File-backed devices store durable zone state in a two-slot CRC32-checked `.zmeta` file. Each slot update runs `fdatasync` only after `blk_aio_flush` succeeds and never advances a zone's durable pointer beyond contiguous flushed host data. Clean VM shutdown (`SIGTERM` / guest `poweroff`) drains buffered WCE writes and persists the updated `.zmeta` state.

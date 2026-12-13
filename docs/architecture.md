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
| **PMR Radial Position** | `u = 0.656 → 0.684` (zones `0 → 523`, inward) | Physically co-located with SMR `Zones 38700–41500`; `Zone 523 ↔ Zone 524` averages `15.7 ms`, whereas `PMR ↔ Zone 38984` averages `5.6 ms`; `Zone 0 ↔ 523` (`7.6 ms`) is farther apart than `0 ↔ 260` (`6.8 ms`), so the zones run linearly inward |
| **Radial Seek Law** | `2.41 + 4.03*sqrt(du) + 8.07*du` ms for `du ≥ 0.034`; below that `0.82 + (t_knee − 0.82)*sqrt(du/0.034)` | Fitted jointly with the read decode delay to the uncached seek pairs (RMS `0.66 ms`) and the QD1–QD32 random-read sweep; plus `0.65 ms` head switch and `0.50 ms` write settle |
| **Read Decode Delay** | `460 µs` | A read can't be scheduled until `460 µs` after it arrives. This sets how fast throughput climbs with queue depth (QD1 `82.5`, QD32 `230` IOPS vs `83` / `236` measured) |
| **Scheduler Aging** | `α = 0.001`, starvation cap `1.5 s` | Matches the drive's QD32 tail (p99 `~590 ms`, max `~1.4–1.5 s`) |
| **Read Cache & Combine** | `32 × 1 MiB` segments; `128 KiB` gap bridge | Merges contiguous NCQ reads and bridges small forward gaps; unwritten SWR reads (`URSWRZ = 1`) return zeros in `~950 µs` |
| **Write Cache (`WCE = 1`)** | `66 MiB` buffer (`52 MiB` HWM), `3,600` CMR extents | Sized from fill curves: the drive absorbs about 3,600 small writes or about 66–75 MiB of large ones before it slows to destage speed. Coalesces multi-zone extents, except strict 2-zone `256 KiB` `ABAB` alternation triggers synchronous ping-pong flushes (`~27.1 MiB/s`); destage picks the nearest extent across up to `128` dirty zones |
| **Cached-Write Admission** | `450 µs` per CMR write, `450 µs` per SMR write command | Serial front-end time to accept each cached write. Caps small cached writes at about `2,000/s` (CMR fill curves) and SMR write commands at `1,500–1,800/s` (block-layer stats) |
| **Cache Flush** | `880 µs` empty; `3.2 ms` after 1–3 dirty extents; journal commit at `≥ 4` | With 4 or more dirty CMR extents the drive commits them in one sequential journal write: `0.76 ms + 0.108 ms` per extent `+` bytes at `159 MiB/s` (flush-vs-n probe on sdg) |

![Offline 250-Cell Model Parity](../results/figures/libhddsim_offline_parity.png)

## 3. Dual QEMU ZBC Devices & Live KVM Fidelity (`qemu/hw/scsi/`)

Both devices share the SCSI ZBC/SBC/SPC layer in `hddsim-common.c` and differ only in their timing backend:

- **`scsi-hddsim` (`scsi-hddsim.c`)**: Schedules a `QEMU_CLOCK_VIRTUAL` timer for each simulated completion time so the guest observes real HC620 latency and throughput (`Log-R² = 0.985` vs. physical `/dev/sdc`).
- **`scsi-hddsim-fast` (`scsi-hddsim-fast.c`)**: Completes guest I/O immediately once host DRAM (`ram=on`) or NVMe SSD (`drive=...`) transfer finishes, advancing `libhddsim` via an event-jump virtual clock while excluding host storage latency from guest think time (`Log-R² = 0.982`, `3.6×` median speedup on the validation cells, up to `12.2×` in filesystem studies).

![Live QEMU KVM Heavy-Load Fidelity](../results/figures/qemu_kvm_fidelity_validation.png)

## 4. Crash-Consistency & Pipelined SWR Ordering

- **Write-Pointer Reservation & Rollback**: Concurrent SWR writes reserve write-pointer space on arrival so `QD > 1` ZBD workloads can pipeline requests. Media state commits only after the host backend write succeeds. If a host write fails (`EIO`), the zone write pointer rolls back, higher-LBA followers fail with `05/21/04` (`UNALIGNED WRITE COMMAND`), and replacement writes wait until overlapping invalidated host DMAs complete.
- **Dual-Slot `.zmeta` Persistence**: File-backed devices store durable zone state in a two-slot CRC32-checked `.zmeta` file. Each slot update runs `fdatasync` only after `blk_aio_flush` succeeds and never advances a zone's durable pointer beyond contiguous flushed host data. Clean VM shutdown (`SIGTERM` / guest `poweroff`) drains buffered WCE writes and persists the updated `.zmeta` state.

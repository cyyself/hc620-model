# Three-drive comparison (2026-12-09)

Three 14 TB HC620 host-managed SMR drives measured side by side on the same host
(Proxmox LXC container, fio 3.33, `zonemode=zbd`). Every test ran on one drive
at a time, interleaved across drives, so all three saw the same conditions.

| Drive | Model string | Firmware |
|---|---|---|
| `sdf` | `HGST HSH721414AL` | `T10B` |
| `sdg` | `HGST HSH721414AL` | `T10B` |
| `sdh` | `HSH721414ALE6M0` | `T240` (same firmware as the calibration drive) |

Scripts: [`experiments/hardware/three_disk/`](../../../experiments/hardware/three_disk/).
Both test scripts are destructive. They check that each target is a host-managed
disk of 27344764928 sectors with no holders, then reset zones and overwrite data.

## Files

- `diskcmp/`: raw fio JSON from `disk_compare.sh`.
  - `seqw_z*` / `seqr_z*`: 256 MiB sequential write, then read, at 24 zones from 524 to 52155 (1 MiB, QD4).
  - `rr_full_qd{1,32}`: full-stroke 4 KiB random read.
  - `conv_*`: 4 KiB random read/write and 1 MiB sequential on the first 8 GiB of the conventional (CMR) zones.
  - `conc_*`: all three drives at once, 4 GiB sequential at mid-stroke.
  - `seq_curve.json`: the per-zone sequential table, in MB/s.
- `cmrrw/`: raw fio JSON from `cmr_randwrite.sh`. 4 KiB random writes in the CMR area, 3 rounds with the drive order rotated each round: 8 GiB span at QD1 and QD32, the whole 131 GiB CMR area at QD1, and 8 GiB with `fsync=1`.
- `summary.txt`, `cmr_randwrite_summary.txt`: output of `summarize.py` and `cmr_summary.py` on the files above.

Added on 2026-12-13 for the second recalibration (section 8 of
[`docs/hardware-findings.md`](../../../docs/hardware-findings.md)):

- `cache_probe/{sdh,sdf}/`: fio JSON from `cache_probe.sh`.
  - `fill_<bs>_qd{1,32}.json`: random writes over 4 GiB of CMR, 4 KiB–1 MiB.
  - `sync.jsonl`: the time of the sync after each fill and burst.
  - `burst_*.json`: bursts of n writes, then a sync.
  - `rr_qd*.json`: the full-stroke random-read queue-depth sweep (QD 1–32) with latency percentiles.
- `cache_probe/fill_per_second.json`: completions and median latency per second for every fill. It is taken from the per-IO logs, which stay on the test host.
- `flush_probe/`: from `flush_probe.sh` on sdg.
  - `flush_vs_n_sdg.jsonl`: flush time after n dirty writes of 4, 64 and 256 KiB, and after idle gaps.
  - `after_flush.json`, `after_idle.json`: random reads right after a flush and after an idle gap.
- `stall_probe/qd1_randrw_sdg.json`: from `stall_probe.sh`. QD1 random read/write on a clean cache, with read and write sizes varied separately. For each case it gives the count, p50, p99, max, and the number of requests over 100 ms.
- `matrix_rerun/`: the 250-cell matrix rerun on sdh and sdf (`hc620_heavy_matrix.py --any-hc620 --matrix-only`).
  - Each cell now carries `device_stats`, the block-layer request and merge counters.
  - `matrix_bw_three_runs.json` lists each cell's bandwidth on sdc, sdh and sdf.
  - `*.log` are the console logs.

## Result

All three drives perform the same within about 2%, with one exception: in
cached 4 KiB random writes to the CMR area, `sdh` is about 6% faster and has
lower p99 latency.

| Test | sdf | sdg | sdh |
|---|---|---|---|
| Sequential read, mean of 24 zones (MB/s) | 194.4 | 194.6 | 193.9 |
| Sequential write, mean of 24 zones (MB/s) | 193.7 | 194.1 | 193.0 |
| Full-stroke random read QD1 / QD32 (IOPS) | 83.8 / 234.3 | 83.0 / 238.5 | 83.1 / 236.2 |
| CMR random read QD1 / QD32 (IOPS) | 168.8 / 596.6 | 169.8 / 575.5 | 166.3 / 569.0 |
| CMR random write, 8 GiB QD1, 3-round avg (IOPS) | 542.7 | 550.4 | 584.0 |
| CMR random write, whole CMR area QD1 (IOPS) | 553.8 | 550.6 | 578.6 |
| CMR random write, `fsync=1` (IOPS) | 103.1 | 102.1 | 106.2 |

Individual zones differ by up to about 15% from drive to drive (zone 29706: 189.6 vs 163.8 MB/s), most likely because each
drive's heads have different densities. The averages over the stroke are the same.
`sdh` is the only drive on `T240`, so its random-write lead may come from the
firmware, but these tests don't prove that.

How these numbers compare with the model: see [`docs/explainer/`](../../../docs/explainer/)
and section 6 of [`docs/hardware-findings.md`](../../../docs/hardware-findings.md).

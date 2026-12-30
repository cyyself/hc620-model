# Reproducing Experiments & Figures

Recorded datasets and plots live in `results/` (`hardware/`, `calibration/`, `kvm/`, `filesystems/`, and `figures/`) so you can inspect all findings without a physical HC620 drive. Note that re-running the commands below overwrites the corresponding JSON/PNG outputs under `results/`.

## 1. Offline Parameter Fitting & 250-Cell Validation (No VM or Drive Required)

```bash
# Refit physics parameters into results/calibration/hc620_fitted_params.json
# and regenerate hardware characterization & mechanism figures in results/figures/
python3 experiments/calibration/fit_parameters.py
python3 experiments/calibration/plot_hardware_findings.py

# Re-run 250-cell (125 PMR + 125 SMR) validation and regenerate libhddsim_offline_parity.png
make validate
```

## 2. Live QEMU (`-accel kvm`) Fidelity & Filesystem Studies (Local KVM)

```bash
make all qemu initramfs

# Live KVM heavy-load fio validation (Real-Time, Fast-DRAM, Fast-SSD)
python3 experiments/kvm/run_qemu_kvm_validation.py
python3 experiments/kvm/plot_qemu_kvm_validation.py

# Zoned filesystem design-space sweep (F2FS, Btrfs, ZoneFS, Ext4-PMR)
python3 experiments/filesystems/run_fs_research.py
python3 experiments/filesystems/plot_fs_research.py

# HC620-BTL workload laws, 14 TB scale/ablations, and live KVM + Optane evaluation
gcc -O2 -Wall -Wextra experiments/btl/study_hdd_fs_workloads.c libhddsim/hddsim.c -lm -o build/bin/study_hdd_fs_workloads
./build/bin/study_hdd_fs_workloads results/btl/workload_characterization.json
gcc -O2 -Wall -Wextra experiments/btl/bench_14tb_scale.c btl/btl.c libhddsim/hddsim.c -lm -o build/bin/bench_14tb_scale
./build/bin/bench_14tb_scale results/btl/btl_14tb_and_ablations.json
OPTANE_DEV=/dev/nvme2n1p1 python3 experiments/btl/run_kvm_btl_eval.py
python3 experiments/btl/plot_btl_architecture.py
python3 experiments/btl/plot_btl_research.py
# ZFS CMR special vdev (A / C0 / C32) vs. Btrfs on 3x real-time HC620 KVM (requires OpenZFS built in build/zfs-*)
gcc -O2 -Wall -Wextra experiments/zfs/zfs_bench_worker.c -lpthread -lcrypto -o build/bin/zfs_bench_worker
python3 experiments/zfs/run_zfs_cmr_eval.py --scale full --trials A1,C0-1,C32-1,BTRFS_DMZ-1,BTRFS_DMZ_R1-1,BTRFS_ZONED-1 --parallel 2
python3 experiments/zfs/plot_zfs_cmr_results.py
```

## 3. Physical HC620 Hardware Probes & Trace Replay (Destructive to Target Drive)

> **Warning:** Hardware characterization C probes in `experiments/hardware/` and `experiments/filesystems/run_remote_fs_replay.sh` overwrite zones on the target ZBC drive.

- `tools/replay_hc620_trace.c` (`--real-sdc`) and `experiments/filesystems/run_remote_fs_replay.sh` (`HC620_SSH_HOST=user@host`) check `/sys/block/sdc/device/model == HSH721414ALE6M0` and `/sys/block/sdc/size == 27344764928` before opening `/dev/sdc`.
- Because model and sector count cannot distinguish two identical HC620 drives, **always verify the intended target by serial number / `/dev/disk/by-id` (`smartctl -i` or `lsblk -o NAME,SERIAL,WWN,MOUNTPOINT`) and confirm it is unused** before running any script in `experiments/hardware/` or `run_remote_fs_replay.sh`.
- `experiments/hardware/hc620_heavy_matrix.py` runs the 250-cell fio matrix behind `make validate`:
  - `--any-hc620 --dev /dev/sdX` targets a drive other than `sdc`. The drive must report `HSH721414` with 27344764928 sectors and no holders.
  - `--matrix-only` stops after the two matrices.
  - `--lat-log-dir DIR` saves per-IO fio latency logs.
  - Every cell records the block-layer counters (`device_stats`), so host merging is visible.
- `experiments/hardware/three_disk/` holds the multi-drive scripts. Each takes the disk name as its argument and is destructive.
  - `disk_compare.sh` and `cmr_randwrite.sh`: the side-by-side comparison.
  - `cache_probe.sh`: write-cache fill curves, bursts, and the queue-depth sweep.
  - `flush_probe.sh`: flush cost vs dirty extents, and idle destage.
  - `stall_probe.sh`: QD1 mixed read/write on a clean cache.
  - Results and what each file holds: [`results/hardware/three_disk/README.md`](../results/hardware/three_disk/README.md).

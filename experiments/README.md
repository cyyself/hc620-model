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
```

## 3. Physical HC620 Hardware Probes & Trace Replay (Destructive to Target Drive)

> **Warning:** Hardware characterization C probes in `experiments/hardware/` and `experiments/filesystems/run_remote_fs_replay.sh` overwrite zones on the target ZBC drive.

- `tools/replay_hc620_trace.c` (`--real-sdc`) and `experiments/filesystems/run_remote_fs_replay.sh` (`HC620_SSH_HOST=user@host`) check `/sys/block/sdc/device/model == HSH721414ALE6M0` and `/sys/block/sdc/size == 27344764928` before opening `/dev/sdc`.
- Because model and sector count cannot distinguish two identical HC620 drives, **always verify the intended target by serial number / `/dev/disk/by-id` (`smartctl -i` or `lsblk -o NAME,SERIAL,WWN,MOUNTPOINT`) and confirm it is unused** before running any script in `experiments/hardware/` or `run_remote_fs_replay.sh`.

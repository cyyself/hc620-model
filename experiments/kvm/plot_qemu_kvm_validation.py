#!/usr/bin/env python3
"""
Generates plots/qemu_kvm_fidelity_validation.png comparing Live QEMU (-accel kvm)
scsi-hddsim (Real-Time), scsi-hddsim-fast (DRAM ram=on), and scsi-hddsim-fast (NVMe SSD)
against measured Real /dev/sdc (HGST HC620 14TB) across PMR, SMR ZBD, Radial ZBR, and Open Zones.
"""
import json
import pathlib
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = pathlib.Path(__file__).resolve().parents[2]
hw = json.loads((ROOT / "results/hardware/hc620_heavy_results.json").read_text())
kvm = json.loads((ROOT / "results/kvm/qemu_kvm_validation.json").read_text())

pmr_hw = {(r["read_ratio"], r["bs"], r["qd"]): r["total_bw_mib_s"] for r in hw["pmr_matrix"]}
smr_hw = {(r["read_ratio"], r["bs"], r["qd"]): r["total_bw_mib_s"] for r in hw["smr_zbd_matrix"]}
oz_hw  = {r["max_open_zones"]: r["total_bw_mib_s"] for r in hw["open_zone_heavy"]}
rad_hw = {(r["region"], r["workload"]): r["total_bw_mib_s"] for r in hw["radial_heavy"]}

fig, axes = plt.subplots(2, 2, figsize=(15, 11.5))
fig.suptitle(
    "Live QEMU (-accel kvm) Block-Device Fidelity vs. Real HGST HC620 (14TB ZBC SMR HDD)\n"
    "scsi-hddsim (Real-Time) & scsi-hddsim-fast (DRAM ram=on / Local NVMe SSD)",
    fontsize=13.5, fontweight="bold"
)

# Panel A: Live KVM PMR + SMR ZBD Matrix Parity (34 Heavy fio Cells x 3 QEMU Modes vs Real /dev/sdc)
ax = axes[0, 0]
for mode_key, marker, col, lbl in [
    ("realtime", "o", "#1f77b4", "scsi-hddsim (Real-Time)"),
    ("fast_ram", "s", "#2ca02c", "scsi-hddsim-fast (DRAM)"),
    ("fast_ssd", "^", "#ff7f0e", "scsi-hddsim-fast (SSD)"),
]:
    xs, ys = [], []
    for c in kvm[mode_key]["pmr_cells"]:
        xs.append(pmr_hw[(c["read_ratio"], c["bs"], c["qd"])])
        ys.append(c["bw_mib_s"])
    for c in kvm[mode_key]["smr_cells"]:
        xs.append(smr_hw[(c["read_ratio"], c["bs"], c["qd"])])
        ys.append(c["bw_mib_s"])
    sm = kvm["summary_vs_real_hc620"][mode_key]
    ax.loglog(xs, ys, marker, alpha=0.80, markersize=6.5, color=col,
              label=f"{lbl} (Log-R²={sm['combined_log_r2']:.3f}, PMR/SMR MedAPE={sm['pmr_median_ape_pct']:.1f}%/{sm['smr_median_ape_pct']:.1f}%)")

lims = [0.35, 250.0]
ax.plot(lims, lims, "k--", lw=1.3, label="1:1 Ideal Parity")
ax.fill_between(lims, [l * 0.78 for l in lims], [l * 1.22 for l in lims], color="gray", alpha=0.14, label="±22% Band")
ax.set_xlim(lims); ax.set_ylim(lims)
ax.set_xlabel("Real HC620 /dev/sdc Throughput (MiB/s)")
ax.set_ylabel("Live QEMU (-accel kvm) Throughput (MiB/s)")
ax.set_title("A. Live KVM PMR + SMR ZBD Heavy Matrix Parity (R/W × QD × BS)")
ax.grid(True, which="both", alpha=0.3)
ax.legend(fontsize=7.6, loc="upper left")

# Panel B: Multi-Open-Zone Scaling K = 1..128 (64 KiB QD=32 ZBD RandWrite — Capturing K=2 Dip & K>16 Decay!)
ax = axes[0, 1]
ks = [1, 2, 4, 8, 16, 32, 64, 128]
xk = np.arange(len(ks))
ax.plot(xk, [oz_hw[k] for k in ks], "ko-", lw=2.4, markersize=7.5, label="Real /dev/sdc (HC620)")
for mode_key, ls, col, lbl in [
    ("realtime", "s-",  "#1f77b4", "scsi-hddsim (Real-Time)"),
    ("fast_ram", "^--", "#2ca02c", "scsi-hddsim-fast (DRAM)"),
    ("fast_ssd", "v:",  "#ff7f0e", "scsi-hddsim-fast (SSD)"),
]:
    mp = {c["max_open_zones"]: c["bw_mib_s"] for c in kvm[mode_key]["open_zone_cells"]}
    ax.plot(xk, [mp[k] for k in ks], ls, lw=1.9, markersize=6.5, color=col, label=lbl)
ax.set_xticks(xk)
ax.set_xticklabels([str(k) for k in ks])
ax.set_xlabel("Concurrent Open SMR Zones (max_open_zones = K)")
ax.set_ylabel("Sustained ZBD Write Throughput (MiB/s)")
ax.set_title("B. Multi-Open-Zone Scaling (K=1..128, 64KiB QD=32 ZBD RandWrite)")
ax.grid(True, alpha=0.3)
ax.legend(fontsize=8)

# Panel C: Radial ZBR Sequential Read & Write Across Platter Regions (PMR @ u=0.673, SMR OD, SMR Mid, SMR ID)
ax = axes[1, 0]
regs = ["PMR", "SMR_OD", "SMR_MID", "SMR_ID"]
rlabels = ["PMR\n(u=0.673)", "SMR OD\n(f=0.001)", "SMR Mid\n(f=0.500)", "SMR ID\n(f=0.999)"]
xr = np.arange(len(regs))
w = 0.19
hw_sr = [rad_hw[(rg, "seqread_256k_qd32")] for rg in regs]
rt_map = {(c["region"], c["workload"]): c["bw_mib_s"] for c in kvm["realtime"]["radial_cells"]}
rm_map = {(c["region"], c["workload"]): c["bw_mib_s"] for c in kvm["fast_ram"]["radial_cells"]}
sd_map = {(c["region"], c["workload"]): c["bw_mib_s"] for c in kvm["fast_ssd"]["radial_cells"]}

ax.bar(xr - 1.5*w, hw_sr, w, color="#222222", label="Real /dev/sdc SeqRead")
ax.bar(xr - 0.5*w, [rt_map[(rg, "seqread_256k_qd32")] for rg in regs], w, color="#1f77b4", label="scsi-hddsim RT SeqRead")
ax.bar(xr + 0.5*w, [rm_map[(rg, "seqread_256k_qd32")] for rg in regs], w, color="#2ca02c", label="Fast-DRAM SeqRead")
ax.bar(xr + 1.5*w, [sd_map[(rg, "seqread_256k_qd32")] for rg in regs], w, color="#ff7f0e", label="Fast-SSD SeqRead")
ax.set_xticks(xr)
ax.set_xticklabels(rlabels, fontsize=8.5)
ax.set_ylabel("256KiB QD=32 Sequential Read BW (MiB/s)")
ax.set_title("C. Live KVM Radial ZBR Velocity Across PMR, OD, Mid, and ID")
ax.grid(True, axis="y", alpha=0.3)
ax.legend(fontsize=8)

# Panel D: Live KVM NCQ Queue-Depth Scaling (4 KiB Pure Read QD = 1, 16, 32, 64 — Demonstrating NCQ=32 Saturation!)
ax = axes[1, 1]
qds = [1, 16, 32, 64]
xq = np.arange(len(qds))
hw_pmr_qd = [hw_r["total_iops"] for q in qds for hw_r in hw["pmr_matrix"] if hw_r["read_ratio"] == 100 and hw_r["bs"] == "4k" and hw_r["qd"] == q]
hw_smr_qd = [hw_r["total_iops"] for q in qds for hw_r in hw["smr_zbd_matrix"] if hw_r["read_ratio"] == 100 and hw_r["bs"] == "4k" and hw_r["qd"] == q]

def get_qd_iops(mode_k, tbl_k):
    mp = {(c["read_ratio"], c["bs"], c["qd"]): c["iops"] for c in kvm[mode_k][tbl_k]}
    return [mp[(100, "4k", q)] for q in qds]

ax.plot(xq, hw_smr_qd, "ko-", lw=2.3, markersize=7, label="Real /dev/sdc SMR (OD)")
ax.plot(xq, get_qd_iops("realtime", "smr_cells"), "s-", lw=1.9, color="#1f77b4", label="scsi-hddsim RT SMR")
ax.plot(xq, get_qd_iops("fast_ssd", "smr_cells"), "^--", lw=1.7, color="#ff7f0e", label="Fast-SSD SMR")
ax.plot(xq, hw_pmr_qd, "kd:", lw=2.1, markersize=6.5, label="Real /dev/sdc PMR")
ax.plot(xq, get_qd_iops("realtime", "pmr_cells"), "o:", lw=1.8, color="#2ca02c", label="scsi-hddsim RT PMR")
ax.plot(xq, get_qd_iops("fast_ram", "pmr_cells"), "v-.", lw=1.7, color="#9467bd", label="Fast-DRAM PMR")

ax.set_xticks(xq)
ax.set_xticklabels([f"QD={q}" for q in qds], fontsize=9)
ax.set_ylabel("Random 4 KiB Read IOPS")
ax.set_title("D. Live KVM NCQ SPTF Queue-Depth Scaling & Saturation @ NCQ=32")
ax.grid(True, alpha=0.3)
ax.legend(fontsize=7.8, ncol=2, loc="lower right")

plt.tight_layout(rect=[0, 0, 1, 0.94])
out_png = ROOT / "results/figures/qemu_kvm_fidelity_validation.png"
plt.savefig(out_png, dpi=160)
print(f"Saved {out_png}")

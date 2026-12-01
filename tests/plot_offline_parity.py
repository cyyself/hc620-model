#!/usr/bin/env python3
import json
import math
import numpy as np
from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parents[1]
hw_heavy = json.load(open(ROOT / "results/hardware/hc620_heavy_results.json"))
hw_phys = json.load(open(ROOT / "results/hardware/hc620_physics_results.json"))
hw_seek = json.load(open(ROOT / "results/hardware/hc620_uncached_seek.json"))
sim = json.load(open(ROOT / "results/calibration/hddsim_offline_validation.json"))

pmr_hw = {(r["read_ratio"], r["bs"], r["qd"]): r for r in hw_heavy["pmr_matrix"]}
pmr_sim = {(r["read_ratio"], r["bs"], r["qd"]): r for r in sim["pmr_matrix"]}
smr_hw = {(r["read_ratio"], r["bs"], r["qd"]): r for r in hw_heavy["smr_zbd_matrix"]}
smr_sim = {(r["read_ratio"], r["bs"], r["qd"]): r for r in sim["smr_matrix"]}

def calc_stats(hw_dict, sim_dict, label):
    hw_bws, sim_bws = [], []
    hw_iops, sim_iops = [], []
    ape_list = []
    for k, h in hw_dict.items():
        if k not in sim_dict:
            continue
        s = sim_dict[k]
        hb = h["total_bw_mib_s"]
        sb = s["total_bw_mib_s"]
        hw_bws.append(hb)
        sim_bws.append(sb)
        hw_iops.append(h["total_iops"])
        sim_iops.append(s["total_iops"])
        if hb > 0.01:
            ape_list.append(abs(sb - hb) / hb * 100.0)
    hw_bws = np.array(hw_bws)
    sim_bws = np.array(sim_bws)
    corr = np.corrcoef(hw_bws, sim_bws)[0, 1]
    r2_log = np.corrcoef(np.log10(hw_bws + 1e-3), np.log10(sim_bws + 1e-3))[0, 1] ** 2
    mape = float(np.mean(ape_list))
    med_ape = float(np.median(ape_list))
    print(f"[{label}] N={len(hw_bws)} | Pearson r={corr:.4f} | Log-R^2={r2_log:.4f} | Median APE={med_ape:.2f}% | Mean APE={mape:.2f}%")
    return hw_bws, sim_bws, np.array(hw_iops), np.array(sim_iops), corr, r2_log, med_ape, mape

pmr_res = calc_stats(pmr_hw, pmr_sim, "PMR 125-Cell Heavy Matrix")
smr_res = calc_stats(smr_hw, smr_sim, "SMR ZBD 125-Cell Heavy Matrix")

fig, axes = plt.subplots(2, 2, figsize=(14, 11))
fig.suptitle("HGST Ultrastar DC HC620 (14TB ZBC SMR HDD) — Real Hardware vs. libhddsim Physics Engine", fontsize=14, fontweight="bold")

# Panel 1: ZBR Radial Bandwidth (Real 14TB vs Compact 64GiB Mapped Zones)
ax = axes[0, 0]
smr_prof = [x for x in hw_phys["radial_zbr"] if x["zone"] >= 524]
f_hw = [(x["zone"] - 524) / 51631.0 for x in smr_prof]
ax.plot(f_hw, [x["read_mib_s"] for x in smr_prof], "o-", color="#1f77b4", label="Real HC620 Seq Read")
ax.plot(f_hw, [x["write_mib_s"] for x in smr_prof], "s--", color="#ff7f0e", label="Real HC620 Seq Write")
band_fracs = [0.001, 0.242, 0.500, 0.745, 0.999]
sim_smr_bands = [sim["zbr_bands"][3], sim["zbr_bands"][4], sim["zbr_bands"][5], sim["zbr_bands"][6], sim["zbr_bands"][8]]
ax.scatter(band_fracs, [b["read_mib_s"] for b in sim_smr_bands], marker="^", s=95, color="#0b3c68", zorder=5, label="libhddsim Compact Read")
ax.scatter(band_fracs, [b["write_mib_s"] for b in sim_smr_bands], marker="v", s=95, color="#a63603", zorder=5, label="libhddsim Compact Write")
ax.axhline(hw_phys["radial_zbr"][0]["read_mib_s"], color="gray", linestyle=":", label="Real PMR Read (~150 MiB/s @ u=0.673)")
ax.set_xlabel("Normalized SMR Stroke (0 = OD Zone 524, 1 = ID Zone 52155)")
ax.set_ylabel("Throughput (MiB/s)")
ax.set_title("A. Circular ZBR Linear Velocity & Compact 5-Band Mapping")
ax.grid(True, alpha=0.3)
ax.legend(fontsize=8)

# Panel 2: Uncached Seek & PMR Radial Triangulation
ax = axes[0, 1]
hw_seek_map = {
    "OD<->OD": 5.56,
    "OD<->Q1": 8.95,
    "OD<->Mid": 11.96,
    "OD<->74%": 14.95,
    "OD<->ID": 18.61,
    "PMR<->OD": 15.65,
    "PMR<->74%": 6.42,
    "PMR<->ID": 10.90,
}
labels = [x["pair"] for x in sim["seek_pairs"]]
sim_ms = [x["mean_ms"] for x in sim["seek_pairs"]]
real_ms = [hw_seek_map[l] for l in labels]
x = np.arange(len(labels))
w = 0.36
ax.bar(x - w/2, real_ms, w, label="Real HC620 (512MB Uncached)", color="#2ca02c")
ax.bar(x + w/2, sim_ms, w, label="libhddsim (Cyl+Head+Spindle)", color="#98df8a", edgecolor="#1b611b")
ax.set_xticks(x)
ax.set_xticklabels(labels, rotation=30, ha="right", fontsize=8.5)
ax.set_ylabel("Mean Random 4K Read Latency (ms)")
ax.set_title("B. 2D Seek + Rotational Latency & Hidden PMR Placement (u=0.673)")
ax.grid(True, axis="y", alpha=0.3)
ax.legend(fontsize=8.5)

# Panel 3: PMR 125-Cell Heavy Matrix Log-Log Parity
ax = axes[1, 0]
ax.loglog(pmr_res[0], pmr_res[1], "o", alpha=0.75, color="#1f77b4", label=f"PMR 125 Cells (r={pmr_res[4]:.3f}, MedAPE={pmr_res[6]:.1f}%)")
lims = [0.4, 200.0]
ax.plot(lims, lims, "k--", lw=1.2, label="1:1 Ideal Parity")
ax.fill_between(lims, [l * 0.8 for l in lims], [l * 1.2 for l in lims], color="gray", alpha=0.15, label="±20% Band")
ax.set_xlim(lims); ax.set_ylim(lims)
ax.set_xlabel("Real HC620 Throughput (MiB/s)")
ax.set_ylabel("libhddsim Throughput (MiB/s)")
ax.set_title("C. PMR Heavy Matrix (5 Ratios × 5 QDs × 5 Block Sizes)")
ax.grid(True, which="both", alpha=0.3)
ax.legend(fontsize=8.5)

# Panel 4: SMR ZBD 125-Cell Heavy Matrix Log-Log Parity
ax = axes[1, 1]
ax.loglog(smr_res[0], smr_res[1], "s", alpha=0.75, color="#d62728", label=f"SMR ZBD 125 Cells (r={smr_res[4]:.3f}, MedAPE={smr_res[6]:.1f}%)")
lims2 = [0.4, 300.0]
ax.plot(lims2, lims2, "k--", lw=1.2, label="1:1 Ideal Parity")
ax.fill_between(lims2, [l * 0.8 for l in lims2], [l * 1.2 for l in lims2], color="gray", alpha=0.15, label="±20% Band")
ax.set_xlim(lims2); ax.set_ylim(lims2)
ax.set_xlabel("Real HC620 ZBD Throughput (MiB/s)")
ax.set_ylabel("libhddsim ZBD Throughput (MiB/s)")
ax.set_title("D. SMR ZBD Heavy Matrix (5 Ratios × 5 QDs × 5 Block Sizes)")
ax.grid(True, which="both", alpha=0.3)
ax.legend(fontsize=8.5)

plt.tight_layout(rect=[0, 0, 1, 0.96])
out_png = ROOT / "results/figures/libhddsim_offline_parity.png"
plt.savefig(out_png, dpi=160)
print("Saved", out_png)

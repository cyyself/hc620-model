#!/usr/bin/env python3
"""
Generates focused, human-readable hardware mechanism figures for docs/hardware-findings.md
from recorded /dev/sdc datasets in results/hardware/:
  1. results/figures/hc620_serpentine_and_heads.png
  2. results/figures/hc620_pmr_and_flush_slip.png
"""
import json
import os
from pathlib import Path
import numpy as np

os.environ.setdefault("MPLCONFIGDIR", "/tmp/mpl_hc620")
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parents[2]
DATA = ROOT / "results/hardware"
FIGS = ROOT / "results/figures"
FIGS.mkdir(parents=True, exist_ok=True)


def main():
    phys = json.loads((DATA / "hc620_physics_results.json").read_text())
    useek = json.loads((DATA / "hc620_uncached_seek.json").read_text())
    serp = json.loads((DATA / "hc620_head_serpentine.json").read_text())
    fitted = json.loads((ROOT / "results/calibration/hc620_fitted_params.json").read_text())

    # =========================================================================
    # FIGURE 1: Per-Head Adaptive BPI, Single-Surface Zones & Serpentine Bands
    # =========================================================================
    fig, axes = plt.subplots(2, 2, figsize=(14.5, 10.2))
    fig.suptitle(
        "Inside the 14 TB HGST HC620 Platter Stack: Single-Surface SMR Zones, Per-Head BPI & Serpentine Bands",
        fontsize=13.5, fontweight="bold"
    )

    # Panel A: Intra-Zone Uniformity (Zone 15000 8x32MiB) vs Consecutive-Zone Head Steps (38984..39015)
    ax = axes[0, 0]
    coloc = serp["consecutive_windows"]["coloc_38984_39015"]
    cz_idx = np.arange(len(coloc))
    c_read = [r["read_mib_s"] for r in coloc]
    c_write = [r["write_mib_s"] for r in coloc]
    ax.step(cz_idx, c_read, where="mid", lw=2.1, color="#1f77b4",
            label="32 Consecutive Zones (38984..39015) Read")
    ax.plot(cz_idx, c_read, "o", markersize=4, color="#1f77b4")
    ax.step(cz_idx, c_write, where="mid", lw=1.6, ls="--", color="#ff7f0e",
            label="32 Consecutive Zones (38984..39015) Write")

    intra = serp["intrazone_15000_sub32m_mib_s"]
    ax.plot(np.arange(len(intra)), intra, "s-", lw=2.2, color="#2ca02c", markersize=5,
            label="Inside Single Zone 15000 (8 × 32 MiB slices: ±0.2 MiB/s)")
    ax.annotate("+25.6% jump\nacross 3 zones!", xy=(11, c_read[11]), xytext=(14.5, 182),
                arrowprops=dict(arrowstyle="->", color="#b2182b", lw=1.4),
                fontsize=8.5, fontweight="bold", color="#b2182b")
    ax.set_xlabel("Zone Step Index / 32 MiB Intra-Zone Slice Index")
    ax.set_ylabel("Sustained Sequential Throughput (MiB/s)")
    ax.set_title("A. Flat Within One Zone vs. Discrete Head Steps Across Zones")
    ax.set_ylim(130, 196)
    ax.grid(True, alpha=0.3)
    ax.legend(fontsize=8, loc="lower right")

    # Panel B: OD vs Mid (Media Cache) vs 74% Consecutive Zone Sweeps
    ax = axes[0, 1]
    od_rows = serp["consecutive_windows"]["od_524_571"]
    mid_rows = serp["consecutive_windows"]["mid_14984_15031"]
    ax.plot(np.arange(len(od_rows)), [1e6 / r["read_p50_us"] for r in od_rows],
            "o-", markersize=3.5, lw=1.8, color="#1f77b4",
            label="OD Zones 524..571 (~2.8 zones/head run)")
    ax.plot(np.arange(len(mid_rows)), [1e6 / r["read_p50_us"] for r in mid_rows],
            "s--", markersize=3.5, lw=1.5, color="#9467bd",
            label="Zones 14984..15031 (32 MiB staged in OD Media Cache)")
    ax.axhline(177.5, color="#d62728", ls=":", lw=1.8,
               label="Zone 15000 Full 256 MiB Native SMR Rate (177.5 MiB/s)")
    ax.plot(np.arange(len(coloc)), [1e6 / r["read_p50_us"] for r in coloc],
            "^-.", markersize=3.8, lw=1.7, color="#2ca02c",
            label="74% Zones 38984..39015 (~1.7 zones/head run)")
    ax.set_xlabel("Consecutive Zone Offset Within Window (j = 0..47)")
    ax.set_ylabel("Median Track Transfer Rate (1 MiB / p50, MiB/s)")
    ax.set_title("B. Serpentine Head Runs (OD → 74%) & Media-Cache Staging")
    ax.set_ylim(108, 248)
    ax.grid(True, alpha=0.3)
    ax.legend(fontsize=7.8, loc="lower right", framealpha=0.92)

    # Panel C: Intra-Band Electronic Head Switch Positioning (Zone 14984 <-> 14984 + dz)
    ax = axes[1, 0]
    adj = serp["adjacent_zone_seeks_14984"]
    dz = [r["dz"] for r in adj]
    mean_ms = [r["mean_us"] / 1000.0 for r in adj]
    p50_ms = [r["p50_us"] / 1000.0 for r in adj]
    min_ms = [r["min_us"] / 1000.0 for r in adj]
    ax.plot(dz, mean_ms, "o-", lw=1.9, markersize=4, color="#1f77b4", label="Measured Mean Latency (ms)")
    ax.plot(dz, p50_ms, "s--", lw=1.4, markersize=3.5, color="#ff7f0e", label="Measured Median p50 (ms)")
    ax.plot(dz, min_ms, "^-", lw=1.8, markersize=4, color="#2ca02c",
            label="Measured Min Latency (~0.29 ms pure head switch!)")
    ax.axhline(4.167, color="#555555", ls=":", lw=1.5, label="Half Platter Revolution (4.17 ms @ 7200 RPM)")
    ax.set_xlabel("Zone Distance Δz from Zone 14984 (1..36 zones = up to 9 GiB)")
    ax.set_ylabel("Uncached 4 KiB Random Read Latency (ms)")
    ax.set_title("C. Zero-Seek Electronic Head Switching Inside a 36-Zone Cylinder Band")
    ax.set_ylim(0, 7.5)
    ax.grid(True, alpha=0.3)
    ax.legend(fontsize=8, loc="upper right")

    # Panel D: Calibrated 16-Head Factory BPI Scale Factors
    ax = axes[1, 1]
    scales = fitted["head_serpentine_profile"]["head_bpi_scale"]
    heads = np.arange(16)
    colors = ["#d62728" if s < 0.94 else ("#2ca02c" if s > 1.04 else "#1f77b4") for s in scales]
    ax.bar(heads, scales, color=colors, edgecolor="#222222", linewidth=0.6, alpha=0.9)
    ax.axhline(1.0, color="#111111", ls="--", lw=1.4, label="Drive-Mean BPI (1.000×)")
    ax.set_xticks(heads)
    ax.set_xticklabels([f"H{h}" for h in heads], fontsize=8.5)
    ax.set_ylim(0.80, 1.14)
    ax.set_xlabel("Physical Recording Head Index (8 Platters = 16 Heads)")
    ax.set_ylabel("Relative Linear Bit Density Multiplier (m_h)")
    ax.set_title("D. Calibrated 16-Head Adaptive BPI Profile (head_profile=on)")
    ax.grid(True, axis="y", alpha=0.3)
    ax.legend(fontsize=8.5, loc="upper right")

    plt.tight_layout()
    out1 = FIGS / "hc620_serpentine_and_heads.png"
    plt.savefig(out1, dpi=160)
    plt.close(fig)
    print(f"[SAVED] {out1}")

    # =========================================================================
    # FIGURE 2: PMR Physical Placement, Flush->FUA Revolution Slip, & ABAB Cliff
    # =========================================================================
    fig, axes = plt.subplots(2, 2, figsize=(14.5, 10.0))
    fig.suptitle(
        "HC620 Firmware & Layout Effects: PMR @ 67.3% Stroke, Flush→FUA Revolution Slip, & ABAB Cliff",
        fontsize=13.5, fontweight="bold"
    )

    # Panel A: Zoomed PMR V-Curve (Zones 0..523) -> SMR OD Step (Zone 524+)
    ax = axes[0, 0]
    zoom = [r for r in phys["radial_zbr"] if r["zone"] <= 5000]
    zx = [r["offset_tb"] * 1000.0 for r in zoom]  # GB
    zr = [r["read_mib_s"] for r in zoom]
    zw = [r["write_nosync_mib_s"] for r in zoom]
    ax.plot(zx, zr, "o-", lw=2.1, color="#1f77b4", label="Measured Read (MiB/s)")
    ax.plot(zx, zw, "s--", lw=1.8, color="#ff7f0e", label="Measured Streaming Write (pre-flush MiB/s)")
    ax.axvline(140.7, color="#d62728", ls=":", lw=2.0, label="Zone 524 Boundary (CONV PMR → SWR SMR)")
    ax.annotate("PMR V-Curve\n(150 → 133.8 → 148.6 MiB/s\nphysically @ 67.3% stroke!)",
                xy=(70, 134), xytext=(260, 142),
                arrowprops=dict(arrowstyle="->", color="#333333", lw=1.3), fontsize=8.5)
    ax.annotate("SMR Zone 524 jumps\nto Physical OD (242 MiB/s)",
                xy=(142, 242), xytext=(360, 224),
                arrowprops=dict(arrowstyle="->", color="#b2182b", lw=1.3),
                fontsize=8.5, fontweight="bold", color="#b2182b")
    ax.set_xlabel("Logical Byte Offset Near Start of Drive (GB)")
    ax.set_ylabel("Sequential Throughput (MiB/s)")
    ax.set_title("A. Logical Start of Drive: PMR V-Curve vs. SMR Outer Diameter")
    ax.set_xlim(-30, 1420)
    ax.set_ylim(120, 255)
    ax.grid(True, alpha=0.3)
    ax.legend(fontsize=8, loc="lower right")

    # Panel B: Cross-Region Seek Triangulation Proving PMR @ u = 0.673
    ax = axes[0, 1]
    xray = [x for x in useek["uncached_read_seeks"] if x["type"] == "xray_pair" and x["za"] < 524 and x["zb"] >= 524]
    # Pick representative pairs: PMR<->524 (OD), PMR<->25000 (Mid), PMR<->41500/38984, PMR<->52150 (ID)
    pair_labels = []
    pair_vals = []
    for x in xray:
        lbl = f"PMR z={x['za']}\n↔ SMR z={x['zb']}"
        pair_labels.append(lbl)
        pair_vals.append(x["mean_us"] / 1000.0)
    # Add offline validated PMR<->74% (z=38984, 5.57 ms) for complete radial view
    bars_lbl = ["PMR ↔ SMR OD\n(z=523↔524,\nadjacent LBA!)",
                "PMR ↔ SMR Mid\n(z=0↔25000,\n6.7 TB away)",
                "PMR ↔ SMR 74%\n(z=0↔38984,\n10.5 TB away!)",
                "PMR ↔ SMR ID\n(z=0↔52150,\n14.0 TB away)"]
    bars_ms = [
        next(x["mean_us"] / 1000.0 for x in xray if x["zb"] == 524),
        next(x["mean_us"] / 1000.0 for x in xray if x["zb"] == 25000),
        5.565,
        next(x["mean_us"] / 1000.0 for x in xray if x["zb"] == 52150),
    ]
    bcols = ["#d62728", "#ff7f0e", "#2ca02c", "#1f77b4"]
    xp = np.arange(len(bars_lbl))
    rects = ax.bar(xp, bars_ms, width=0.55, color=bcols, edgecolor="#222222", linewidth=0.7)
    for r, v in zip(rects, bars_ms):
        ax.text(r.get_x() + r.get_width() / 2.0, v + 0.35, f"{v:.2f} ms",
                ha="center", va="bottom", fontsize=9, fontweight="bold")
    ax.axhline(4.167, color="#555555", ls=":", lw=1.4, label="Zero-Seek Half Revolution (4.17 ms)")
    ax.set_xticks(xp)
    ax.set_xticklabels(bars_lbl, fontsize=8)
    ax.set_ylim(0, 18.5)
    ax.set_ylabel("Uncached 4 KiB Access Latency (ms)")
    ax.set_title("B. Seek Triangulation: Adjacent LBA Is 15.8 ms Away; 10.5 TB Is Co-Located!")
    ax.grid(True, axis="y", alpha=0.3)
    ax.legend(fontsize=8, loc="upper right")

    # Panel C: Dirty SYNCHRONIZE CACHE -> Adjacent FUA 1-Revolution Slip
    ax = axes[1, 0]
    ff = serp["pmr_flush_fua_turnaround"]
    cats = ["1. 8 KiB Write\n+ fdatasync()", "2. Same + Immediate\nAdjacent 4 KiB FUA", "Delta Added by\nAdjacent 4 KiB FUA"]
    means = [ff["dirty_8k_flush_mean_us"] / 1000.0,
             ff["dirty_8k_flush_plus_adj_fua_mean_us"] / 1000.0,
             ff["adj_fua_delta_mean_us"] / 1000.0]
    ccols = ["#1f77b4", "#ff7f0e", "#d62728"]
    xc = np.arange(3)
    rects = ax.bar(xc, means, width=0.5, color=ccols, edgecolor="#222222", linewidth=0.7)
    for r, v in zip(rects, means):
        ax.text(r.get_x() + r.get_width() / 2.0, v + 0.4, f"{v:.2f} ms",
                ha="center", va="bottom", fontsize=9, fontweight="bold")
    ax.axhline(8.333, color="#222222", ls="--", lw=1.5, label="1 Platter Revolution = 8.33 ms (7200 RPM)")
    ax.axhline(16.667, color="#666666", ls=":", lw=1.4, label="2 Platter Revolutions = 16.67 ms")
    ax.set_xticks(xc)
    ax.set_xticklabels(cats, fontsize=8.5)
    ax.set_ylim(0, 19.5)
    ax.set_ylabel("Latency on PMR Zone 1 (ms)")
    ax.set_title("C. Why Back-to-Back FLUSH → Adjacent FUA Costs +1 Full Revolution")
    ax.grid(True, axis="y", alpha=0.3)
    ax.legend(fontsize=8, loc="upper left")

    # Panel D: Multi-Open-Zone Round-Robin Write Scaling & K=2 ABAB Cliff
    ax = axes[1, 1]
    moz = phys["multi_open_zone_write"]
    klbl = [f"K={r['open_zones']}" for r in moz]
    kbw = [r["sustained_mib_s"] for r in moz]
    kcols = ["#d62728" if r["open_zones"] == 2 else "#2ca02c" for r in moz]
    xk = np.arange(len(moz))
    rects = ax.bar(xk, kbw, width=0.58, color=kcols, edgecolor="#222222", linewidth=0.7)
    for r, v in zip(rects, kbw):
        ax.text(r.get_x() + r.get_width() / 2.0, v + 4.0, f"{v:.0f}",
                ha="center", va="bottom", fontsize=8.5, fontweight="bold")
    ax.annotate("2-Zone 256 KiB ABAB\nPing-Pong Cliff (27.1 MiB/s!)",
                xy=(1, kbw[1] + 15), xytext=(1.2, 192),
                arrowprops=dict(arrowstyle="->", color="#b2182b", lw=1.6),
                fontsize=9, fontweight="bold", color="#b2182b")
    ax.set_xticks(xk)
    ax.set_xticklabels(klbl, fontsize=8.5)
    ax.set_ylim(0, 255)
    ax.set_xlabel("Number of Open SMR Zones Written Round-Robin (256 KiB chunks)")
    ax.set_ylabel("Sustained Write Throughput After fsync (MiB/s)")
    ax.set_title("D. WCE Multi-Zone Coalescing vs. the K=2 ABAB Firmware Cliff")
    ax.grid(True, axis="y", alpha=0.3)

    plt.tight_layout()
    out2 = FIGS / "hc620_pmr_and_flush_slip.png"
    plt.savefig(out2, dpi=160)
    plt.close(fig)
    print(f"[SAVED] {out2}")


if __name__ == "__main__":
    main()

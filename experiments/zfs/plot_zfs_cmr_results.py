#!/usr/bin/env python3
"""
experiments/zfs/plot_zfs_cmr_results.py
Generate publication-quality 4-panel comparison figure from
results/zfs/hc620_zfs_cmr_full_results.json -> results/figures/hc620_zfs_cmr_comparison.png
"""
import json
import pathlib
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = pathlib.Path(__file__).resolve().parents[2]
IN_JSON = ROOT / "results/zfs/hc620_zfs_cmr_full_results.json"
OUT_PNG = ROOT / "results/figures/hc620_zfs_cmr_comparison.png"

def main():
    data = json.loads(IN_JSON.read_text())
    by_arm = {t["arm"]: t for t in data["trials"]}

    order = ["A", "C0", "C32", "BTRFS_DMZ", "BTRFS_DMZ_R1", "BTRFS_ZONED"]
    labels = {
        "A": "ZFS-A\n(No CMR\nSpecial)",
        "C0": "ZFS-C0\n(CMR Meta\nOnly, 0K)",
        "C32": "ZFS-C32\n(CMR Meta\n+ <=32K)",
        "BTRFS_DMZ": "Btrfs-DMZ\n(RAID5/R1\ndm-zoned)",
        "BTRFS_DMZ_R1": "Btrfs-DMZ\n(RAID1/R1\ndm-zoned)",
        "BTRFS_ZONED": "Btrfs-Zoned*\n(Single/R1\nNative ZBC)",
    }
    colors = {
        "A": "#d95f02",
        "C0": "#1b9e77",
        "C32": "#2b8cbe",
        "BTRFS_DMZ": "#7570b3",
        "BTRFS_DMZ_R1": "#e7298a",
        "BTRFS_ZONED": "#66a61e",
    }

    plt.rcParams.update({
        "font.size": 9.5,
        "axes.titlesize": 11,
        "axes.titleweight": "bold",
        "axes.grid": True,
        "grid.alpha": 0.25,
    })

    fig, axes = plt.subplots(2, 2, figsize=(15.5, 10.2), dpi=180)
    fig.suptitle(
        "HC620 3-Disk Real-Time QEMU Benchmark: ZFS CMR Special Vdev (A vs C0 vs C32) & Btrfs Comparison\n"
        "(Mainline Linux 7.2.11 + OpenZFS 2.4.5, 3x scsi-hddsim 128 GiB / 34 PMR zones, 64 GiB Bulk + 16,384-File Tree + 16-Round Mixed Churn)",
        fontsize=12.5, fontweight="bold", y=0.985,
    )

    # ---------- Panel A: Phase 1 Bulk Ingest & Write Amplification ----------
    ax = axes[0, 0]
    x = np.arange(len(order))
    w = 0.36
    bulk_all = [by_arm[k]["phases"]["phase1_bulk"]["end_to_sync_mib_s"] for k in order]
    bulk_half = [by_arm[k]["phases"]["phase1_bulk"]["last_half_mib_s"] for k in order]
    wr_rat = [by_arm[k]["phases"]["phase1_bulk"]["write_ratio_incl_idle"] for k in order]

    b1 = ax.bar(x - w/2, bulk_all, w, label="End-to-Sync MiB/s",
                color=[colors[k] for k in order], alpha=0.9, edgecolor="black", linewidth=0.6)
    b2 = ax.bar(x + w/2, bulk_half, w, label="Last-Half Sustained MiB/s",
                color=[colors[k] for k in order], alpha=0.45, hatch="//", edgecolor="black", linewidth=0.6)

    for i, (r1, r2, wa) in enumerate(zip(bulk_all, bulk_half, wr_rat)):
        ax.text(i - w/2, r1 + 3, f"{r1:.0f}", ha="center", va="bottom", fontsize=8, fontweight="bold")
        ax.text(i + w/2, r2 + 3, f"{r2:.0f}", ha="center", va="bottom", fontsize=8)
        ax.text(i, max(r1, r2) + 17, f"WA={wa:.2f}x", ha="center", va="bottom",
                fontsize=7.8, color="#333333",
                bbox=dict(boxstyle="round,pad=0.15", fc="white", ec="#cccccc", alpha=0.85))

    ax.set_xticks(x)
    ax.set_xticklabels([labels[k] for k in order], fontsize=8.5)
    ax.set_ylabel("Application Throughput (MiB/s)")
    ax.set_ylim(0, 270)
    ax.set_title("A. Phase 1: 64 GiB Bulk Ingest Throughput & Write Amplification")
    ax.legend(loc="upper left", fontsize=8.5)

    # ---------- Panel B: Phase 3 Mixed Churn Commit Latency (log scale) + Elapsed ----------
    ax = axes[0, 1]
    p3_arms = ["A", "C0", "C32", "BTRFS_DMZ", "BTRFS_DMZ_R1"]
    x3 = np.arange(len(p3_arms))
    p50 = [by_arm[k]["phases"]["phase3_mixed_churn"]["commit_p50_ms"] for k in p3_arms]
    p95 = [by_arm[k]["phases"]["phase3_mixed_churn"]["commit_p95_ms"] for k in p3_arms]
    p99 = [by_arm[k]["phases"]["phase3_mixed_churn"]["commit_p99_ms"] for k in p3_arms]
    pmax = [by_arm[k]["phases"]["phase3_mixed_churn"]["commit_max_ms"] for k in p3_arms]
    mix_s = [by_arm[k]["phases"]["phase3_mixed_churn"]["total_to_sync_s"] for k in p3_arms]

    w3 = 0.25
    ax.bar(x3 - w3, p50, w3, label="Commit p50 (ms)", color="#4daf4a", edgecolor="black", linewidth=0.5)
    ax.bar(x3,      p95, w3, label="Commit p95 (ms)", color="#ff7f00", edgecolor="black", linewidth=0.5)
    ax.bar(x3 + w3, p99, w3, label="Commit p99 (ms)", color="#e41a1c", edgecolor="black", linewidth=0.5)
    ax.scatter(x3 + w3, pmax, color="black", marker="D", s=26, zorder=5, label="Commit Max (ms)")

    for i in range(len(p3_arms)):
        ax.text(i + w3, p99[i] * 1.12, f"{p99[i]/1000:.2f}s" if p99[i] >= 1000 else f"{p99[i]:.0f}ms",
                ha="center", va="bottom", fontsize=8, fontweight="bold", color="#b30000")
        ax.text(i, 40, f"Elapsed:\n{mix_s[i]:.0f}s", ha="center", va="bottom",
                fontsize=7.8, fontweight="bold",
                bbox=dict(boxstyle="round,pad=0.2", fc="#fff8dc", ec="#ccaa55", alpha=0.95))

    ax.set_yscale("log")
    ax.set_ylim(30, 120000)
    ax.set_xticks(x3)
    ax.set_xticklabels([labels[k] for k in p3_arms], fontsize=8.5)
    ax.set_ylabel("fsync Commit Latency (ms, log scale)")
    ax.set_title("B. Phase 3 Mixed Churn: Commit Latency & Total Elapsed Time\n(*Btrfs-Zoned failed Phase 3: fsync -> EAGAIN)")
    ax.legend(loc="upper right", fontsize=8, ncol=2)

    # ---------- Panel C: Phase 3 Physical HC620 Actuator Time Breakdown (hddsim_ctl) ----------
    ax = axes[1, 0]
    fg_rd = [by_arm[k]["phases"]["phase3_mixed_churn"]["hdd_incl_idle"]["sda"]["fg_rd_xfer_ms"] / 1e3 for k in p3_arms]
    dst_wr = [by_arm[k]["phases"]["phase3_mixed_churn"]["hdd_incl_idle"]["sda"]["dst_xfer_ms"] / 1e3 for k in p3_arms]
    seek_rot = [
        (by_arm[k]["phases"]["phase3_mixed_churn"]["hdd_incl_idle"]["sda"]["fg_seek_ms"]
         + by_arm[k]["phases"]["phase3_mixed_churn"]["hdd_incl_idle"]["sda"]["fg_rot_ms"]
         + by_arm[k]["phases"]["phase3_mixed_churn"]["hdd_incl_idle"]["sda"]["dst_seek_ms"]
         + by_arm[k]["phases"]["phase3_mixed_churn"]["hdd_incl_idle"]["sda"]["dst_rot_ms"]) / 1e3
        for k in p3_arms
    ]
    zcmds = [by_arm[k]["phases"]["phase3_mixed_churn"]["hdd_incl_idle"]["sda"]["zone_cmds"] for k in p3_arms]
    wa3 = [by_arm[k]["phases"]["phase3_mixed_churn"]["write_ratio_incl_idle"] for k in p3_arms]

    p_rd = ax.bar(x3, fg_rd, 0.52, label="Foreground Read Xfer (dm-zoned reclaim reads)", color="#377eb8", edgecolor="black", linewidth=0.5)
    p_wr = ax.bar(x3, dst_wr, 0.52, bottom=fg_rd, label="Destage Write Xfer (media writes)", color="#e41a1c", edgecolor="black", linewidth=0.5)
    b_sr = [a + b for a, b in zip(fg_rd, dst_wr)]
    p_sr = ax.bar(x3, seek_rot, 0.52, bottom=b_sr, label="Seek + Rotation Overhead", color="#ff7f00", edgecolor="black", linewidth=0.5)

    for i in range(len(p3_arms)):
        tot = b_sr[i] + seek_rot[i]
        ax.text(i, tot + 18, f"WA={wa3[i]:.2f}x\n{zcmds[i]} resets", ha="center", va="bottom",
                fontsize=8, fontweight="bold")

    ax.set_xticks(x3)
    ax.set_xticklabels([labels[k] for k in p3_arms], fontsize=8.5)
    ax.set_ylabel("Per-Disk HC620 Media Busy Time (s)")
    ax.set_ylim(0, 1080)
    ax.set_title("C. Why Arm A Collapses: Phase 3 Per-Disk HC620 Actuator Time (sda)")
    ax.legend(loc="upper right", fontsize=8)

    # ---------- Panel D: Phase 2 Tree, Phase 5 Cold Scan, Verify Read & Scrub ----------
    ax = axes[1, 1]
    verify_bw = [by_arm[k]["phases"]["phase5_read_verify"]["full_verify"]["read_mib_s"] for k in p3_arms]
    scrub_s = [by_arm[k]["phases"]["phase5_read_verify"]["scrub_s"] for k in p3_arms]
    scan1_s = [by_arm[k]["phases"]["phase5_read_verify"]["scan1_cold"]["elapsed_s"] for k in p3_arms]
    tree_k = [by_arm[k]["phases"]["phase2_tree"]["files_per_s_to_sync"] / 1000.0 for k in p3_arms]

    ax2 = ax.twinx()
    b_v = ax.bar(x3 - 0.25, verify_bw, 0.24, label="Phase 5 Verify Read (MiB/s)", color="#2b8cbe", edgecolor="black", linewidth=0.5)
    b_t = ax.bar(x3,        [t * 100.0 for t in tree_k], 0.24, label="Phase 2 Tree (x10 files/s)", color="#1b9e77", edgecolor="black", linewidth=0.5)
    l_sc = ax2.plot(x3 + 0.22, scan1_s, "o-", color="#d95f02", linewidth=2.0, markersize=6, label="Cold Small-File Scan 1 (s)")
    l_sb = ax2.plot(x3 + 0.22, scrub_s, "s--", color="#7570b3", linewidth=2.0, markersize=6, label="Scrub Time (s)")

    for i in range(len(p3_arms)):
        ax.text(i - 0.25, verify_bw[i] + 8, f"{verify_bw[i]:.0f}", ha="center", va="bottom", fontsize=7.8, color="#1a5c80")
        ax.text(i, tree_k[i] * 100.0 + 8, f"{tree_k[i]:.2f}k", ha="center", va="bottom", fontsize=7.8, color="#0d664a")
        if i == len(p3_arms) - 1:
            ax2.text(i + 0.16, scrub_s[i] + 35, f"{scrub_s[i]:.0f}s", ha="right", va="bottom", fontsize=7.8, color="#5a5496", fontweight="bold")
        elif scrub_s[i] > 500:
            ax2.text(i + 0.28, scrub_s[i] + 10, f"{scrub_s[i]:.0f}s", ha="left", va="bottom", fontsize=7.8, color="#5a5496", fontweight="bold")
        else:
            ax2.text(i + 0.22, scrub_s[i] - 32, f"{scrub_s[i]:.0f}s", ha="center", va="top", fontsize=7.8, color="#5a5496", fontweight="bold")

    ax.set_xticks(x3)
    ax.set_xticklabels([labels[k] for k in p3_arms], fontsize=8.5)
    ax.set_ylabel("Throughput: Read MiB/s & Tree (x10 files/s)")
    ax2.set_ylabel("Duration: Cold Scan 1 & Scrub (s)")
    ax.set_ylim(0, 560)
    ax2.set_ylim(0, 1280)
    ax2.grid(False)
    ax.set_title("D. Tree Create, Cold Scan, Full Verify Read & Scrub")

    h1, lb1 = ax.get_legend_handles_labels()
    h2, lb2 = ax2.get_legend_handles_labels()
    ax.legend(h1 + h2, lb1 + lb2, loc="upper left", ncol=2, fontsize=7.6)

    plt.tight_layout(rect=[0, 0, 1, 0.935])
    OUT_PNG.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(OUT_PNG, dpi=180)
    print(f"Saved figure -> {OUT_PNG}")

if __name__ == "__main__":
    main()

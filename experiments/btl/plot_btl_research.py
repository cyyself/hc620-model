#!/usr/bin/env python3
"""
experiments/btl/plot_btl_research.py
Generates three publication-grade multi-panel figures for the HC620-BTL + Intel Optane M10 study:
  1. results/figures/hc620_btl_workload_laws.png
  2. results/figures/hc620_btl_kvm_filesystems.png
  3. results/figures/hc620_btl_14tb_ablations.png
"""
import json
import pathlib
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
CHAR_JSON = ROOT / "results/btl/workload_characterization.json"
SCALE_JSON = ROOT / "results/btl/btl_14tb_and_ablations.json"
KVM_JSON = ROOT / "results/btl/kvm_btl_eval_results.json"
FIG_DIR = ROOT / "results/figures"
FIG_DIR.mkdir(parents=True, exist_ok=True)

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 9.5,
    "axes.titlesize": 11,
    "axes.titleweight": "bold",
    "axes.labelsize": 9.5,
    "axes.grid": True,
    "grid.alpha": 0.25,
    "figure.dpi": 180,
})

COLORS = {
    "dmz": "#d95f02",
    "no_opt": "#1f78b4",
    "wt_lru": "#984ea3",
    "m10": "#1b9e77",
    "p900": "#2b5c8f",
    "m10_14g": "#e7298a",
}

def plot_fig1_workload_laws(char_d):
    fig, axes = plt.subplots(2, 2, figsize=(13.2, 9.2))
    fig.suptitle("HC620 Workload Laws Driving Translation Layer & 0.1% Optane Design (14 TB Calibrated Model)",
                 fontsize=13, fontweight="bold", y=0.98)

    # Panel A: Sync Commit Protocol & Phase-Skip Gap Sweep
    ax = axes[0, 0]
    sc = char_d["sync_commit_protocols"]
    jbd2 = [x for x in sc if x["mode"] == "jbd2_data_flush_fua"][0]
    fua_rows = [x for x in sc if x["mode"] == "single_8k_fua"]
    gaps = [x["gap_kib"] for x in fua_rows]
    lats = [x["tx_ms"] for x in fua_rows]
    ax.axhline(jbd2["tx_ms"], color="#d95f02", ls="--", lw=2.0,
               label=f"jbd2 / SQLite FLUSH + Adj FUA ({jbd2['tx_ms']:.2f} ms, {jbd2['tps']:.0f} tx/s)")
    ax.plot(gaps, lats, "o-", color="#1b9e77", lw=2.2, ms=6,
            label="Self-Describing Single 8K FUA vs Forward Stride")
    best_i = int(np.argmin(lats))
    ax.annotate(f"Phase-Skip Sweet Spot\n+{gaps[best_i]} KiB: {lats[best_i]:.2f} ms ({fua_rows[best_i]['tps']:.0f} tx/s, 3.94x)",
                xy=(gaps[best_i], lats[best_i]), xytext=(gaps[best_i] - 330, lats[best_i] - 2.6),
                arrowprops=dict(arrowstyle="->", color="#1b9e77", lw=1.4),
                fontsize=8.5, fontweight="bold", color="#0f6b4f",
                bbox=dict(boxstyle="round,pad=0.25", fc="#eefaf4", ec="#1b9e77", alpha=0.95))
    ax.set_title("A. PMR Sync Commit Protocol & Rotational Phase-Skip")
    ax.set_xlabel("Forward LBA Stride Between Consecutive 8 KiB FUA Records (KiB)")
    ax.set_ylabel("QD=1 Sync Commit Latency (ms)")
    ax.set_ylim(0, 19.5)
    ax.legend(loc="upper right", fontsize=8.2)

    # Panel B: Multi-Stream Burst Quantum & K=2 ABAB Cliff
    ax = axes[0, 1]
    ms = [x for x in char_d["multistream_burst_sweep"] if x["K"] <= 6]
    palette = {1: "#2b5c8f", 2: "#d95f02", 3: "#1b9e77", 6: "#7570b3"}
    for K in [1, 2, 3, 6]:
        sub = [x for x in ms if x["K"] == K]
        bx = [x["burst_kib"] / 1024.0 for x in sub]
        by = [x["bw_mib_s"] for x in sub]
        ax.plot(bx, by, "o-", lw=2.1, ms=5.5, color=palette[K], label=f"K = {K} active SMR zone(s)")
    ax.axvline(2.0, color="#333333", ls=":", lw=1.6, label="HC620-BTL 2 MiB Superpage Unit")
    ax.annotate("K=2 <512K ABAB Cliff\n(11.3 - 28.3 MiB/s!)",
                xy=(0.25, 28.3), xytext=(0.075, 58),
                arrowprops=dict(arrowstyle="->", color="#d95f02", lw=1.4),
                fontsize=8.3, fontweight="bold", color="#b03a00",
                bbox=dict(boxstyle="round,pad=0.2", fc="#fff7f0", ec="#d95f02", alpha=0.92))
    ax.set_xscale("log", base=2)
    ax.set_title("B. Multi-Stream SMR Burst Size & 2 MiB ABAB Immunity")
    ax.set_xlabel("Consecutive Per-Zone Write Burst Before Switch (MiB, log2)")
    ax.set_ylabel("Sustained SMR Throughput (MiB/s)")
    ax.set_ylim(0, 220)
    ax.legend(loc="lower right", fontsize=8.2)

    # Panel C: Fold / Reclaim Granularity Law
    ax = axes[1, 0]
    fg = char_d["fold_granularity_law"]
    for dcnt, col, mk in [(8, "#e7298a", "s"), (32, "#d95f02", "o"), (128, "#1f78b4", "^"), (512, "#1b9e77", "D")]:
        sub = [x for x in fg if x["dirty_4k"] == dcnt]
        fx = [x["fold_kib"] / 1024.0 for x in sub]
        fy = [x["ms_per_dirty_4k"] for x in sub]
        ax.plot(fx, fy, marker=mk, lw=2.0, ms=5.5, color=col, label=f"{dcnt} dirty 4K blks / 256 MiB zone")
    ax.axvline(2.0, color="#1b9e77", ls=":", lw=1.6)
    ax.axvline(256.0, color="#d95f02", ls="--", lw=1.6)
    ax.text(2.2, 240, "BTL 2 MiB\nSuperpage", fontsize=8.3, color="#0f6b4f", fontweight="bold")
    ax.text(95.0, 240, "dm-zoned\n256 MiB Zone", fontsize=8.3, color="#b03a00", fontweight="bold")
    ax.set_xscale("log", base=2)
    ax.set_yscale("log")
    ax.set_title("C. Reclaim Cost per Reclaimed 4K Exception vs Fold Unit")
    ax.set_xlabel("Compaction / Fold Granularity (MiB, log2)")
    ax.set_ylabel("HDD Time per Reclaimed 4 KiB Block (ms, log)")
    ax.legend(loc="lower right", fontsize=8.0)

    # Panel D: Foreground Read QoS vs GC Quantum + 0.1% Optane Admission Wear
    ax = axes[1, 1]
    qos = char_d["gc_quantum_read_qos"]
    qlabels = ["Idle\n(0)" if x["gc_quantum_kib"] == 0 else f"{x['gc_quantum_kib']//1024} MiB" for x in qos]
    p50s = [x["p50_ms"] for x in qos]
    p99s = [x["p99_ms"] for x in qos]
    x = np.arange(len(qos))
    w = 0.36
    b1 = ax.bar(x - w/2, p50s, w, color="#4daf4a", label="Foreground 4K Read p50 (ms)")
    b2 = ax.bar(x + w/2, p99s, w, color="#e41a1c", alpha=0.88, label="Foreground 4K Read p99 (ms)")
    for rect, val in zip(b2, p99s):
        ax.text(rect.get_x() + rect.get_width()/2, val * 1.06, f"{val:.0f}",
                ha="center", va="bottom", fontsize=8, fontweight="bold")
    ax.set_yscale("log")
    ax.set_ylim(1.0, 4000.0)
    ax.set_xticks(x)
    ax.set_xticklabels(qlabels)
    ax.set_title("D. Foreground 4 KiB Read Latency vs Background GC Quantum")
    ax.set_xlabel("Non-Preemptible Background SMR Compaction Quantum")
    ax.set_ylabel("Foreground Read Latency (ms, log scale)")
    ax.legend(loc="upper left", fontsize=8.3)

    fig.tight_layout(rect=[0, 0, 1, 0.96])
    out = FIG_DIR / "hc620_btl_workload_laws.png"
    fig.savefig(out)
    plt.close(fig)
    print("Wrote", out)

def plot_fig2_kvm_filesystems(kvm_d):
    stacks = kvm_d["stacks"]
    short_names = {
        "dmzoned_no_optane": "dm-zoned\n(No Optane)",
        "btl_no_optane": "HC620-BTL\n(No Optane)",
        "btl_optane_wt_lru_64m": "BTL + 0.1%\nWT-LRU",
        "btl_optane_m10_64m": "BTL + 0.1%\nM10 (145MB/s)",
        "btl_optane_900p_64m": "BTL + 0.1%\n900P",
        "btl_optane_m10_14g": "BTL + 14GiB\nM10 Slice",
    }
    cols = [
        COLORS["dmz"], COLORS["no_opt"], COLORS["wt_lru"],
        COLORS["m10"], COLORS["p900"], COLORS["m10_14g"]
    ][:len(stacks)]
    labels = [short_names.get(s["id"], s["id"]) for s in stacks]

    fig, axes = plt.subplots(2, 2, figsize=(14.0, 9.6))
    fig.suptitle("Live Linux KVM + Physical Intel Optane (/dev/nvme2n1) Filesystem & SQLite Evaluation",
                 fontsize=13, fontweight="bold", y=0.98)

    # Panel A: Sync Transaction Throughput (log scale tx/s across 4 real FS/DB workloads)
    ax = axes[0, 0]
    wls = [
        ("Ext4 Atomic KV", lambda s: s["ext4_atomic_ckpt"]["tps"]),
        ("SQLite WAL (FULL)", lambda s: s["sqlite_wal_full"]["tps"]),
        ("SQLite DEL (FULL)", lambda s: s["sqlite_delete_full"]["tps"]),
        ("Btrfs WAL fsync", lambda s: s["btrfs_walsync"]["commits_per_s"]),
    ]
    x = np.arange(len(wls))
    bw = 0.82 / len(stacks)
    for si, s in enumerate(stacks):
        vals = [fn(s) for _, fn in wls]
        ax.bar(x + (si - (len(stacks)-1)/2)*bw, vals, bw, color=cols[si], label=labels[si].replace("\n", " "))
    ax.set_yscale("log")
    ax.set_ylim(5.0, 2200.0)
    ax.set_xticks(x)
    ax.set_xticklabels([w[0] for w in wls], fontsize=8.8)
    ax.set_ylabel("Synchronous Commits / sec (log scale)")
    ax.set_title("A. Crash-Safe Sync Transaction Rate (Ext4, SQLite3, Btrfs)")
    ax.legend(loc="upper left", fontsize=7.4, ncol=2)

    # Panel B: Ext4 256 MiB Bulk Sequential Bandwidth & 16 GiB mkfs Speed
    ax = axes[0, 1]
    sx = np.arange(len(stacks))
    seq_bw = [s["ext4_seq_256m"]["bw_mib_s"] for s in stacks]
    bars = ax.bar(sx - 0.18, seq_bw, 0.35, color=cols, edgecolor="#222222", lw=0.7,
                  label="Ext4 256 MiB Seq Write + fsync (MiB/s)")
    ax.axhline(145.0, color="#d95f02", ls="--", lw=1.4, label="Intel Optane M10 Seq Write Cap (145 MiB/s)")
    for rect, v in zip(bars, seq_bw):
        ax.text(rect.get_x() + rect.get_width()/2, v + 4, f"{v:.0f}", ha="center", fontsize=8, fontweight="bold")
    ax.set_xticks(sx)
    ax.set_xticklabels(labels, fontsize=8.0)
    ax.set_ylabel("Ext4 Sequential Write Bandwidth (MiB/s)")
    ax.set_ylim(0, max(seq_bw) * 1.28)
    ax.set_title("B. Ext4 256 MiB Sequential Write (2 MiB Direct OD SMR Bypass)")

    ax2 = ax.twinx()
    mkfs_s = [s["mkfs_ext4_16g"]["wall_ms"] / 1000.0 for s in stacks]
    ax2.plot(sx + 0.18, mkfs_s, "s--", color="#b2182b", lw=1.8, ms=6, label="mkfs.ext4 16 GiB Wall Time (s)")
    ax2.set_ylabel("mkfs.ext4 16 GiB Time (s, lower is better)", color="#b2182b")
    ax2.tick_params(axis="y", labelcolor="#b2182b")
    ax2.grid(False)
    lines1, labs1 = ax.get_legend_handles_labels()
    lines2, labs2 = ax2.get_legend_handles_labels()
    ax.legend(lines1[1:] + lines2, labs1[1:] + labs2, loc="upper right", fontsize=7.8)

    # Panel C: fio Zipfian(1.1) 4 KiB 70/30 Mixed IOPS & Read p99 Tail Latency
    ax = axes[1, 0]
    iops = [s["fio_zipf4k_mixed"]["total_iops"] for s in stacks]
    p99_ms = [s["fio_zipf4k_mixed"]["rd_p99_us"] / 1000.0 for s in stacks]
    b_iops = ax.bar(sx - 0.18, iops, 0.35, color=cols, edgecolor="#222222", lw=0.7)
    for rect, v in zip(b_iops, iops):
        ax.text(rect.get_x() + rect.get_width()/2, v * 1.03, f"{v:.0f}", ha="center", fontsize=8, fontweight="bold")
    ax.set_xticks(sx)
    ax.set_xticklabels(labels, fontsize=8.0)
    ax.set_ylabel("fio 4 KiB Zipf(1.1) 70/30 Mixed IOPS")
    ax.set_ylim(0, max(iops) * 1.25)
    ax.set_title("C. Zipfian 4 KiB Mixed R/W IOPS & Read p99 Tail Latency")

    ax3 = ax.twinx()
    ax3.plot(sx + 0.18, p99_ms, "D-", color="#d95f02", lw=2.0, ms=6, label="Read p99 Latency (ms)")
    ax3.set_ylabel("fio 4 KiB Read p99 Latency (ms, lower is better)", color="#d95f02")
    ax3.tick_params(axis="y", labelcolor="#d95f02")
    ax3.grid(False)

    # Panel D: Cumulative HC620 Physical Actuator Busy-Time Attribution Across All 6 Workloads
    ax = axes[1, 1]
    comps = [
        ("FG Seek",    lambda h: h["fg_seek_ms"] / 1000.0, "#e41a1c"),
        ("FG Rot",     lambda h: h["fg_rot_ms"] / 1000.0,  "#ff7f00"),
        ("FG Xfer",    lambda h: (h["fg_rd_xfer_ms"] + h["fg_wr_xfer_ms"]) / 1000.0, "#4daf4a"),
        ("WCE Seek",   lambda h: h["dst_seek_ms"] / 1000.0, "#984ea3"),
        ("WCE Rot+Xf", lambda h: (h["dst_rot_ms"] + h["dst_xfer_ms"]) / 1000.0, "#377eb8"),
    ]
    wl_keys = ["mkfs_ext4_16g", "ext4_atomic_ckpt", "sqlite_wal_full",
               "sqlite_delete_full", "ext4_seq_256m", "btrfs_walsync", "fio_zipf4k_mixed"]
    bottoms = np.zeros(len(stacks))
    for cname, cfn, ccol in comps:
        vals = np.array([sum(cfn(s[k]["hdd"]) for k in wl_keys) for s in stacks])
        ax.bar(sx, vals, 0.52, bottom=bottoms, color=ccol, label=cname)
        bottoms += vals
    for idx, tot in enumerate(bottoms):
        ax.text(idx, tot + max(bottoms)*0.02, f"{tot:.1f}s", ha="center", fontsize=8.3, fontweight="bold")
    ax.set_xticks(sx)
    ax.set_xticklabels(labels, fontsize=8.0)
    ax.set_ylim(0, max(bottoms) * 1.18)
    ax.set_ylabel("Total Modeled HC620 Actuator Busy Time (s)")
    ax.set_title("D. Physical HC620 Actuator Time Breakdown Across Full Suite")
    ax.legend(loc="upper right", fontsize=8.0, ncol=2)

    fig.tight_layout(rect=[0, 0, 1, 0.96])
    out = FIG_DIR / "hc620_btl_kvm_filesystems.png"
    fig.savefig(out)
    plt.close(fig)
    print("Wrote", out)

def plot_fig3_14tb_scale_and_ablations(scale_d, char_d):
    fig, axes = plt.subplots(1, 3, figsize=(15.0, 4.9))
    fig.suptitle("Full 14 TB (52,156-Zone) Scale Verification, Component Ablations & Optane Wear Economics",
                 fontsize=12.5, fontweight="bold", y=0.99)

    # Panel A: Component Ablations (Bulk BW & FUA TPS)
    ax = axes[0]
    ab = scale_d["component_ablations_14tb"]
    anames = [
        "NoOpt Naive\n(4K->PMR)",
        "NoOpt\n+2M Bypass",
        "NoOpt\n+PMR Coloc",
        "NoOpt Full\n+PhaseSkip",
        "M10 Naive\nWT + LRU",
        "M10 WB\nNo Bypass",
        "M10 WB\n+2M Bypass",
        "M10 Full\nHC620-BTL",
    ]
    bulk = [x["bulk_mib_s"] for x in ab]
    fua = [x["fua_tps"] for x in ab]
    y = np.arange(len(ab))
    ax.barh(y - 0.18, bulk, 0.35, color="#1f78b4", label="Bulk 256M Write (MiB/s)")
    ax.set_yticks(y)
    ax.set_yticklabels(anames, fontsize=8.0)
    ax.invert_yaxis()
    ax.set_xlabel("Bulk Sequential Throughput (MiB/s)", color="#1f78b4")
    ax.set_title("A. 14 TB Component Ablation Ladder")

    ax_top = ax.twiny()
    ax_top.barh(y + 0.18, fua, 0.35, color="#1b9e77", alpha=0.85, label="QD=1 4K FUA Commits/s")
    ax_top.set_xscale("log")
    ax_top.set_xlabel("QD=1 4K FUA Commits/s (log)", color="#0f6b4f")
    ax_top.grid(False)

    # Panel B: 14 TB DRAM Index Scaling vs Optane Capacity
    ax = axes[1]
    sw = scale_d["optane_ratio_sweep_14tb"]
    ogib = [x["optane_gib"] for x in sw]
    dram = [x["dram_mib"] for x in sw]
    ax.plot(ogib, dram, "o-", color="#2b5c8f", lw=2.3, ms=6.5, label="Total Host DRAM Index (L1+Rev+L2+T0)")
    ax.axhline(47.90, color="#1b9e77", ls="--", lw=1.6, label="L1 2 MiB Superpage Table (47.9 MiB @ 13.17 TB)")
    ax.axvline(14.0, color="#e7298a", ls=":", lw=1.8, label="14 GiB Optane M10 Target (218.6 MiB RAM)")
    ax.annotate("14 TB HDD + 14 GiB M10:\nOnly 218.6 MiB Host DRAM!\n(vs 27,344 MiB flat 4K L2P)",
                xy=(14.0, 218.6), xytext=(18.5, 130.0),
                arrowprops=dict(arrowstyle="->", color="#e7298a", lw=1.4),
                fontsize=8.3, fontweight="bold", color="#9e0b56",
                bbox=dict(boxstyle="round,pad=0.25", fc="#fff0f6", ec="#e7298a"))
    ax.set_title("B. 14 TB Host DRAM Index Scaling")
    ax.set_xlabel("Configured Intel Optane Capacity on 14 TB HDD (GiB)")
    ax.set_ylabel("Host DRAM Footprint (MiB)")
    ax.set_ylim(0, 640)
    ax.legend(loc="upper left", fontsize=7.8)

    # Panel C: 0.1% Optane Cache Admission Policy — Latency vs Optane Wear
    ax = axes[2]
    cp = char_d["optane_cache_policies"]
    plabs = ["No Optane\n(0%)", "Admit-All\nLRU (0.1%)", "LARC Ghost\n(0.1%)", "HC620-BTL\nS3+Meta+Seq\n(0.1%)"]
    px = np.arange(len(cp))
    lat_v = [x["avg_read_lat_ms"] for x in cp]
    wear_v = [x["optane_admit_mib"] for x in cp]
    b1 = ax.bar(px - 0.18, lat_v, 0.35, color="#377eb8", label="Mean Read Latency (ms)")
    for r, v in zip(b1, lat_v):
        ax.text(r.get_x() + r.get_width()/2, v + 0.18, f"{v:.2f}ms", ha="center", fontsize=8, fontweight="bold")
    ax.set_xticks(px)
    ax.set_xticklabels(plabs, fontsize=8.0)
    ax.set_ylabel("Mean Mixed Read Latency (ms)", color="#377eb8")
    ax.set_ylim(0, 10.2)
    ax.set_title("C. 0.1% Optane Read Latency vs TBW Wear")

    axw = ax.twinx()
    b2 = axw.bar(px + 0.18, wear_v, 0.35, color="#d95f02", alpha=0.85, label="Optane Fill Writes (MiB)")
    for r, v in zip(b2, wear_v):
        if v > 0:
            axw.text(r.get_x() + r.get_width()/2, v + 18, f"{v:.0f}M", ha="center", fontsize=8, color="#b03a00", fontweight="bold")
    axw.set_ylabel("Optane Cache-Fill Writes (MiB, lower saves M10 TBW)", color="#d95f02")
    axw.set_ylim(0, 920)
    axw.grid(False)

    fig.tight_layout(rect=[0, 0, 1, 0.94])
    out = FIG_DIR / "hc620_btl_14tb_ablations.png"
    fig.savefig(out)
    plt.close(fig)
    print("Wrote", out)

if __name__ == "__main__":
    char_d = json.loads(CHAR_JSON.read_text())
    scale_d = json.loads(SCALE_JSON.read_text())
    plot_fig1_workload_laws(char_d)
    plot_fig3_14tb_scale_and_ablations(scale_d, char_d)
    if KVM_JSON.exists():
        kvm_d = json.loads(KVM_JSON.read_text())
        plot_fig2_kvm_filesystems(kvm_d)

#!/usr/bin/env python3
"""
Combines KVM (Fast-DRAM, Fast-SSD, Real-Time) and Real /dev/sdc filesystem benchmark
data into data/fs_research_results.json and generates plots/hc620_zoned_fs_research.png.
"""
import json
import pathlib
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = pathlib.Path(__file__).resolve().parents[2]
kvm = json.loads((ROOT / "results/filesystems/fs_research_kvm.json").read_text())
real_rows = [json.loads(ln) for ln in (ROOT / "results/filesystems/fs_research_real_sdc.jsonl").read_text().splitlines() if ln.strip()]

real_by_key = {}
for r in real_rows:
    tname = pathlib.Path(r["trace"]).stem
    real_by_key[tname] = r

# Map trace stem -> KVM experiment tag
TRACE_TO_TAG = {
    "f2fs_ckpt_b0_od":      "f2fs_ckpt_b0_od",
    "f2fs_ckpt_b3_pmradj":  "f2fs_ckpt_b3_pmradj",
    "f2fs_sync_b0_od":      "f2fs_rollfwd_b0_od",
    "f2fs_sync_b3_pmradj":  "f2fs_rollfwd_b3_pmradj",
    "f2fs_bulk_b0_od":      "f2fs_bulk256m_b0_od",
    "f2fs_bulk_b3_pmradj":  "f2fs_bulk256m_b3_pmradj",
    "btrfs_seq_256m":       "head2head_seq256m_btrfs",
    "btrfs_wal_sync":       "head2head_walsync_btrfs",
    "ext4_pmr_wal_sync":    "head2head_walsync_ext4_pmr",
    "zonefs_abab_256k":     "zonefs_abab_256k",
    "zonefs_batched_2m":    "zonefs_batched_2m",
    "zonefs_wal_sync":      "head2head_walsync_zonefs",
    "mkfs_btrfs_zoned_16g": "mkfs_btrfs_zoned_16g",
}

idx = {}
for row in kvm["kvm_fast_and_ssd"] + kvm["kvm_realtime"]:
    idx[(row["store"], row["tag"])] = row

four_way = []
for tr_stem, tag in TRACE_TO_TAG.items():
    if tr_stem not in real_by_key:
        continue
    real_ms = real_by_key[tr_stem]["elapsed_ms"]
    entry = {
        "trace": tr_stem,
        "tag": tag,
        "real_sdc_ms": real_ms,
        "rt_settled_ms": idx.get(("realtime", tag), {}).get("stats", {}).get("hw_settled_ms"),
        "rt_busy_ms": idx.get(("realtime", tag), {}).get("stats", {}).get("media_busy_ms"),
        "fast_ram_settled_ms": idx.get(("fast_ram", tag), {}).get("stats", {}).get("hw_settled_ms"),
        "fast_ram_busy_ms": idx.get(("fast_ram", tag), {}).get("stats", {}).get("media_busy_ms"),
        "fast_ram_wall_ms": idx.get(("fast_ram", tag), {}).get("guest_wall_ms"),
        "fast_ssd_settled_ms": idx.get(("fast_ssd", tag), {}).get("stats", {}).get("hw_settled_ms"),
        "fast_ssd_busy_ms": idx.get(("fast_ssd", tag), {}).get("stats", {}).get("media_busy_ms"),
        "fast_ssd_wall_ms": idx.get(("fast_ssd", tag), {}).get("guest_wall_ms"),
        "real_detail": real_by_key[tr_stem],
    }
    four_way.append(entry)

combined = {
    "kvm_fast_and_ssd": kvm["kvm_fast_and_ssd"],
    "kvm_realtime": kvm["kvm_realtime"],
    "real_sdc_replays": real_rows,
    "four_way_comparison": four_way,
}
out_json = ROOT / "results/filesystems/fs_research_results.json"
out_json.write_text(json.dumps(combined, indent=2))
print(f"Wrote {out_json} ({len(four_way)} 4-way validated filesystem workloads)")

# Build 2x2 Publication Figure: plots/hc620_zoned_fs_research.png
fig, axes = plt.subplots(2, 2, figsize=(15, 11.5))
fig.suptitle(
    "Zoned Filesystem Design-Space Exploration on HGST HC620 (14TB ZBC SMR HDD)\n"
    "Evaluated via QEMU scsi-hddsim-fast (DRAM & NVMe SSD), scsi-hddsim (Real-Time), and Real /dev/sdc",
    fontsize=13.5, fontweight="bold"
)

# Panel A: Radial SMR Data Placement Trade-Off (F2FS Atomic Checkpoint Latency vs Bulk Streaming BW + Tiered LSM)
ax = axes[0, 0]
bands = ["b0_od", "b1_q1", "b2_mid", "b3_pmradj", "b4_id"]
blabels = ["OD\n(z=524+)", "Q1\n(24%)", "Mid\n(50%)", "PMR-Coloc\n(74%, u=0.673)", "ID\n(100%)"]
ckpt_ram = [idx[("fast_ram", f"f2fs_ckpt_{b}")]["stats"]["hw_settled_ms"] / 1000.0 for b in bands]
ckpt_ssd = [idx[("fast_ssd", f"f2fs_ckpt_{b}")]["stats"]["hw_settled_ms"] / 1000.0 for b in bands]
bulk_bw  = [256.0 / (idx[("fast_ram", f"f2fs_bulk256m_{b}")]["stats"]["media_busy_ms"] / 1000.0) for b in bands]

x = np.arange(len(bands))
l1 = ax.plot(x, ckpt_ram, "o-", lw=2.2, color="#d62728", label="F2FS 100×Ckpt Time — Fast-DRAM (s)")
l2 = ax.plot(x, ckpt_ssd, "s--", lw=1.8, color="#ff7f0e", label="F2FS 100×Ckpt Time — Fast-SSD (s)")
# Overlay Real /dev/sdc and Real-Time KVM points at OD (x=0) and 74% (x=3)!
ax.scatter([0, 3],
           [real_by_key["f2fs_ckpt_b0_od"]["elapsed_ms"]/1000.0, real_by_key["f2fs_ckpt_b3_pmradj"]["elapsed_ms"]/1000.0],
           marker="*", s=210, color="#111111", zorder=7, label="Real /dev/sdc Replay (5.91s → 3.97s, -32.7%)")
ax.scatter([0, 3],
           [idx[("realtime", "f2fs_ckpt_b0_od")]["stats"]["hw_settled_ms"]/1000.0,
            idx[("realtime", "f2fs_ckpt_b3_pmradj")]["stats"]["hw_settled_ms"]/1000.0],
           marker="D", s=85, color="#9467bd", zorder=6, label="QEMU scsi-hddsim Real-Time (5.73s → 3.64s)")
ax.set_xticks(x)
ax.set_xticklabels(blabels, fontsize=8.5)
ax.set_ylabel("100 × Atomic Checkpoint Makespan (s) [Lower = Better]", color="#b2182b")
ax.set_ylim(2.5, 6.6)
ax.grid(True, alpha=0.3)

ax2 = ax.twinx()
l3 = ax2.plot(x, bulk_bw, "^-.", lw=2.0, color="#1f77b4", label="F2FS 256MiB Bulk Media BW (MiB/s)")
ax2.set_ylabel("Sequential Bulk Media Throughput (MiB/s)", color="#1f77b4")
ax2.set_ylim(90, 265)

lines = l1 + l2 + l3
labels = [l.get_label() for l in lines]
h_sc, lab_sc = ax.get_legend_handles_labels()
ax.legend(h_sc + [l3[0]], lab_sc + [l3[0].get_label()], loc="upper right", fontsize=7.5)
ax.set_title("A. F2FS Radial Placement: V-Shaped PMR-Seek Minimum @ 74% vs ZBR Bandwidth")

# Panel B: 4-Way Validation Across Filesystem Workloads (Real /dev/sdc vs RT vs Fast-DRAM vs Fast-SSD)
ax = axes[0, 1]
w_items = [
    ("f2fs_ckpt_b0_od",     "f2fs_ckpt_b0_od",        "F2FS Ckpt\n(OD)"),
    ("f2fs_ckpt_b3_pmradj", "f2fs_ckpt_b3_pmradj",    "F2FS Ckpt\n(74% Coloc)"),
    ("btrfs_seq_256m",      "head2head_seq256m_btrfs","Btrfs\nSeq 256M"),
    ("btrfs_wal_sync",      "head2head_walsync_btrfs","Btrfs\n150×fsync"),
    ("zonefs_abab_256k",    "zonefs_abab_256k",       "ZoneFS\nABAB 256K"),
    ("zonefs_batched_2m",   "zonefs_batched_2m",      "ZoneFS\nBatch 2M"),
]
xb = np.arange(len(w_items))
bw = 0.20
v_real = [real_by_key[t]["elapsed_ms"] / 1000.0 for t, _, _ in w_items]
v_rt   = [idx[("realtime", tg)]["stats"]["hw_settled_ms"] / 1000.0 for _, tg, _ in w_items]
v_ram  = [idx[("fast_ram", tg)]["stats"]["hw_settled_ms"] / 1000.0 for _, tg, _ in w_items]
v_ssd  = [idx[("fast_ssd", tg)]["stats"]["hw_settled_ms"] / 1000.0 for _, tg, _ in w_items]

ax.bar(xb - 1.5*bw, v_real, bw, label="Real /dev/sdc (HC620)", color="#222222")
ax.bar(xb - 0.5*bw, v_rt,   bw, label="scsi-hddsim (Real-Time)", color="#1f77b4")
ax.bar(xb + 0.5*bw, v_ram,  bw, label="scsi-hddsim-fast (DRAM)", color="#2ca02c")
ax.bar(xb + 1.5*bw, v_ssd,  bw, label="scsi-hddsim-fast (SSD)",  color="#ff7f0e")
ax.set_xticks(xb)
ax.set_xticklabels([lbl for _, _, lbl in w_items], fontsize=8.5)
ax.set_ylabel("Hardware Completion Time (seconds)")
ax.set_title("B. 4-Way Fidelity: Real /dev/sdc vs Real-Time vs Fast-DRAM vs Fast-SSD")
ax.grid(True, axis="y", alpha=0.3)
ax.legend(fontsize=8)

# Panel C: Stacked Actuator Busy-Time Decomposition Across Filesystem Choices (from scsi-hddsim-fast)
ax = axes[1, 0]
decomp_cases = [
    ("lsm_naive_od",              "LSM All-OD\n(Naive)"),
    ("lsm_naive_pmradj",          "LSM All-74%\n(Coloc Only)"),
    ("lsm_radial_tiered",         "LSM Tiered\n(74%+OD)"),
    ("f2fs_6stream_logs2",        "F2FS 6-Strm\nlogs=2"),
    ("f2fs_6stream_logs6",        "F2FS 6-Strm\nlogs=6"),
    ("zonefs_abab_256k",          "ZoneFS\nABAB 256K"),
    ("zonefs_batched_2m",         "ZoneFS\nBatch 2M"),
    ("head2head_mixedrw_zonefs",  "Mixed R/W\nZoneFS"),
    ("head2head_mixedrw_f2fs",    "Mixed R/W\nF2FS"),
    ("head2head_mixedrw_btrfs",   "Mixed R/W\nBtrfs"),
]
xc = np.arange(len(decomp_cases))
fg_seek = np.array([idx[("fast_ram", k)]["stats"]["fg_seek_ms"]/1e3 for k, _ in decomp_cases])
fg_rot  = np.array([idx[("fast_ram", k)]["stats"]["fg_rot_ms"]/1e3  for k, _ in decomp_cases])
fg_xfer = np.array([(idx[("fast_ram", k)]["stats"]["fg_rd_xfer_ms"] + idx[("fast_ram", k)]["stats"]["fg_wr_xfer_ms"] + idx[("fast_ram", k)]["stats"]["fg_rearm_ms"])/1e3 for k, _ in decomp_cases])
dst_sk  = np.array([idx[("fast_ram", k)]["stats"]["dst_seek_ms"]/1e3 for k, _ in decomp_cases])
dst_rx  = np.array([(idx[("fast_ram", k)]["stats"]["dst_rot_ms"] + idx[("fast_ram", k)]["stats"]["dst_xfer_ms"])/1e3 for k, _ in decomp_cases])

b0 = np.zeros(len(decomp_cases))
for arr, col, lab in [
    (fg_seek, "#d62728", "FG Seek"),
    (fg_rot,  "#ff9896", "FG Rotation"),
    (fg_xfer, "#1f77b4", "FG Media Xfer/Rearm"),
    (dst_sk,  "#ff7f0e", "WCE Destage Seek"),
    (dst_rx,  "#2ca02c", "WCE Destage Rot+Xfer"),
]:
    ax.bar(xc, arr, 0.58, bottom=b0, color=col, label=lab)
    b0 += arr

ax.set_xticks(xc)
ax.set_xticklabels([lbl for _, lbl in decomp_cases], rotation=28, ha="right", fontsize=8)
ax.set_ylabel("Accumulated Actuator Busy Time (seconds)")
ax.set_title("C. Hardware Busy-Time Decomposition Explaining Filesystem Bottlenecks")
ax.grid(True, axis="y", alpha=0.3)
ax.legend(fontsize=7.8, ncol=2)

# Panel D: Wall-Clock Speedup of scsi-hddsim-fast (DRAM vs NVMe SSD) over Emulated SMR HDD Time
ax = axes[1, 1]
sp_cases = [
    ("f2fs_ckpt_b0_od",           "F2FS Ckpt (OD)"),
    ("lsm_naive_od",              "LSM Compaction+WAL"),
    ("f2fs_6stream_logs6",        "F2FS 6-Stream"),
    ("zonefs_abab_256k",          "ZoneFS ABAB 256K"),
    ("head2head_seq256m_ext4_pmr","Ext4 PMR Seq256M"),
    ("head2head_mixedrw_f2fs",    "F2FS Mixed R/W"),
    ("head2head_mixedrw_btrfs",   "Btrfs Mixed R/W"),
    ("head2head_walsync_ext4_pmr","Ext4 PMR fsync"),
]
xd = np.arange(len(sp_cases))
sp_ram = [idx[("fast_ram", k)]["stats"]["speedup_x"] for k, _ in sp_cases]
sp_ssd = [idx[("fast_ssd", k)]["stats"]["speedup_x"] for k, _ in sp_cases]
ax.barh(xd - 0.18, sp_ram, 0.35, color="#2ca02c", label="scsi-hddsim-fast (DRAM ram=on)")
ax.barh(xd + 0.18, sp_ssd, 0.35, color="#ff7f0e", label="scsi-hddsim-fast (Local NVMe SSD)")
ax.axvline(1.0, color="k", linestyle="--", lw=1.0, label="1.0× Real-Time SMR HDD")
ax.set_yticks(xd)
ax.set_yticklabels([lbl for _, lbl in sp_cases], fontsize=8.5)
ax.set_xlabel("Evaluation Speedup Factor (Simulated HW Time / Host Wall Time)")
ax.set_title("D. Fast-Mode Evaluation Speedup (DRAM & NVMe SSD vs Real-Time SMR)")
ax.grid(True, axis="x", alpha=0.3)
ax.legend(fontsize=8)

plt.tight_layout(rect=[0, 0, 1, 0.94])
out_png = ROOT / "results/figures/hc620_zoned_fs_research.png"
plt.savefig(out_png, dpi=160)
print(f"Saved {out_png}")

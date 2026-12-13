#!/usr/bin/env python3
"""
experiments/btl/plot_btl_architecture.py
Generates a crisp 4-panel architectural blueprint figure:
  results/figures/hc620_btl_architecture.png
"""
import pathlib
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import FancyBboxPatch, FancyArrowPatch, Rectangle

ROOT = pathlib.Path(__file__).resolve().parents[2]
OUT_PNG = ROOT / "results/figures/hc620_btl_architecture.png"
OUT_PNG.parent.mkdir(parents=True, exist_ok=True)


def add_box(ax, x, y, w, h, text, fc="#f8f9fa", ec="#333333", lw=1.4,
            fontsize=7.6, weight="normal", text_color="#111111", radius=0.015):
    patch = FancyBboxPatch(
        (x, y), w, h,
        boxstyle=f"round,pad=0.004,rounding_size={radius}",
        facecolor=fc, edgecolor=ec, linewidth=lw, zorder=3
    )
    ax.add_patch(patch)
    ax.text(x + w / 2.0, y + h / 2.0, text, ha="center", va="center",
            fontsize=fontsize, fontweight=weight, color=text_color, zorder=4,
            linespacing=1.24)
    return patch


def add_arrow(ax, x0, y0, x1, y1, label="", color="#333333", lw=1.6, ls="-",
              rad=0.0, lx=0.0, ly=0.0, fontsize=7.2):
    arr = FancyArrowPatch(
        (x0, y0), (x1, y1),
        arrowstyle="-|>,head_length=5.5,head_width=3.4",
        connectionstyle=f"arc3,rad={rad}",
        color=color, linewidth=lw, linestyle=ls, zorder=5
    )
    ax.add_patch(arr)
    if label:
        mx = 0.5 * (x0 + x1) + lx
        my = 0.5 * (y0 + y1) + ly
        ax.text(mx, my, label, ha="center", va="center", fontsize=fontsize,
                color=color, fontweight="bold", zorder=6,
                bbox=dict(boxstyle="round,pad=0.14", fc="white", ec="none", alpha=0.92))


def build_figure():
    fig, axes = plt.subplots(2, 2, figsize=(17.6, 11.2), dpi=190)
    fig.patch.set_facecolor("white")
    fig.suptitle(
        "HC620-BTL Unified Architecture: 14 TB ZBC SMR HDD With & Without 0.1% (14 GiB) Intel Optane M10",
        fontsize=14.0, fontweight="bold", y=0.975
    )

    for row in axes:
        for ax in row:
            ax.set_xlim(0, 1)
            ax.set_ylim(0, 1)
            ax.axis("off")

    # =========================================================================
    # PANEL A (Top-Left): Unified 3-Tier Data & Control Plane
    # =========================================================================
    ax = axes[0, 0]
    ax.add_patch(Rectangle((0.01, 0.01), 0.98, 0.93, fill=False, ec="#cccccc", lw=1.0))
    ax.text(0.50, 0.965, "A. Unified Three-Tier Data Plane (--optane <dev> vs. --optane none)",
            ha="center", va="center", fontsize=11.0, fontweight="bold", color="#1a1a1a")

    add_box(ax, 0.10, 0.79, 0.80, 0.12,
            "Unmodified Linux Filesystems & Databases (/dev/ublkb0)\n"
            "Ext4  |  Btrfs  |  XFS  |  SQLite3 (WAL / DELETE)  |  fio\n"
            "ublk_drv + io_uring  +  8-Thread Parallel Worker Pool",
            fc="#eef3f8", ec="#2b5c8f", lw=1.6, fontsize=8.0, weight="bold")

    add_box(ax, 0.19, 0.62, 0.62, 0.095,
            "Request Classifier & L1 / L2 Sequencer\n"
            "(Seq >= 128 KiB?   FUA / FLUSH?   UBLK_IO_F_META?)",
            fc="#fff8e7", ec="#b8860b", lw=1.4, fontsize=7.9, weight="bold")
    add_arrow(ax, 0.50, 0.79, 0.50, 0.715, color="#2b5c8f")

    # Left branch: Sequential Bypass
    add_box(ax, 0.025, 0.35, 0.285, 0.175,
            "8 x 2 MiB DRAM\nStream Coalescers\n- Bypasses Optane & PMR\n- WA = 1.0, 0 TBW Wear",
            fc="#e8f8ee", ec="#1b9e77", lw=1.5, fontsize=7.5, weight="bold")

    # Middle branch: Tier T0 Optane
    add_box(ax, 0.335, 0.35, 0.325, 0.175,
            "Tier T0: Intel Optane (0.1%)\n"
            "(14 GiB M10 / 64 MiB Scaled)\n"
            "- ~15 us FUA/FLUSH WAL\n"
            "- Hot-Dirty Coalescing\n"
            "- REQ_META + LARC S3 Cache",
            fc="#e6f5ff", ec="#0072b2", lw=1.6, fontsize=7.4, weight="bold")

    # Right branch: Tier T1 PMR
    add_box(ax, 0.685, 0.35, 0.29, 0.175,
            "Tier T1: Native CONV PMR\n"
            "(Zones 0..523, 131 GiB)\n"
            "- Dual A/B L1 Checkpoints\n"
            "- +648K Phase-Skip FUA\n"
            "- Write-Anywhere 4K Heap",
            fc="#f4ecf8", ec="#7570b3", lw=1.5, fontsize=7.4, weight="bold")

    add_arrow(ax, 0.32, 0.62, 0.165, 0.525, "Seq >=128K", color="#1b9e77", ly=0.022, fontsize=7.2)
    add_arrow(ax, 0.50, 0.62, 0.50, 0.525, "4K / FUA (Optane)", color="#0072b2", lx=0.0, ly=0.005, fontsize=7.1)
    add_arrow(ax, 0.68, 0.62, 0.83, 0.525, "4K / FUA (No Opt)", color="#7570b3", ly=0.022, fontsize=7.1)

    # Drain T0 -> T1
    add_arrow(ax, 0.66, 0.435, 0.685, 0.435, "", color="#0072b2", lw=1.6)
    ax.text(0.50, 0.305, "Cold Drain T0 -> T1 (Flips T0 Dirty->Clean In-Place: 0 Extra Optane Write!)",
            ha="center", va="center", fontsize=7.1, color="#005b8f", fontweight="bold")

    # Bottom Tier T2 SMR
    add_box(ax, 0.025, 0.045, 0.455, 0.185,
            "Tier T2a: Outer-Diameter SMR (Zones 524+)\n"
            "ONLY Whole 2 MiB Superpages (235-242 MiB/s)\n"
            "Structurally Immune to K=2 <512K ABAB Cliff",
            fc="#dff2e8", ec="#0f6b4f", lw=1.6, fontsize=7.6, weight="bold")

    add_box(ax, 0.51, 0.045, 0.465, 0.185,
            "Tier T2b: PMR-Colocated SMR (Zones 38984+)\n"
            "Preemptible 2 MiB Superpage Fold Target\n"
            "u ~ u_PMR = 0.673 (5.6 ms Seek vs 15.7 ms OD)",
            fc="#fdece6", ec="#d95f02", lw=1.6, fontsize=7.6, weight="bold")

    add_arrow(ax, 0.165, 0.35, 0.22, 0.23, "2 MiB Direct", color="#0f6b4f", lx=-0.06, fontsize=7.2)
    add_arrow(ax, 0.83, 0.35, 0.77, 0.23, "2 MiB Fold\n(exc >= 128)", color="#d95f02", lx=0.065, fontsize=7.2)

    # =========================================================================
    # PANEL B (Top-Right): Two-Level Hybrid Translation in 218.6 MiB RAM
    # =========================================================================
    ax = axes[0, 1]
    ax.add_patch(Rectangle((0.01, 0.01), 0.98, 0.93, fill=False, ec="#cccccc", lw=1.0))
    ax.text(0.50, 0.965, "B. Two-Level Hybrid Translation (218.6 MiB RAM vs. 27.3 GiB Flat 4K Map)",
            ha="center", va="center", fontsize=11.0, fontweight="bold", color="#1a1a1a")

    add_box(ax, 0.03, 0.80, 0.45, 0.11,
            "Naive Flat 4 KiB L2P @ 14 TB:\n3.42B x 8 B = 27.3 GiB (> 14 GiB M10!)",
            fc="#ffecec", ec="#c0392b", lw=1.4, fontsize=7.7, weight="bold", text_color="#900c3f")
    add_box(ax, 0.50, 0.80, 0.47, 0.11,
            "HC620-BTL @ 14 TB + 14 GiB M10:\nL1 47.9M + Rev 25.5M + L2/T0 = 218.6 MiB",
            fc="#e8f8ee", ec="#1b9e77", lw=1.5, fontsize=7.7, weight="bold", text_color="#0f6b4f")

    add_box(ax, 0.12, 0.65, 0.76, 0.095,
            "Host 4 KiB Block Address (lba4k < 2^32 Covers Entire 14 TB)\n"
            "sp_idx = lba4k / 512 (2 MiB Superpage)    |    off = lba4k % 512 (0..511)",
            fc="#f0f4f8", ec="#333333", lw=1.3, fontsize=7.8, weight="bold")

    add_box(ax, 0.03, 0.39, 0.44, 0.175,
            "1. Bounded L2 Exception Hash (8 B/slot)\n"
            "[ lba4k : 32b | T0_bit : 1b | slot : 31b ]\n"
            "- Only stores active un-folded 4K deltas\n"
            "- Auto-rehashes at 25% tombstones",
            fc="#e6f5ff", ec="#0072b2", lw=1.5, fontsize=7.5)

    add_box(ax, 0.50, 0.39, 0.47, 0.175,
            "2. Resident L1 Superpage Table (8 B/2MiB)\n"
            "[ phys_sp : 32b | exc_cnt : 16b | flags | heat ]\n"
            "- Keeps intact base pointer under 4K writes\n"
            "- Reverse SMR map enables WA=0 Zone Reset",
            fc="#e8f8ee", ec="#1b9e77", lw=1.5, fontsize=7.5)

    add_arrow(ax, 0.36, 0.65, 0.25, 0.565, "1st: O(1) Probe", color="#0072b2", lx=-0.06, fontsize=7.2)
    add_arrow(ax, 0.64, 0.65, 0.74, 0.565, "2nd: Fallthrough", color="#1b9e77", lx=0.065, fontsize=7.2)

    ax.text(0.50, 0.315, "Inside One Logical 2 MiB Superpage (512 x 4 KiB Blocks):",
            ha="center", va="center", fontsize=8.1, fontweight="bold", color="#222222")
    sp_x0, sp_y0, sp_w, sp_h = 0.05, 0.20, 0.90, 0.075
    ax.add_patch(Rectangle((sp_x0, sp_y0), sp_w, sp_h, fc="#dff2e8", ec="#0f6b4f", lw=1.4, zorder=3))
    for ex_pos in [0.10, 0.52, 0.55, 0.86]:
        ax.add_patch(Rectangle((sp_x0 + ex_pos * sp_w, sp_y0), 0.022 * sp_w, sp_h,
                               fc="#0072b2", ec="#003f66", lw=1.0, zorder=4))
    ax.text(0.50, 0.165,
            "Green = Clean Base Blocks (Contiguous Read from SMR phys_sp)   |   Blue = 4 KiB L2 Overlays (Read from Optane T0 or PMR T1)",
            ha="center", va="center", fontsize=7.2, color="#1a1a1a", fontweight="bold")

    add_box(ax, 0.05, 0.035, 0.90, 0.095,
            "Superpage Fold (exc_cnt >= 128 or 15 ms Idle Gate): Read 2 MiB Base + Patch L2 Deltas in RAM\n"
            "-> Write 1 Contiguous 2 MiB Superpage to PMR-Colocated SMR & Free All L2 / T1 Slots",
            fc="#fff5eb", ec="#d95f02", lw=1.4, fontsize=7.5, weight="bold", text_color="#8c3b00")

    # =========================================================================
    # PANEL C (Bottom-Left): Physical Platter Radial Layout & Optane Partition
    # =========================================================================
    ax = axes[1, 0]
    ax.add_patch(Rectangle((0.01, 0.01), 0.98, 0.93, fill=False, ec="#cccccc", lw=1.0))
    ax.text(0.50, 0.965, "C. Physical Platter Stroke Layout & 14 GiB Optane M10 Budget",
            ha="center", va="center", fontsize=11.0, fontweight="bold", color="#1a1a1a")

    ax.text(0.50, 0.895, "HC620 Platter Stroke: Outer Diameter (u = 0.00)  --->  Inner Diameter (u = 1.00)",
            ha="center", va="center", fontsize=8.1, fontweight="bold", color="#333333")

    bands = [
        (0.03, 0.37, "Outer Diameter SMR\nZones 524..38699\n242 -> 175 MiB/s\n[Seq 2 MiB Streams]", "#dff2e8", "#0f6b4f"),
        (0.41, 0.19, "CONV PMR\nZones 0..523\nu = 0.673\n[Ckpt/Jrnl/Heap]", "#f4ecf8", "#7570b3"),
        (0.61, 0.21, "Colocated SMR\nZones 38984+\nu ~ 0.67-0.74\n[Hot 2 MiB Folds]", "#fdece6", "#d95f02"),
        (0.83, 0.14, "Inner SMR\n..Zone 52155\n115 MiB/s\n[Cold Tail]", "#eeeeee", "#666666"),
    ]
    for bx, bw, btxt, bfc, bec in bands:
        add_box(ax, bx, 0.56, bw, 0.23, btxt, fc=bfc, ec=bec, lw=1.5, fontsize=7.3, weight="bold")

    add_arrow(ax, 0.50, 0.56, 0.21, 0.56, "Long Stroke: 15.7 ms!", color="#c0392b", ls="--", rad=0.26, ly=-0.068, fontsize=7.3)
    add_arrow(ax, 0.51, 0.79, 0.71, 0.79, "Co-Located: 5.6 ms!", color="#1b9e77", lw=1.8, rad=-0.22, ly=0.048, fontsize=7.3)

    ax.text(0.50, 0.40, "Intel Optane M10 14 GiB (0.1% of 14 TB) Unified Pool (4K Read: 14 us | Sync Write: 15 us | Seq Cap: 145 MB/s):",
            ha="center", va="center", fontsize=7.7, fontweight="bold", color="#004c7a")

    add_box(ax, 0.03, 0.17, 0.18, 0.18,
            "WAL Ring\n(~256 MiB)\nSelf-Describing\nRWF_DSYNC",
            fc="#d4ecff", ec="#0072b2", lw=1.5, fontsize=7.3, weight="bold")
    add_box(ax, 0.22, 0.17, 0.29, 0.18,
            "Dirty Write-Back Quota\n(25% Target / 45% Cap)\nCoalesces jbd2 / SQLite\n0 HDD Seeks on FLUSH",
            fc="#bde3ff", ec="#005b8f", lw=1.5, fontsize=7.3, weight="bold")
    add_box(ax, 0.52, 0.17, 0.45, 0.18,
            "Clean 4K Read + REQ_META Cache (55%-95%)\n"
            "- REQ_META Pinned on 1st Touch (<=25%)\n"
            "- Data Admitted on 2nd Miss (4x LARC)\n"
            "- Seq Reads >=256K Bypass (8.8x Less Wear)",
            fc="#eef9ff", ec="#0072b2", lw=1.5, fontsize=7.2)

    add_box(ax, 0.03, 0.035, 0.94, 0.09,
            "Dynamic Boundary: Draining a dirty T0 slot to T1 PMR clears T0F_DIRTY in-place -> becomes clean cache with 0 extra Optane writes!",
            fc="#eefaf4", ec="#1b9e77", lw=1.3, fontsize=7.3, weight="bold", text_color="#0f6b4f")

    # =========================================================================
    # PANEL D (Bottom-Right): Sync Commit & Parallel ublk Timeline Comparison
    # =========================================================================
    ax = axes[1, 1]
    ax.add_patch(Rectangle((0.01, 0.01), 0.98, 0.93, fill=False, ec="#cccccc", lw=1.0))
    ax.text(0.50, 0.965, "D. Why Sync Commits & Concurrent Reads Speed Up (Timeline)",
            ha="center", va="center", fontsize=11.0, fontweight="bold", color="#1a1a1a")

    ax.text(0.03, 0.875, "1. Linux dm-zoned / jbd2 Sync Commit (16.8 ms/tx, +256 MiB Reclaim Stalls):",
            ha="left", va="center", fontsize=7.9, fontweight="bold", color="#b03a00")
    add_box(ax, 0.03, 0.755, 0.23, 0.085, "Write Data (8.2 ms)", fc="#ffd8b8", ec="#d95f02", fontsize=7.3, weight="bold")
    add_box(ax, 0.27, 0.755, 0.39, 0.085, "FLUSH + 1-Rev Slip (+8.56 ms!)", fc="#ffb3a7", ec="#c0392b", fontsize=7.3, weight="bold")
    add_box(ax, 0.67, 0.755, 0.30, 0.085, "256M Reclaim = 1.69s Stall", fc="#ffdede", ec="#900c3f", fontsize=7.2, weight="bold")

    ax.text(0.03, 0.665, "2. HC620-BTL Standalone (--optane none: Coprime +648 KiB Phase-Skip FUA = 4.26 ms):",
            ha="left", va="center", fontsize=7.9, fontweight="bold", color="#4a3b8c")
    add_box(ax, 0.03, 0.535, 0.38, 0.095,
            "1x 8K Self-Describing FUA @ +81 Slot\n(gcd(81,16384)=1 -> 235 tx/s, 0 Slip)",
            fc="#eae4f8", ec="#7570b3", fontsize=7.2, weight="bold")
    add_box(ax, 0.42, 0.535, 0.55, 0.095,
            "L2 Points Directly to Journal Payload (0 Double-Write)\nPreemptible 2 MiB Fold Bounds Read p99 to 48 ms (35x Lower)",
            fc="#f4ecf8", ec="#7570b3", fontsize=7.2)

    ax.text(0.03, 0.445, "3. HC620-BTL + 0.1% Optane M10 (15-84 us Sync + 8-Worker Non-Blocking Reads):",
            ha="left", va="center", fontsize=7.9, fontweight="bold", color="#0b6648")
    add_box(ax, 0.03, 0.31, 0.28, 0.10,
            "Optane CoW + WAL\nRWF_DSYNC: 15-84 us\n(451 SQLite WAL tx/s)",
            fc="#d8f5e8", ec="#1b9e77", fontsize=7.2, weight="bold")
    add_box(ax, 0.32, 0.31, 0.65, 0.10,
            "8-Worker Parallel ublk Pool (t0_pins[] + op_seq Retry):\n"
            "Optane Read Hits Finish in ~25 us While HDD Seeks via NCQ=32",
            fc="#e6f5ff", ec="#0072b2", fontsize=7.2, weight="bold")

    add_box(ax, 0.03, 0.035, 0.94, 0.22,
            "Power-Cut Crash Recovery Protocol (Verified by Automated LBA-Version Oracle):\n"
            "1. Load highest-gen valid CRC32 Superblock + L1 Table from Slot A or Slot B in PMR Zone 0\n"
            "2. Scan PMR Journal Ring + Optane WAL Ring -> filter valid CRC32 & ckpt_gen_floor -> sort by seq\n"
            "3. Replay L1/L2 updates in seq order & reconcile ZBC Write Pointers via BLKREPORTZONE",
            fc="#f8f9fa", ec="#2b5c8f", lw=1.4, fontsize=7.4)

    fig.subplots_adjust(left=0.015, right=0.985, bottom=0.018, top=0.932, wspace=0.035, hspace=0.085)
    fig.savefig(OUT_PNG)
    plt.close(fig)
    print("Wrote", OUT_PNG)


if __name__ == "__main__":
    build_figure()

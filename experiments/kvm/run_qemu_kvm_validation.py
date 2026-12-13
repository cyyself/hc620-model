#!/usr/bin/env python3
"""
Step 8 — Live QEMU (-accel kvm) Heavy-Load Fidelity Validation Suite
Runs ZBD-enabled fio inside Linux 7.2.11 KVM against:
  1. scsi-hddsim      (Real-Time hardware timing emulator -> live guest fio BW/IOPS/latency)
  2. scsi-hddsim-fast (DRAM ram=on -> virtual settled makespan + media_busy_ms + wall speedup)
  3. scsi-hddsim-fast (NVMe SSD    -> virtual settled makespan + media_busy_ms + wall speedup)
and compares 1-to-1 against measured real /dev/sdc (HGST HC620 14TB) in hc620_heavy_results.json.
"""
import json
import math
import pathlib
import shutil
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
VMDIR = ROOT / "build/vm"
VMDIR.mkdir(parents=True, exist_ok=True)
QEMU = str(ROOT / "build/qemu/qemu-system-x86_64")
KERNEL = "/boot/vmlinuz-7.2.11+deb13-amd64"
INITRD = str(VMDIR / "initramfs.cpio.gz")

GUEST_KVM_VAL_PY = r'''#!/usr/bin/env python3
import json
import mmap
import os
import subprocess
import sys
import time

PASS_MODE = sys.argv[1]  # "rt" or "fast"
OUT_PATH = "/mnt/vmshare/kvm_val_out.json"
ZONE_SEC = 524288
ZONE_MIB = 256

def sh(cmd):
    return subprocess.check_output(cmd, shell=True, text=True)

def hdd_reset(dev):
    subprocess.run(["hddsim_ctl", "reset", dev], check=True, stdout=subprocess.DEVNULL)

def hdd_stats(dev):
    return json.loads(subprocess.check_output(["hddsim_ctl", "stats", dev, "--settle", "--json"], text=True))

def run_fio_json(args_list):
    cmd = ["fio", "--output-format=json", "--eta=never"] + args_list
    raw = subprocess.check_output(cmd, text=True, stderr=subprocess.DEVNULL)
    j = json.loads(raw[raw.index("{"):])
    rd_bw_kib = sum(jb["read"]["bw"] for jb in j["jobs"])
    wr_bw_kib = sum(jb["write"]["bw"] for jb in j["jobs"])
    rd_iops = sum(jb["read"]["iops"] for jb in j["jobs"])
    wr_iops = sum(jb["write"]["iops"] for jb in j["jobs"])
    rd_bytes = sum(jb["read"]["io_bytes"] for jb in j["jobs"])
    wr_bytes = sum(jb["write"]["io_bytes"] for jb in j["jobs"])
    j0 = j["jobs"][0]
    r_p50_us = j0["read"].get("clat_ns", {}).get("percentile", {}).get("50.000000", 0) / 1000.0
    w_p50_us = j0["write"].get("clat_ns", {}).get("percentile", {}).get("50.000000", 0) / 1000.0
    return {
        "fio_bw_mib_s": (rd_bw_kib + wr_bw_kib) / 1024.0,
        "fio_iops": rd_iops + wr_iops,
        "io_mib": (rd_bytes + wr_bytes) / 1048576.0,
        "io_ops": round(sum(jb["read"]["total_ios"] + jb["write"]["total_ios"] for jb in j["jobs"])),
        "r_p50_ms": r_p50_us / 1000.0,
        "w_p50_ms": w_p50_us / 1000.0,
        "jobs": j["jobs"],
    }

def hdd_raw_stats(dev):
    """Stats without --settle: in fast mode --settle drains the write cache."""
    return json.loads(subprocess.check_output(["hddsim_ctl", "stats", dev, "--json"], text=True))

# Cell order of experiments/hardware/hc620_heavy_matrix.py. On the drive each cell
# starts with the write cache the previous cell left behind, so before measuring a
# CMR cell we replay its predecessor (unmeasured) to give the model the same cache.
MATRIX_ORDER = [(r, b, q) for r in (100, 70, 50, 30, 0)
                for b in ("4k", "16k", "64k", "256k", "1024k") for q in (1, 4, 16, 32, 64)]

def hw_predecessor(cell):
    i = MATRIX_ORDER.index(cell)
    return MATRIX_ORDER[i - 1] if i > 0 else None

def pmr_fio_args(dev, ratio, bs_s, qd, name="pmr_cell"):
    rw_arg = "randread" if ratio == 100 else ("randwrite" if ratio == 0 else "randrw")
    eng = "psync" if qd == 1 else "libaio"
    args = [
        f"--name={name}", f"--filename={dev}", f"--rw={rw_arg}",
        "--offset=0", "--size=4g", f"--bs={bs_s}", "--direct=1",
        f"--ioengine={eng}", f"--iodepth={qd}", "--randrepeat=1", "--randseed=777",
    ]
    if 0 < ratio < 100:
        args.append(f"--rwmixread={ratio}")
    return args

def warm_pmr_cache(dev, cell, is_rt):
    pred = hw_predecessor(cell)
    if pred is None or (cell[0] == 100 and pred[0] == 100):
        return  # no writes on either side: the cache state does not matter
    pr, pb, pq = pred
    args = pmr_fio_args(dev, pr, pb, pq, name="pmr_warm")
    if is_rt:
        args += ["--time_based=1", "--runtime=5.5"]
    else:
        kb = int(pb[:-1])
        n = max(4000 if kb <= 16 else 0, (96 * 1024) // kb)  # enough to fill the cache
        n = int(n / max(0.3, (100 - pr) / 100.0))
        args += [f"--number_ios={n}"]
    run_fio_json(args)

def prepopulate_smr_half(dev, start_z, count_z):
    sh(f"blkzone reset -o {start_z * ZONE_SEC} -c {count_z} {dev}")
    fd = os.open(dev, os.O_WRONLY | os.O_DIRECT)
    mm = mmap.mmap(-1, 4 * 1024 * 1024)
    mm[:] = b"\x5a" * (4 * 1024 * 1024)
    try:
        for z in range(start_z, start_z + count_z):
            base_b = z * ZONE_MIB * 1024 * 1024
            for c in range(32):  # 32 x 4 MiB = 128 MiB (50% of 256 MiB zone)
                os.pwritev(fd, [mm], base_b + c * 4 * 1024 * 1024)
        os.fsync(fd)
    finally:
        mm.close()
        os.close(fd)

CELLS = [
    # Pure Read across BS & QD
    (100, "4k",   1),
    (100, "4k",   16),
    (100, "4k",   32),
    (100, "4k",   64),
    (100, "64k",  32),
    (100, "256k", 1),
    (100, "256k", 32),
    (100, "1024k",32),
    # 50/50 Mixed R/W
    (50,  "4k",   1),
    (50,  "4k",   32),
    (50,  "64k",  16),
    (50,  "256k", 32),
    # Pure Write across BS & QD
    (0,   "4k",   1),
    (0,   "4k",   32),
    (0,   "64k",  32),
    (0,   "256k", 32),
    (0,   "1024k",32),
]

# Approximate IO counts for fast mode (where time_based=1 would run 100x more IOs at DRAM speed!)
def io_budget_mib(ratio, bs_s, qd, is_smr=False):
    bs_kb = int(bs_s[:-1])
    if bs_kb == 4:
        if is_smr and ratio == 0:
            n_ios = 3000 if qd == 1 else 6000
        else:
            n_ios = 350 if qd == 1 else 1400
    elif bs_kb == 64:
        n_ios = 2000 if (is_smr and ratio == 0) else 1200
    elif bs_kb == 256:
        n_ios = 320 if qd == 1 else 800
    else:
        n_ios = 320
    return max(4, (n_ios * bs_kb) // 1024), n_ios

devs = [("realtime", "/dev/sda")] if PASS_MODE == "rt" else [("fast_ram", "/dev/sda"), ("fast_ssd", "/dev/sdb")]
all_out = {}

for mode_name, dev in devs:
    is_rt = (mode_name == "realtime")
    res = {"pmr_cells": [], "smr_cells": [], "radial_cells": [], "open_zone_cells": [], "hybrid_pmr_smr": []}
    print(f"=== Running KVM Validation on {mode_name} ({dev}) ===", flush=True)

    # 1. PMR Heavy Matrix Subset (Zones 0..15 = 4 GiB)
    for ratio, bs_s, qd in CELLS:
        hdd_reset(dev)
        warm_pmr_cache(dev, (ratio, bs_s, qd), is_rt)
        st0 = hdd_raw_stats(dev)
        args = pmr_fio_args(dev, ratio, bs_s, qd)
        if is_rt:
            args += ["--time_based=1", "--ramp_time=1", "--runtime=3"]
        else:
            _, n_ios = io_budget_mib(ratio, bs_s, qd, is_smr=False)
            args += [f"--number_ios={n_ios}"]
        t0 = time.monotonic()
        fj = run_fio_json(args)
        wall_s = time.monotonic() - t0
        st1 = hdd_raw_stats(dev)
        st = hdd_stats(dev)
        # Measure from the end of the warm-up, not from the reset.
        st = dict(st)
        st["hw_elapsed_ms"] = st1["hw_elapsed_ms"] - st0["hw_elapsed_ms"]
        st["hw_settled_ms"] = st["hw_settled_ms"] - st0["hw_elapsed_ms"]
        st["media_busy_ms"] = st["media_busy_ms"] - st0["media_busy_ms"]
        hw_s = st["hw_elapsed_ms"] / 1000.0
        eff_bw = fj["fio_bw_mib_s"] if is_rt else (fj["io_mib"] / hw_s if hw_s > 0 else 0.0)
        eff_iops = fj["fio_iops"] if is_rt else (fj["io_ops"] / hw_s if hw_s > 0 else 0.0)
        eff_speedup = (hw_s / wall_s) if (not is_rt and wall_s > 0) else 1.0
        res["pmr_cells"].append({
            "read_ratio": ratio, "bs": bs_s, "qd": qd,
            "bw_mib_s": round(eff_bw, 3), "iops": round(eff_iops, 2),
            "r_p50_ms": round(fj["r_p50_ms"], 3), "w_p50_ms": round(fj["w_p50_ms"], 3),
            "wall_ms": round(wall_s * 1000.0, 2), "hw_elapsed_ms": st["hw_elapsed_ms"],
            "hw_settled_ms": st["hw_settled_ms"],
            "media_busy_ms": st["media_busy_ms"], "speedup_x": round(eff_speedup, 2),
        })
        print(f"  [{mode_name} PMR] r={ratio:3d} bs={bs_s:5s} qd={qd:2d} -> bw={eff_bw:6.2f} MiB/s, iops={eff_iops:7.1f} (speedup={eff_speedup:.1f}x)", flush=True)

    # 2. SMR ZBD Heavy Matrix Subset (Zones 16..47 = 32 OD SWR zones, half-full preconditioned, max_open_zones=8)
    prepopulate_smr_half(dev, 16, 32)
    for ratio, bs_s, qd in CELLS:
        if ratio < 100:
            # Reset 8 zones (16..23) and keep 24..47 half-full if writes might fill zones, or reset & refill quick
            if bs_s in ("256k", "1024k"):
                prepopulate_smr_half(dev, 16, 16)
        hdd_reset(dev)
        rw_arg = "randread" if ratio == 100 else ("randwrite" if ratio == 0 else "randrw")
        eng = "psync" if qd == 1 else "libaio"
        args = [
            "--name=smr_cell", f"--filename={dev}", f"--rw={rw_arg}", "--zonemode=zbd",
            f"--offset={16 * ZONE_MIB}m", f"--size={32 * ZONE_MIB}m", "--max_open_zones=8",
            f"--bs={bs_s}", "--direct=1", f"--ioengine={eng}", f"--iodepth={qd}",
            "--randrepeat=1", "--randseed=888",
        ]
        if 0 < ratio < 100:
            args.append(f"--rwmixread={ratio}")
        if is_rt:
            args += ["--time_based=1", "--ramp_time=1", "--runtime=3"]
        else:
            _, n_ios = io_budget_mib(ratio, bs_s, qd, is_smr=True)
            args += [f"--number_ios={n_ios}"]
        t0 = time.monotonic()
        fj = run_fio_json(args)
        wall_s = time.monotonic() - t0
        st = hdd_stats(dev)
        hw_s = st["hw_elapsed_ms"] / 1000.0
        eff_bw = fj["fio_bw_mib_s"] if is_rt else (fj["io_mib"] / hw_s if hw_s > 0 else 0.0)
        eff_iops = fj["fio_iops"] if is_rt else (fj["io_ops"] / hw_s if hw_s > 0 else 0.0)
        eff_speedup = (hw_s / wall_s) if (not is_rt and wall_s > 0) else 1.0
        res["smr_cells"].append({
            "read_ratio": ratio, "bs": bs_s, "qd": qd,
            "bw_mib_s": round(eff_bw, 3), "iops": round(eff_iops, 2),
            "r_p50_ms": round(fj["r_p50_ms"], 3), "w_p50_ms": round(fj["w_p50_ms"], 3),
            "wall_ms": round(wall_s * 1000.0, 2), "hw_elapsed_ms": st["hw_elapsed_ms"],
            "hw_settled_ms": st["hw_settled_ms"],
            "media_busy_ms": st["media_busy_ms"], "speedup_x": round(eff_speedup, 2),
        })
        print(f"  [{mode_name} SMR] r={ratio:3d} bs={bs_s:5s} qd={qd:2d} -> bw={eff_bw:6.2f} MiB/s, iops={eff_iops:7.1f} (speedup={eff_speedup:.1f}x)", flush=True)

    # 3. Radial ZBR Heavy Sweep (PMR z=0, SMR_OD z=16, SMR_MID z=120, SMR_ID z=272 on 320-zone disk!)
    # Note: with nr_zones=320, pmr_zones=16 -> nsmr=304, b_std=60:
    #   b0 OD = 16..75 (ref 600+), b2 MID = 136..195 (ref 26324+), b3 74% = 196..255 (ref 38984+), b4 ID = 256..319 (ref 52090+)
    radial_bands = [
        ("PMR",     0,   16, False),
        ("SMR_OD",  16,  16, True),
        ("SMR_MID", 136, 16, True),
        ("SMR_ID",  260, 16, True),
    ]
    for reg_name, sz, nz, is_smr in radial_bands:
        if is_smr:
            sh(f"blkzone reset -o {sz * ZONE_SEC} -c {nz} {dev}")
        # 3a. seqwrite_256k_qd32 (512 MiB across 2 zones)
        hdd_reset(dev)
        z_args = ["--zonemode=zbd"] if is_smr else []
        fj_w = run_fio_json([
            "--name=rad_sw", f"--filename={dev}", "--rw=write",
            f"--offset={sz * ZONE_MIB}m", "--size=512m", "--bs=256k",
            "--direct=1", "--ioengine=libaio", "--iodepth=32", "--end_fsync=1",
        ] + z_args)
        st_w = hdd_stats(dev)
        bw_w = fj_w["fio_bw_mib_s"] if is_rt else (512.0 / (st_w["hw_settled_ms"] / 1000.0))
        res["radial_cells"].append({"region": reg_name, "workload": "seqwrite_256k_qd32", "bw_mib_s": round(bw_w, 3), "speedup_x": st_w["speedup_x"]})

        # 3b. seqread_256k_qd32 (512 MiB)
        # Evict read cache by reading Zone 15 first
        subprocess.run(["fio", "--name=ev", f"--filename={dev}", "--rw=randread", f"--offset={15*ZONE_MIB}m", "--size=64m", "--bs=4k", "--direct=1", "--number_ios=64", "--eta=never"], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        hdd_reset(dev)
        fj_r = run_fio_json([
            "--name=rad_sr", f"--filename={dev}", "--rw=read",
            f"--offset={sz * ZONE_MIB}m", "--size=512m", "--bs=256k",
            "--direct=1", "--ioengine=libaio", "--iodepth=32",
        ])
        st_r = hdd_stats(dev)
        bw_r = fj_r["fio_bw_mib_s"] if is_rt else (512.0 / (st_r["hw_settled_ms"] / 1000.0))
        res["radial_cells"].append({"region": reg_name, "workload": "seqread_256k_qd32", "bw_mib_s": round(bw_r, 3), "speedup_x": st_r["speedup_x"]})

        # 3c. randread_4k_qd1 & randread_4k_qd32 across the 512 MiB populated span (2 zones, same as real hardware radial_heavy!)
        for qd_rr, wname, n_rr in [(1, "randread_4k_qd1", 350), (32, "randread_4k_qd32", 1400)]:
            hdd_reset(dev)
            eng = "psync" if qd_rr == 1 else "libaio"
            rr_args = [
                "--name=rad_rr", f"--filename={dev}", "--rw=randread",
                f"--offset={sz * ZONE_MIB}m", f"--size={16 * ZONE_MIB if not is_smr else 2 * ZONE_MIB}m",
                "--bs=4k", "--direct=1", f"--ioengine={eng}", f"--iodepth={qd_rr}",
                f"--number_ios={n_rr}", "--randrepeat=1", "--randseed=505",
            ]
            fj_rr = run_fio_json(rr_args)
            st_rr = hdd_stats(dev)
            bw_rr = fj_rr["fio_bw_mib_s"] if is_rt else (fj_rr["io_mib"] / (st_rr["hw_settled_ms"] / 1000.0))
            iops_rr = fj_rr["fio_iops"] if is_rt else (fj_rr["io_ops"] / (st_rr["hw_settled_ms"] / 1000.0))
            res["radial_cells"].append({"region": reg_name, "workload": wname, "bw_mib_s": round(bw_rr, 3), "iops": round(iops_rr, 2), "speedup_x": st_rr["speedup_x"]})
        print(f"  [{mode_name} RADIAL {reg_name:7s}] seqR={bw_r:6.2f} MiB/s | seqW={bw_w:6.2f} MiB/s", flush=True)

    # 4. Open-Zone Scaling K = 1, 2, 4, 8, 16, 32, 64, 128 (zbd_randwrite_64k_qd32)
    for k_open in [1, 2, 4, 8, 16, 32, 64, 128]:
        span_z = max(k_open, 8)
        sh(f"blkzone reset -o {16 * ZONE_SEC} -c {span_z} {dev}")
        hdd_reset(dev)
        oz_args = [
            "--name=oz", f"--filename={dev}", "--rw=randwrite", "--zonemode=zbd",
            f"--offset={16 * ZONE_MIB}m", f"--size={span_z * ZONE_MIB}m",
            f"--max_open_zones={k_open}", "--bs=64k", "--direct=1",
            "--ioengine=libaio", "--iodepth=32", "--randrepeat=1", "--randseed=303",
        ]
        if is_rt:
            oz_args += ["--time_based=1", "--ramp_time=1", "--runtime=3"]
        else:
            oz_args += ["--number_ios=4096", "--end_fsync=1"]
        fj_oz = run_fio_json(oz_args)
        st_oz = hdd_stats(dev)
        bw_oz = fj_oz["fio_bw_mib_s"] if is_rt else (fj_oz["io_mib"] / (st_oz["hw_settled_ms"] / 1000.0))
        res["open_zone_cells"].append({
            "max_open_zones": k_open, "bw_mib_s": round(bw_oz, 3),
            "pingpong_flushes": st_oz["pingpong_flushes"], "destage_ops": st_oz["destage_ops"],
            "speedup_x": st_oz["speedup_x"],
        })
        print(f"  [{mode_name} OPEN_ZONES K={k_open:3d}] bw={bw_oz:6.2f} MiB/s (pingpong={st_oz['pingpong_flushes']}, destage={st_oz['destage_ops']})", flush=True)

    # 5. Concurrent PMR Metadata (QD=1 50/50 4K) + SMR Data Append (256K QD=1) @ OD (z=16) vs 74% PMR-Colocated (z=196)
    for plc_name, smr_z in [("SMR_OD_LBA_Adjacent", 16), ("SMR_74pct_Physically_CoLocated", 196)]:
        sh(f"blkzone reset -o {smr_z * ZONE_SEC} -c 8 {dev}")
        hdd_reset(dev)
        hyb_args = [
            "--direct=1", "--randrepeat=1", "--randseed=909",
        ]
        if is_rt:
            hyb_args += ["--time_based=1", "--ramp_time=1", "--runtime=3"]
        hyb_args += [
            "--name=pmr_meta", f"--filename={dev}", "--rw=randrw", "--rwmixread=55",
            "--offset=0", "--size=4g", "--bs=4k", "--ioengine=psync",
        ] + ([] if is_rt else ["--number_ios=250"]) + [
            "--name=smr_data", f"--filename={dev}", "--rw=write", "--zonemode=zbd",
            f"--offset={smr_z * ZONE_MIB}m", f"--size={8 * ZONE_MIB}m", "--bs=256k", "--ioengine=psync",
        ] + ([] if is_rt else ["--number_ios=1024"])
        fj_h = run_fio_json(hyb_args)
        st_h = hdd_stats(dev)
        hw_s = st_h["hw_settled_ms"] / 1000.0
        j_meta, j_data = fj_h["jobs"][0], fj_h["jobs"][1]
        if is_rt:
            meta_iops = j_meta["read"]["iops"] + j_meta["write"]["iops"]
            smr_bw = j_data["write"]["bw"] / 1024.0
        else:
            meta_ios = j_meta["read"]["total_ios"] + j_meta["write"]["total_ios"]
            smr_mib = j_data["write"]["io_bytes"] / 1048576.0
            meta_iops = meta_ios / hw_s if hw_s > 0 else 0.0
            smr_bw = smr_mib / hw_s if hw_s > 0 else 0.0
        res["hybrid_pmr_smr"].append({
            "placement": plc_name, "meta_qd": 1,
            "pmr_iops": round(meta_iops, 2), "smr_bw_mib_s": round(smr_bw, 3),
            "fg_seek_ms": st_h["fg_seek_ms"], "dst_seek_ms": st_h["dst_seek_ms"],
        })
        print(f"  [{mode_name} HYBRID {plc_name:30s}] pmr_iops={meta_iops:6.2f}, smr_bw={smr_bw:6.2f} MiB/s", flush=True)

    all_out[mode_name] = res

with open(OUT_PATH, "w") as f:
    json.dump(all_out, f, indent=2)
    f.flush()
    os.fsync(f.fileno())
print(f"=== KVM VALIDATION PASS ({PASS_MODE}) COMPLETE ===", flush=True)
'''


def run_pass(pass_mode: str) -> dict:
    nr_zones = 320  # 80 GiB (16 PMR + 304 SMR across all 5 radial bands, supports K=128 open zones!)
    ssd_img = VMDIR / f"kvm_val_{pass_mode}_80g.raw"
    zmeta = VMDIR / f"kvm_val_{pass_mode}.zmeta"
    if zmeta.exists():
        zmeta.unlink()
    if ssd_img.exists():
        ssd_img.unlink()
    with open(ssd_img, "wb") as f:
        f.truncate(nr_zones * 256 * 1024 * 1024)

    try:
        with tempfile.TemporaryDirectory(dir=str(VMDIR)) as td:
            td_p = pathlib.Path(td)
            (td_p / "bin").mkdir()
            shutil.copy2(str(ROOT / "build/bin/hddsim_ctl"), str(td_p / "bin/hddsim_ctl"))
            (td_p / "val.py").write_text(GUEST_KVM_VAL_PY)
            (td_p / "val.py").chmod(0o755)
            (td_p / "guest_init.sh").write_text(f"""#!/usr/bin/env bash
set -euo pipefail
export PATH="/mnt/vmshare/bin:/mnt/workspace/build/bin:/mnt/workspace/third_party/fio-src:/mnt/workspace/third_party/root/usr/sbin:/mnt/workspace/third_party/root/usr/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export LD_LIBRARY_PATH="/mnt/workspace/third_party/root/usr/lib/x86_64-linux-gnu:/mnt/workspace/third_party/root/lib/x86_64-linux-gnu:${{LD_LIBRARY_PATH:-}}"
for m in scsi_mod sd_mod virtio_scsi; do modprobe "$m" 2>/dev/null || true; done
python3 /mnt/vmshare/val.py {pass_mode}
sync
exec /bin/busybox poweroff -f
""")
            (td_p / "guest_init.sh").chmod(0o755)

            cmd = [
                QEMU, "-accel", "kvm", "-cpu", "host", "-smp", "16", "-m", "16G",
                "-nographic", "-no-reboot", "-kernel", KERNEL, "-initrd", INITRD,
                "-append", "console=ttyS0 quiet panic=-1",
                "-virtfs", "local,path=/,mount_tag=hostroot,security_model=none,readonly=on",
                "-virtfs", f"local,path={td},mount_tag=vmshare,security_model=none",
                "-virtfs", f"local,path={ROOT},mount_tag=workspace,security_model=none,readonly=on",
                "-object", "iothread,id=io0",
                "-device", "virtio-scsi-pci,id=scsi0,iothread=io0,num_queues=4,cmd_per_lun=64",
            ]
            if pass_mode == "fast":
                cmd += [
                    "-device", f"scsi-hddsim-fast,ram=on,bus=scsi0.0,lun=0,nr_zones={nr_zones},pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on",
                    "-drive", f"file={ssd_img},if=none,id=drv_ssd,format=raw,cache=writeback,aio=threads",
                    "-device", f"scsi-hddsim-fast,drive=drv_ssd,bus=scsi0.0,lun=1,nr_zones={nr_zones},pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,zmeta={zmeta}",
                ]
            else:
                cmd += [
                    "-drive", f"file={ssd_img},if=none,id=drv_rt,format=raw,cache=writeback,aio=threads",
                    "-device", f"scsi-hddsim,drive=drv_rt,bus=scsi0.0,lun=0,nr_zones={nr_zones},pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,zmeta={zmeta}",
                ]

            t0 = time.monotonic()
            proc = subprocess.run(cmd, text=True)
            if proc.returncode != 0:
                raise RuntimeError(f"KVM validation pass {pass_mode} failed rc={proc.returncode}")
            print(f"Completed pass {pass_mode} in {time.monotonic()-t0:.1f}s", flush=True)
            return json.loads((td_p / "kvm_val_out.json").read_text())
    finally:
        if ssd_img.exists():
            ssd_img.unlink()
        if zmeta.exists():
            zmeta.unlink()


def main():
    fast_d = run_pass("fast")
    rt_d = run_pass("rt")
    merged = {**fast_d, **rt_d}

    # Compute summary parity statistics against real hc620_heavy_results.json!
    hw = json.load(open(ROOT / "results/hardware/hc620_heavy_results.json"))
    pmr_hw = {(r["read_ratio"], r["bs"], r["qd"]): r["total_bw_mib_s"] for r in hw["pmr_matrix"]}
    smr_hw = {(r["read_ratio"], r["bs"], r["qd"]): r["total_bw_mib_s"] for r in hw["smr_zbd_matrix"]}
    oz_hw  = {r["max_open_zones"]: r["total_bw_mib_s"] for r in hw["open_zone_heavy"]}

    summary = {}
    for m in ["realtime", "fast_ram", "fast_ssd"]:
        pmr_apes, smr_apes, oz_apes = [], [], []
        hw_vec, kvm_vec = [], []
        for c in merged[m]["pmr_cells"]:
            hb = pmr_hw[(c["read_ratio"], c["bs"], c["qd"])]
            kb = c["bw_mib_s"]
            pmr_apes.append(abs(kb - hb) / hb * 100.0)
            hw_vec.append(hb); kvm_vec.append(kb)
        for c in merged[m]["smr_cells"]:
            hb = smr_hw[(c["read_ratio"], c["bs"], c["qd"])]
            kb = c["bw_mib_s"]
            smr_apes.append(abs(kb - hb) / hb * 100.0)
            hw_vec.append(hb); kvm_vec.append(kb)
        for c in merged[m]["open_zone_cells"]:
            hb = oz_hw[c["max_open_zones"]]
            kb = c["bw_mib_s"]
            oz_apes.append(abs(kb - hb) / hb * 100.0)
        pmr_apes.sort(); smr_apes.sort(); oz_apes.sort()
        # Pearson log-R^2 across all 34 PMR+SMR matrix cells
        lx = [math.log10(v + 1e-3) for v in hw_vec]
        ly = [math.log10(v + 1e-3) for v in kvm_vec]
        mx, my = sum(lx)/len(lx), sum(ly)/len(ly)
        num = sum((a - mx)*(b - my) for a, b in zip(lx, ly))
        den = math.sqrt(sum((a - mx)**2 for a in lx) * sum((b - my)**2 for b in ly))
        log_r2 = (num / den) ** 2 if den > 0 else 0.0
        speedups = [c["speedup_x"] for c in merged[m]["pmr_cells"] + merged[m]["smr_cells"]]
        speedups.sort()
        summary[m] = {
            "pmr_median_ape_pct": round(pmr_apes[len(pmr_apes)//2], 2),
            "smr_median_ape_pct": round(smr_apes[len(smr_apes)//2], 2),
            "open_zone_median_ape_pct": round(oz_apes[len(oz_apes)//2], 2),
            "combined_log_r2": round(log_r2, 4),
            "median_speedup_x": round(speedups[len(speedups)//2], 2),
            "max_speedup_x": round(max(speedups), 2),
        }
        print(f"=== SUMMARY [{m:8s}] ===", summary[m], flush=True)

    merged["summary_vs_real_hc620"] = summary
    out_file = ROOT / "results/kvm/qemu_kvm_validation.json"
    out_file.parent.mkdir(parents=True, exist_ok=True)
    out_file.write_text(json.dumps(merged, indent=2))
    print(f"Saved {out_file}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""
Comprehensive Heavy-Load Workload Characterization Suite for ZNS/ZBC SMR HDD
Works identically on:
  1) Real hardware (/dev/sdc HSH721414ALE6M0 14TB Host-Managed SMR HDD)
  2) Small-scale QEMU (-accel kvm) emulated ZNS/ZBC SMR HDD
"""
import argparse
import fcntl
import json
import os
import struct
import subprocess
import sys
import time

SECTOR_SIZE = 512
ZONE_SECTORS_DEFAULT = 524288  # 256 MiB
BLKRESETZONE = 0x40101285  # _IOW(0x12, 133, struct blk_zone_range)


def check_device_safety(dev: str, allow_emulated: bool, any_hc620: bool = False):
    bname = os.path.basename(os.path.realpath(dev))
    zoned_path = f"/sys/block/{bname}/queue/zoned"
    size_path = f"/sys/block/{bname}/size"
    chunk_path = f"/sys/block/{bname}/queue/chunk_sectors"
    model_path = f"/sys/block/{bname}/device/model"

    with open(zoned_path) as f:
        zoned = f.read().strip()
    if zoned != "host-managed":
        raise RuntimeError(f"SAFETY ABORT: {dev} zoned={zoned}, expected host-managed")

    with open(size_path) as f:
        total_sectors = int(f.read().strip())
    with open(chunk_path) as f:
        chunk_sectors = int(f.read().strip())

    model = "UNKNOWN"
    if os.path.exists(model_path):
        with open(model_path) as f:
            model = f.read().strip()

    if any_hc620:
        if not model.startswith(("HSH721414", "HGST HSH721414")) or total_sectors != 27344764928:
            raise RuntimeError(f"SAFETY ABORT: {dev} is not a 14 TB HC620 (model={model})")
        if os.listdir(f"/sys/block/{bname}/holders"):
            raise RuntimeError(f"SAFETY ABORT: {dev} has holders")
    elif not allow_emulated:
        if dev != "/dev/sdc" or not model.startswith("HSH721414ALE6M0") or total_sectors != 27344764928:
            raise RuntimeError(
                f"SAFETY ABORT: Expected /dev/sdc HSH721414ALE6M0 (27344764928 sectors), "
                f"got dev={dev} model={model} sectors={total_sectors}"
            )
    print(
        f"[OK] Verified zoned target {dev}: model='{model}', "
        f"total_sectors={total_sectors}, chunk_sectors={chunk_sectors}",
        file=sys.stderr,
    )
    return {
        "dev": dev,
        "bname": bname,
        "model": model,
        "total_sectors": total_sectors,
        "chunk_sectors": chunk_sectors,
        "nr_zones": total_sectors // chunk_sectors,
        "zone_bytes": chunk_sectors * SECTOR_SIZE,
    }


def detect_pmr_zones(dev: str) -> int:
    proc = subprocess.Popen(["blkzone", "report", dev], stdout=subprocess.PIPE, text=True)
    pmr = 0
    for line in proc.stdout:
        if "CONVENTIONAL" in line:
            pmr += 1
        elif "SEQ_WRITE" in line:
            break
    proc.terminate()
    proc.wait()
    return pmr


def reset_zones(dev: str, start_zone: int, count: int, chunk_sectors: int):
    start_sec = start_zone * chunk_sectors
    nr_sec = count * chunk_sectors
    subprocess.run(
        ["blkzone", "reset", "-o", str(start_sec), "-c", str(count), dev],
        check=True,
    )


def prefill_pmr(dev: str, start_zone: int, count: int, zone_bytes: int):
    print(f"[PREFILL] Initializing PMR zones {start_zone}..{start_zone+count-1}...", file=sys.stderr)
    off = start_zone * zone_bytes
    sz = count * zone_bytes
    subprocess.run(
        [
            "fio", "--name=prefill_pmr", f"--filename={dev}",
            "--direct=1", "--ioengine=libaio", "--iodepth=16",
            "--rw=write", "--bs=1024k", "--invalidate=0",
            f"--offset={off}", f"--size={sz}", "--end_fsync=1",
            "--output-format=terse",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=True,
    )


def precondition_smr_half_full(dev: str, start_zone: int, count: int, chunk_sectors: int, zone_bytes: int):
    """
    Resets `count` SMR zones and writes the first 50% (e.g. 128 MiB) of EACH zone
    so that:
      - Every zone has 50% real magnetic media below WP (defeats DRAM read cache and unwritten fast-path)
      - Every zone still has 50% sequential write space above WP!
    """
    t0 = time.monotonic()
    reset_zones(dev, start_zone, count, chunk_sectors)
    half_bytes = zone_bytes // 2
    chunk = 4 * 1024 * 1024
    # Use aligned O_DIRECT writes via dd or fio? Even cleaner: python mmap aligned buffer!
    import mmap
    mm = mmap.mmap(-1, chunk, mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
    mm.write(os.urandom(chunk))
    fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
    try:
        steps = half_bytes // chunk
        for z in range(start_zone, start_zone + count):
            base = z * zone_bytes
            for s in range(steps):
                os.pwrite(fd, mm, base + s * chunk)
        os.fsync(fd)
    finally:
        os.close(fd)
        mm.close()
    dt = time.monotonic() - t0
    tot_gib = (count * half_bytes) / (1024**3)
    print(
        f"[PRECOND] SMR zones {start_zone}..{start_zone+count-1} ({tot_gib:.2f} GiB half-filled) in {dt:.1f}s",
        file=sys.stderr,
    )


def extract_fio_metrics(job: dict) -> dict:
    out = {}
    for op in ("read", "write"):
        d = job.get(op, {})
        io_bytes = d.get("io_bytes", 0)
        clat = d.get("clat_ns", {})
        lat = d.get("lat_ns", {})
        pct = clat.get("percentile", {})
        out[op] = {
            "io_bytes": io_bytes,
            "bw_kib_s": d.get("bw", 0.0),
            "bw_mib_s": d.get("bw_bytes", 0.0) / (1024.0 * 1024.0),
            "iops": d.get("iops", 0.0),
            "lat_mean_us": lat.get("mean", 0.0) / 1000.0,
            "lat_std_us": lat.get("stddev", 0.0) / 1000.0,
            "clat_p50_us": pct.get("50.000000", 0) / 1000.0,
            "clat_p95_us": pct.get("95.000000", 0) / 1000.0,
            "clat_p99_us": pct.get("99.000000", 0) / 1000.0,
        }
    if "device_stats" in job:
        out["device_stats"] = job["device_stats"]
    out["total_bw_mib_s"] = out["read"]["bw_mib_s"] + out["write"]["bw_mib_s"]
    out["total_iops"] = out["read"]["iops"] + out["write"]["iops"]
    return out


DISKSTATS_DEV = None


def read_diskstats(bname: str) -> dict:
    with open(f"/sys/block/{bname}/stat") as f:
        v = [int(x) for x in f.read().split()]
    return {"rd_ios": v[0], "rd_merges": v[1], "rd_sec": v[2], "wr_ios": v[4], "wr_merges": v[5], "wr_sec": v[6]}


LAT_LOG_DIR = None


def run_fio(args_list: list[str]) -> dict:
    cmd = ["fio", "--invalidate=0", "--output-format=json"] + args_list
    if LAT_LOG_DIR:
        name = next(a.split("=", 1)[1] for a in args_list if a.startswith("--name="))
        cmd += [f"--write_lat_log={LAT_LOG_DIR}/{name}", "--log_offset=1"]
    before = read_diskstats(DISKSTATS_DEV) if DISKSTATS_DEV else None
    proc = subprocess.run(cmd, capture_output=True, text=True)
    stdout = proc.stdout
    idx = stdout.find("{")
    if proc.returncode != 0 or idx < 0:
        raise RuntimeError(
            f"fio failed (rc={proc.returncode}): cmd={' '.join(cmd)}\n"
            f"stderr={proc.stderr}\nstdout={stdout[:500]}"
        )
    out = json.loads(stdout[idx:])
    if before:
        after = read_diskstats(DISKSTATS_DEV)
        out["jobs"][0]["device_stats"] = {k: after[k] - before[k] for k in after}
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dev", default="/dev/sdc")
    ap.add_argument("--output", default="/root/hc620_heavy_results.json")
    ap.add_argument("--allow-emulated", action="store_true")
    ap.add_argument("--ramp", type=float, default=1.5)
    ap.add_argument("--runtime", type=float, default=4.0)
    ap.add_argument("--mode", choices=["full", "validation"], default="full",
                    help="full=complete 298-run hardware study; validation=compact 85-run full-coverage suite")
    ap.add_argument("--any-hc620", action="store_true",
                    help="allow any unused 14 TB HC620, not only /dev/sdc")
    ap.add_argument("--matrix-only", action="store_true", help="run suites 1 and 2 only")
    ap.add_argument("--lat-log-dir", default=None, help="write per-IO latency logs here")
    args = ap.parse_args()

    info = check_device_safety(args.dev, args.allow_emulated, args.any_hc620)
    global DISKSTATS_DEV, LAT_LOG_DIR
    DISKSTATS_DEV = info["bname"]
    if args.lat_log_dir:
        os.makedirs(args.lat_log_dir, exist_ok=True)
        LAT_LOG_DIR = args.lat_log_dir
    pmr_total = detect_pmr_zones(args.dev)
    smr_start = pmr_total
    smr_total = info["nr_zones"] - pmr_total
    zone_bytes = info["zone_bytes"]
    chunk_sectors = info["chunk_sectors"]

    print(f"[GEOM] PMR zones: 0..{pmr_total-1} ({pmr_total}), SMR zones: {smr_start}..{info['nr_zones']-1} ({smr_total})", file=sys.stderr)

    # Determine working-set windows (matched physical bytes up to available scale)
    pmr_ws_zones = min(16, pmr_total)  # 4 GiB (or all PMR zones on smaller scale)
    smr_ws_zones = min(32, smr_total // 3)  # 8 GiB (32 zones, 4 GiB pre-written + 4 GiB free)
    smr_od_z = smr_start + min(76, max(0, smr_total // 20))
    smr_mid_z = smr_start + (smr_total // 2) - (smr_ws_zones // 2)
    smr_id_z = info["nr_zones"] - smr_ws_zones - 2
    smr_near_pmr_z = smr_start + int(0.74 * smr_total) - (smr_ws_zones // 2)

    results = {
        "device_info": {
            **info,
            "pmr_zones": pmr_total,
            "smr_zones": smr_total,
            "pmr_ws_zones": pmr_ws_zones,
            "smr_ws_zones": smr_ws_zones,
            "smr_od_z": smr_od_z,
            "smr_mid_z": smr_mid_z,
            "smr_id_z": smr_id_z,
            "smr_near_pmr_z": smr_near_pmr_z,
        },
        "pmr_matrix": [],
        "smr_zbd_matrix": [],
        "radial_heavy": [],
        "open_zone_heavy": [],
        "hybrid_pmr_smr_heavy": [],
    }

    def save_checkpoint():
        tmp = args.output + ".tmp"
        with open(tmp, "w") as f:
            json.dump(results, f, indent=2)
        os.replace(tmp, args.output)

    if args.mode == "full":
        ratios = [100, 70, 50, 30, 0]
        qds = [1, 4, 16, 32, 64]
        bss = ["4k", "16k", "64k", "256k", "1024k"]
    else:
        ratios = [100, 70, 50, 30, 0]
        qds = [1, 8, 32]
        bss = ["4k", "64k", "256k", "1024k"]

    # -------------------------------------------------------------------------
    # SUITE 1: PMR Heavy Random R/W Matrix (Ratio x QD x BS)
    # -------------------------------------------------------------------------
    prefill_pmr(args.dev, 0, pmr_ws_zones, zone_bytes)
    pmr_bytes = pmr_ws_zones * zone_bytes
    print(f"=== SUITE 1: PMR Heavy Matrix ({len(ratios)*len(qds)*len(bss)} runs) ===", file=sys.stderr)
    idx = 0
    for ratio in ratios:
        for bs in bss:
            for qd in qds:
                idx += 1
                if ratio == 100:
                    rw_args = ["--rw=randread"]
                elif ratio == 0:
                    rw_args = ["--rw=randwrite"]
                else:
                    rw_args = ["--rw=randrw", f"--rwmixread={ratio}"]

                data = run_fio([
                    f"--name=pmr_r{ratio}_{bs}_qd{qd}",
                    f"--filename={args.dev}",
                    "--direct=1", "--ioengine=libaio",
                    f"--iodepth={qd}", f"--bs={bs}",
                    f"--offset=0", f"--size={pmr_bytes}",
                    "--time_based=1", f"--ramp_time={args.ramp}", f"--runtime={args.runtime}",
                    "--norandommap=1", "--randrepeat=0",
                ] + rw_args)
                m = extract_fio_metrics(data["jobs"][0])
                rec = {"read_ratio": ratio, "bs": bs, "qd": qd, **m}
                results["pmr_matrix"].append(rec)
                print(
                    f"  [PMR {idx:3d}] R/W={ratio:3d}/{100-ratio:3d} BS={bs:5s} QD={qd:2d} -> "
                    f"BW={m['total_bw_mib_s']:6.2f} MiB/s (R={m['read']['bw_mib_s']:6.2f}, W={m['write']['bw_mib_s']:6.2f}), "
                    f"IOPS={m['total_iops']:7.1f}, R_p50={m['read']['clat_p50_us']/1000:5.2f}ms, W_p50={m['write']['clat_p50_us']/1000:5.2f}ms",
                    file=sys.stderr,
                )
        save_checkpoint()

    # -------------------------------------------------------------------------
    # SUITE 2: SMR Heavy ZBD Matrix (Ratio x QD x BS)
    # -------------------------------------------------------------------------
    precondition_smr_half_full(args.dev, smr_od_z, smr_ws_zones, chunk_sectors, zone_bytes)
    smr_off = smr_od_z * zone_bytes
    smr_sz = smr_ws_zones * zone_bytes
    max_free_budget = int(0.38 * smr_sz)  # Re-condition when ~75% of free half is written
    cum_written = 0
    max_open = min(8, smr_ws_zones // 2)

    print(f"=== SUITE 2: SMR ZBD Heavy Matrix ({len(ratios)*len(qds)*len(bss)} runs, max_open_zones={max_open}) ===", file=sys.stderr)
    idx = 0
    for ratio in ratios:
        for bs in bss:
            for qd in qds:
                idx += 1
                if cum_written > max_free_budget and ratio < 100:
                    precondition_smr_half_full(args.dev, smr_od_z, smr_ws_zones, chunk_sectors, zone_bytes)
                    cum_written = 0

                if ratio == 100:
                    rw_args = ["--rw=randread"]
                elif ratio == 0:
                    rw_args = ["--rw=randwrite"]
                else:
                    rw_args = ["--rw=randrw", f"--rwmixread={ratio}"]

                data = run_fio([
                    f"--name=smr_r{ratio}_{bs}_qd{qd}",
                    f"--filename={args.dev}",
                    "--zonemode=zbd", f"--max_open_zones={max_open}",
                    "--direct=1", "--ioengine=libaio",
                    f"--iodepth={qd}", f"--bs={bs}",
                    f"--offset={smr_off}", f"--size={smr_sz}",
                    "--time_based=1", f"--ramp_time={args.ramp}", f"--runtime={args.runtime}",
                    "--norandommap=1", "--randrepeat=0",
                ] + rw_args)
                m = extract_fio_metrics(data["jobs"][0])
                # Include ramp write estimate (~1.4x measured runtime writes)
                cum_written += int(m["write"]["io_bytes"] * (1.0 + args.ramp / max(args.runtime, 0.1)))
                rec = {"read_ratio": ratio, "bs": bs, "qd": qd, "max_open_zones": max_open, **m}
                results["smr_zbd_matrix"].append(rec)
                print(
                    f"  [SMR {idx:3d}] R/W={ratio:3d}/{100-ratio:3d} BS={bs:5s} QD={qd:2d} -> "
                    f"BW={m['total_bw_mib_s']:6.2f} MiB/s (R={m['read']['bw_mib_s']:6.2f}, W={m['write']['bw_mib_s']:6.2f}), "
                    f"IOPS={m['total_iops']:7.1f}, R_p50={m['read']['clat_p50_us']/1000:5.2f}ms, W_p50={m['write']['clat_p50_us']/1000:5.2f}ms",
                    file=sys.stderr,
                )
        save_checkpoint()

    if args.matrix_only:
        return

    # -------------------------------------------------------------------------
    # SUITE 3: Radial Heavy-Load Comparison (PMR vs SMR_OD vs SMR_Mid vs SMR_ID)
    # -------------------------------------------------------------------------
    print("=== SUITE 3: Radial Heavy-Load Comparison (PMR vs OD vs Mid vs ID) ===", file=sys.stderr)
    precondition_smr_half_full(args.dev, smr_od_z, smr_ws_zones, chunk_sectors, zone_bytes)
    precondition_smr_half_full(args.dev, smr_mid_z, smr_ws_zones, chunk_sectors, zone_bytes)
    precondition_smr_half_full(args.dev, smr_id_z, smr_ws_zones, chunk_sectors, zone_bytes)

    radial_regions = [
        ("PMR", 0, pmr_ws_zones, False),
        ("SMR_OD", smr_od_z, smr_ws_zones, True),
        ("SMR_MID", smr_mid_z, smr_ws_zones, True),
        ("SMR_ID", smr_id_z, smr_ws_zones, True),
    ]
    radial_workloads = [
        ("seqread_256k_qd32", ["--rw=read", "--bs=256k", "--iodepth=32"]),
        ("seqwrite_256k_qd32", ["--rw=write", "--bs=256k", "--iodepth=32"]),
        ("randread_4k_qd1", ["--rw=randread", "--bs=4k", "--iodepth=1"]),
        ("randread_4k_qd32", ["--rw=randread", "--bs=4k", "--iodepth=32"]),
        ("mixed50_16k_qd32", ["--rw=randrw", "--rwmixread=50", "--bs=16k", "--iodepth=32"]),
        ("mixed50_256k_qd32", ["--rw=randrw", "--rwmixread=50", "--bs=256k", "--iodepth=32"]),
    ]
    for rname, zstart, zcnt, is_zbd in radial_regions:
        for wname, wflags in radial_workloads:
            if is_zbd and "seqwrite" in wname:
                reset_zones(args.dev, zstart, zcnt, chunk_sectors)
            elif is_zbd and "seqwrite" not in wname and "mixed" in wname:
                precondition_smr_half_full(args.dev, zstart, min(zcnt, 16), chunk_sectors, zone_bytes)
                zcnt_use = min(zcnt, 16)
            else:
                zcnt_use = zcnt
            if not (is_zbd and "seqwrite" not in wname and "mixed" in wname):
                zcnt_use = zcnt

            zflags = ["--zonemode=zbd", f"--max_open_zones={min(8, zcnt_use)}"] if is_zbd else []
            data = run_fio([
                f"--name={rname}_{wname}", f"--filename={args.dev}",
                "--direct=1", "--ioengine=libaio",
                f"--offset={zstart * zone_bytes}", f"--size={zcnt_use * zone_bytes}",
                "--time_based=1", f"--ramp_time={args.ramp}", f"--runtime={args.runtime}",
                "--norandommap=1", "--randrepeat=0",
            ] + zflags + wflags)
            m = extract_fio_metrics(data["jobs"][0])
            results["radial_heavy"].append({"region": rname, "workload": wname, "start_zone": zstart, **m})
            print(f"  [RADIAL] {rname:8s} {wname:20s} -> BW={m['total_bw_mib_s']:6.2f} MiB/s, IOPS={m['total_iops']:7.1f}", file=sys.stderr)
    save_checkpoint()

    # -------------------------------------------------------------------------
    # SUITE 4: Open-Zone Scaling under Heavy ZBD Load (QD=32, BS=64k)
    # -------------------------------------------------------------------------
    print("=== SUITE 4: Multi-Open-Zone ZBD Scaling under Heavy Load ===", file=sys.stderr)
    open_list = [k for k in [1, 2, 4, 8, 16, 32, 64, 128] if k <= min(128, smr_total - 10)]
    for k_open in open_list:
        win = min(max(k_open + 4, 32), smr_total - (smr_od_z - smr_start))
        reset_zones(args.dev, smr_od_z, win, chunk_sectors)
        # Pure ZBD random-zone sequential write across k_open zones
        d_w = run_fio([
            f"--name=oz_write_{k_open}", f"--filename={args.dev}",
            "--zonemode=zbd", f"--max_open_zones={k_open}",
            "--direct=1", "--ioengine=libaio",
            "--rw=randwrite", "--bs=64k", "--iodepth=32",
            f"--offset={smr_od_z * zone_bytes}", f"--size={win * zone_bytes}",
            "--time_based=1", f"--ramp_time={args.ramp}", f"--runtime={args.runtime}",
            "--norandommap=1", "--randrepeat=0",
        ])
        mw = extract_fio_metrics(d_w["jobs"][0])
        results["open_zone_heavy"].append({"mode": "zbd_randwrite_64k_qd32", "max_open_zones": k_open, **mw})
        print(f"  [OPEN_ZONES] K={k_open:3d} randwrite 64k QD=32 -> BW={mw['total_bw_mib_s']:6.2f} MiB/s", file=sys.stderr)
    save_checkpoint()

    # -------------------------------------------------------------------------
    # SUITE 5: Hybrid PMR Metadata + SMR Data Concurrent Contention
    # Compare SMR at OD (LBA-near PMR, physically far!) vs SMR at 74% stroke (physically near PMR!)
    # -------------------------------------------------------------------------
    print("=== SUITE 5: Hybrid Concurrent PMR Metadata + SMR Data Contention ===", file=sys.stderr)
    for label, smr_target_z in [("SMR_OD_LBA_Adjacent", smr_od_z), ("SMR_74pct_Physically_CoLocated", smr_near_pmr_z)]:
        reset_zones(args.dev, smr_target_z, smr_ws_zones, chunk_sectors)
        for meta_qd in [1, 8, 16]:
            data = run_fio([
                "--name=global",
                "--direct=1", "--ioengine=libaio",
                "--time_based=1", f"--ramp_time={args.ramp}", f"--runtime={args.runtime}",
                "--norandommap=1", "--randrepeat=0",
                # Job 1: PMR metadata random 4k 50/50 R/W
                "--name=pmr_meta", f"--filename={args.dev}", "--zonemode=none",
                f"--offset=0", f"--size={pmr_ws_zones * zone_bytes}",
                "--rw=randrw", "--rwmixread=50", "--bs=4k", f"--iodepth={meta_qd}",
                # Job 2: SMR sequential 256k data append stream
                "--name=smr_data", f"--filename={args.dev}", "--zonemode=zbd", "--max_open_zones=2",
                f"--offset={smr_target_z * zone_bytes}", f"--size={smr_ws_zones * zone_bytes}",
                "--rw=write", "--bs=256k", "--iodepth=16",
            ])
            m_meta = extract_fio_metrics(data["jobs"][0])
            m_data = extract_fio_metrics(data["jobs"][1])
            rec = {
                "placement": label,
                "smr_start_zone": smr_target_z,
                "meta_qd": meta_qd,
                "pmr_meta": m_meta,
                "smr_data": m_data,
            }
            results["hybrid_pmr_smr_heavy"].append(rec)
            print(
                f"  [HYBRID {label:30s} meta_qd={meta_qd:2d}] "
                f"Meta IOPS={m_meta['total_iops']:6.1f} (R_p50={m_meta['read']['clat_p50_us']/1000:5.2f}ms) | "
                f"SMR Data BW={m_data['total_bw_mib_s']:6.2f} MiB/s",
                file=sys.stderr,
            )
    save_checkpoint()
    print(f"=== ALL HEAVY BENCHMARKS COMPLETE -> {args.output} ===", file=sys.stderr)


if __name__ == "__main__":
    main()

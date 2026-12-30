#!/usr/bin/env python3
"""
experiments/zfs/run_zfs_cmr_eval.py

Live KVM benchmark comparing ZFS + dm-zoned CMR/special-vdev architectures
(Arm A, Arm C0, Arm C32 from hc620_zfs_benchmark_plan.md) and Btrfs
(Btrfs-DMZ RAID5/RAID1 over dm-zoned, and native Btrfs-Zoned) on 3x
physics-calibrated real-time HC620 ZBC SMR HDDs (scsi-hddsim, ram=on)
running mainline Linux 7.2.11 + OpenZFS 2.4.5.

Usage:
  python3 experiments/zfs/run_zfs_cmr_eval.py --scale tiny --trials A1,C0-1,C32-1,BTRFS_DMZ-1,BTRFS_ZONED-1
  python3 experiments/zfs/run_zfs_cmr_eval.py --scale full --trials A1,C0-1,C32-1,C32-2,C0-2,A2,BTRFS_DMZ-1,BTRFS_ZONED-1
"""
import argparse
import concurrent.futures
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
QEMU = str(ROOT / "build/qemu/qemu-system-x86_64")
KERNEL = "/boot/vmlinuz-7.2.11+deb13-amd64"
INITRD = str(ROOT / "build/vm/initramfs.cpio.gz")
RESULTS_DIR = ROOT / "results/zfs"

# Scale presets:
#   "full" = exact 1/16x geometry & workload of hc620_zfs_benchmark_plan.md:
#            nr_zones=512 (128 GiB/disk), pmr_zones=34 (full PMR band u=0.656..0.684),
#            Arm A: 32 usable dm-zoned random zones (8.0 GiB/disk)
#            Arm C: 16 CMR prefix zones (4.0 GiB/disk) + 16 usable dm-zoned random zones (4.0 GiB/disk)
#            Bulk: 64 x 1 GiB = 64 GiB (~32 GiB/disk raw = 4.0x A buf, 8.0x C buf!)
#            Tree: 64 dirs x 256 files = 16,384 files (720 MiB; 208 MiB <=32K)
#            Churn: 16 rounds x (1 GiB bulk + 1,024 small replacements; 512 timed fsync commits)
#   "tiny" = ~30s end-to-end validation of every phase, collector, and reassembly path
SCALES = {
    "tiny": {
        "nr_zones": 128,
        "pmr_zones": 20,
        "prefix_zones": 8,
        "nr_reserved_seq": 8,
        "smoke_bulk_mib": 32,
        "smoke_small_n": 16,
        "bulk_files": 8,
        "bulk_mib": 64,       # 512 MiB total
        "tree_dirs": 8,
        "tree_per_dir": 64,   # 512 files
        "churn_rounds": 4,
        "churn_stride": 2,
        "sync_mod": 16,       # 32 timed commits
        "smoke_idle_s": 5,
        "phase_idle_s": 10,
    },
    "full": {
        "nr_zones": 512,
        "pmr_zones": 34,
        "prefix_zones": 16,
        "nr_reserved_seq": 8,
        "smoke_bulk_mib": 256,
        "smoke_small_n": 64,
        "bulk_files": 64,
        "bulk_mib": 1024,     # 64 GiB total
        "tree_dirs": 64,
        "tree_per_dir": 256,  # 16,384 files (720 MiB)
        "churn_rounds": 16,
        "churn_stride": 4,
        "sync_mod": 32,       # 512 timed fsync commits
        "smoke_idle_s": 20,
        "phase_idle_s": 60,
    },
}

ARM_DEFS = {
    "A": {
        "fs": "zfs",
        "split": False,
        "special_small_blocks": "0",
        "desc": "ZFS RAIDZ1 over whole-disk dm-zoned (no special vdev)",
    },
    "C0": {
        "fs": "zfs",
        "split": True,
        "special_small_blocks": "0",
        "desc": "ZFS RAIDZ1 over dm-zoned tail + CMR special RAIDZ1 (metadata only, special_small_blocks=0)",
    },
    "C32": {
        "fs": "zfs",
        "split": True,
        "special_small_blocks": "32K",
        "desc": "ZFS RAIDZ1 over dm-zoned tail + CMR special RAIDZ1 (metadata + <=32K small blocks)",
    },
    "BTRFS_DMZ": {
        "fs": "btrfs_dmz",
        "split": False,
        "special_small_blocks": "n/a",
        "btrfs_data_profile": "raid5",
        "desc": "Btrfs (RAID5 data / RAID1 metadata) over whole-disk dm-zoned",
    },
    "BTRFS_DMZ_R1": {
        "fs": "btrfs_dmz",
        "split": False,
        "special_small_blocks": "n/a",
        "btrfs_data_profile": "raid1",
        "desc": "Btrfs (RAID1 data / RAID1 metadata) over whole-disk dm-zoned",
    },
    "BTRFS_ZONED": {
        "fs": "btrfs_zoned",
        "split": False,
        "special_small_blocks": "n/a",
        "desc": "Btrfs native ZBC zoned (-O zoned -m raid1 -d single) directly on HC620s (no dm-zoned)",
    },
}

GUEST_RUNNER_PY = r'''#!/usr/bin/env python3
import json
import os
import pathlib
import re
import subprocess
import sys
import threading
import time

CFG = json.loads(pathlib.Path("/mnt/vmshare/trial_cfg.json").read_text())
OUT_JSON = pathlib.Path("/mnt/vmshare/trial_result.json")
WORK_ROOT = "/mnt/alt/work"
MANIFEST_DIR = pathlib.Path("/tmp/hcbench_meta")
MANIFEST_DIR.mkdir(parents=True, exist_ok=True)

DEVS = ["/dev/sda", "/dev/sdb", "/dev/sdc"]
DEV_NAMES = ["sda", "sdb", "sdc"]
ZONE_SEC = 524288
WORKER = "/mnt/workspace/build/bin/zfs_bench_worker"

def sh(cmd, check=True):
    p = subprocess.run(cmd, shell=True, text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if check and p.returncode != 0:
        raise RuntimeError(f"Command failed ({p.returncode}): {cmd}\n{p.stdout}")
    return p.stdout

def sh_json(cmd):
    out = sh(cmd).strip()
    # Last non-empty line is JSON
    for ln in reversed(out.splitlines()):
        ln = ln.strip()
        if ln.startswith("{") and ln.endswith("}"):
            return json.loads(ln)
    raise RuntimeError(f"No JSON found in output of {cmd}:\n{out}")

def read_disk_stats():
    res = {}
    for name in DEV_NAMES:
        parts = pathlib.Path(f"/sys/block/{name}/stat").read_text().split()
        res[name] = {
            "rd_ios": int(parts[0]),
            "rd_sec": int(parts[2]),
            "wr_ios": int(parts[4]),
            "wr_sec": int(parts[6]),
            "io_ticks_ms": int(parts[9]),
        }
    return res

def delta_wr_bytes(st0, st1):
    tot_sec = 0
    for name in DEV_NAMES:
        d = st1[name]["wr_sec"] - st0[name]["wr_sec"]
        if d < 0:
            raise RuntimeError(f"Counter reset on {name} wr_sec")
        tot_sec += d
    return tot_sec * 512

def delta_rd_bytes(st0, st1):
    tot_sec = 0
    for name in DEV_NAMES:
        d = st1[name]["rd_sec"] - st0[name]["rd_sec"]
        if d < 0:
            raise RuntimeError(f"Counter reset on {name} rd_sec")
        tot_sec += d
    return tot_sec * 512

def hddsim_reset_all():
    for d in DEVS:
        sh(f"hddsim_ctl reset {d}")

def hddsim_stats_all(settle=True):
    out = {}
    flag = "--settle" if settle else ""
    for name, d in zip(DEV_NAMES, DEVS):
        out[name] = json.loads(sh(f"hddsim_ctl stats {d} {flag} --json"))
    return out

def parse_dmz_status(line):
    # Example: 0 254803968 zoned 496 zones 0/0 cache 16/16 random 470/470 sequential
    m = re.search(r"(\d+)/(\d+)\s+cache\s+(\d+)/(\d+)\s+random\s+(\d+)/(\d+)\s+sequential", line)
    if not m:
        return {"raw": line.strip()}
    return {
        "raw": line.strip(),
        "cache_free": int(m.group(1)), "cache_tot": int(m.group(2)),
        "rand_free": int(m.group(3)),  "rand_tot": int(m.group(4)),
        "seq_free": int(m.group(5)),   "seq_tot": int(m.group(6)),
    }

def read_zpool_alloc(pool):
    out = sh(f"zpool list -Hp -v {pool}")
    info = {"pool": {}, "normal": {}, "special": None}
    in_special = False
    for ln in out.splitlines():
        cols = ln.strip().split()
        if not cols:
            continue
        name = cols[0].strip()
        if name == "special":
            in_special = True
            continue
        if name == pool and len(cols) >= 4:
            info["pool"] = {"size": int(cols[1]), "alloc": int(cols[2]), "free": int(cols[3])}
        elif name.startswith("raidz1-") and len(cols) >= 4:
            rec = {"name": name, "size": int(cols[1]), "alloc": int(cols[2]), "free": int(cols[3])}
            if in_special:
                info["special"] = rec
            else:
                info["normal"] = rec
    return info

class Collector:
    def __init__(self, has_dmz, dmz_names):
        self.has_dmz = has_dmz
        self.dmz_names = dmz_names
        self.stop_ev = threading.Event()
        self.paused = threading.Event()
        self.phase = "init"
        self.t0 = time.monotonic()
        self.disk_ts = []
        self.dmz_ts = []
        self.th = None

    def start(self):
        self.t0 = time.monotonic()
        self.stop_ev.clear()
        self.paused.clear()
        self.th = threading.Thread(target=self._run, daemon=True)
        self.th.start()

    def set_phase(self, p):
        self.phase = p

    def pause(self):
        self.paused.set()
        time.sleep(0.2)

    def resume(self):
        self.paused.clear()

    def stop(self):
        self.stop_ev.set()
        if self.th:
            self.th.join(timeout=5)

    def _run(self):
        tick = 0
        while not self.stop_ev.is_set():
            t_rel = round(time.monotonic() - self.t0, 2)
            if not self.paused.is_set():
                try:
                    ds = read_disk_stats()
                    self.disk_ts.append({"t": t_rel, "phase": self.phase, "disks": ds})
                except Exception:
                    pass
                if self.has_dmz and (tick % 5 == 0):
                    dmz_snap = {}
                    for nm in self.dmz_names:
                        try:
                            st = sh(f"dmsetup status {nm}", check=False).strip()
                            dmz_snap[nm] = parse_dmz_status(st)
                        except Exception:
                            pass
                    if dmz_snap:
                        self.dmz_ts.append({"t": t_rel, "phase": self.phase, "dmz": dmz_snap})
            tick += 1
            self.stop_ev.wait(1.0)

def analyze_progress(prog_path, total_bytes, sync_end_s):
    pts = []
    for ln in pathlib.Path(prog_path).read_text().splitlines():
        ln = ln.strip()
        if not ln or ln.startswith("#"):
            continue
        p = ln.split()
        pts.append((float(p[0]), int(p[1])))
    if not pts:
        return {"stalls_10s": 0, "longest_stall_s": 0.0, "slowest_60s_mib_s": 0.0, "samples": []}

    # Stall windows: consecutive 1s samples with zero byte delta
    longest_stall = 0.0
    stalls_10s = 0
    cur_stall_start = None
    prev_t, prev_b = 0.0, 0
    for t, b in pts:
        if b == prev_b and b < total_bytes:
            if cur_stall_start is None:
                cur_stall_start = prev_t
        else:
            if cur_stall_start is not None:
                dur = prev_t - cur_stall_start
                if dur > longest_stall:
                    longest_stall = dur
                if dur >= 10.0:
                    stalls_10s += 1
                cur_stall_start = None
        prev_t, prev_b = t, b
    if cur_stall_start is not None:
        dur = prev_t - cur_stall_start
        if dur > longest_stall:
            longest_stall = dur
        if dur >= 10.0:
            stalls_10s += 1

    # Also check sync duration itself as a potential app-level stall if >= 10s
    last_app_t = pts[-1][0]
    sync_dur = max(0.0, sync_end_s - last_app_t)
    if sync_dur > longest_stall:
        longest_stall = sync_dur
    if sync_dur >= 10.0:
        stalls_10s += 1

    # Slowest rolling 60s window during app write
    slowest_60 = None
    if len(pts) >= 61:
        for i in range(60, len(pts)):
            dt = pts[i][0] - pts[i - 60][0]
            db = pts[i][1] - pts[i - 60][1]
            if dt > 0:
                rate = db / (1048576.0 * dt)
                if slowest_60 is None or rate < slowest_60:
                    slowest_60 = rate
    return {
        "stalls_10s": stalls_10s,
        "longest_stall_s": round(longest_stall, 2),
        "slowest_60s_mib_s": round(slowest_60, 2) if slowest_60 is not None else None,
        "samples": [[round(t, 2), b] for t, b in pts],
    }

def sync_fs(fs_type, pool_name):
    t0 = time.monotonic()
    if fs_type == "zfs":
        sh(f"zpool sync {pool_name}")
    else:
        sh(f"btrfs filesystem sync {WORK_ROOT}")
    return time.monotonic() - t0

def main():
    trial_id = CFG["trial_id"]
    arm = CFG["arm"]
    arm_def = CFG["arm_def"]
    sc = CFG["scale_cfg"]
    fs_type = arm_def["fs"]
    split = arm_def["split"]
    pool_name = f"hcbench_{trial_id.lower().replace('-', '_')}"
    has_dmz = fs_type in ("zfs", "btrfs_dmz")
    dmz_names = [f"dmz_{trial_id}_{i}" for i in range(3)]
    pref_names = [f"pref_{trial_id}_{i}" for i in range(3)]
    tail_names = [f"tail_{trial_id}_{i}" for i in range(3)]

    print(f"=== STARTING TRIAL {trial_id} (arm={arm}, fs={fs_type}, split={split}) ===", flush=True)

    # Load kernel modules
    sh("modprobe dm-mod; modprobe dm-zoned; modprobe btrfs; modprobe zlib_deflate 2>/dev/null || true")
    if fs_type == "zfs":
        sh("insmod /mnt/workspace/build/zfs-src/zfs-2.4.5/module/spl.ko")
        sh("insmod /mnt/workspace/build/zfs-src/zfs-2.4.5/module/zfs.ko")
        time.sleep(0.5)
        zfs_ver = sh("zfs version").strip()
    else:
        zfs_ver = "n/a"

    # Set mq-deadline scheduler on all 3 HC620 disks
    for name in DEV_NAMES:
        pathlib.Path(f"/sys/block/{name}/queue/scheduler").write_text("mq-deadline\n")

    # Verify disk geometry
    geom = {}
    for name, d in zip(DEV_NAMES, DEVS):
        nz = int(pathlib.Path(f"/sys/block/{name}/queue/nr_zones").read_text().strip())
        rep = sh(f"blkzone report {d}")
        n_conv = sum(1 for ln in rep.splitlines() if ("CONVENTIONAL" in ln or "type:nw" in ln))
        n_swr  = sum(1 for ln in rep.splitlines() if ("SEQWRITE_REQ" in ln or "type:swr" in ln))
        assert nz == sc["nr_zones"], f"{name} nr_zones {nz} != {sc['nr_zones']}"
        assert n_conv == sc["pmr_zones"], f"{name} conv {n_conv} != {sc['pmr_zones']}"
        geom[name] = {"nr_zones": nz, "conv": n_conv, "swr": n_swr}
    print(f"Verified 3x HC620 geometry: {geom['sda']}", flush=True)

    # Preflight generator speed
    preflight = sh_json(f"{WORKER} preflight 256")
    print(f"Generator preflight: {preflight['mib_s']} MiB/s", flush=True)

    # Build device-mapper graph
    pref_sec = sc["prefix_zones"] * ZONE_SEC
    tail_sec = (sc["nr_zones"] - sc["prefix_zones"]) * ZONE_SEC
    dmz_tables = []

    if has_dmz:
        for i, d in enumerate(DEVS):
            if split:
                sh(f'dmsetup create {pref_names[i]} --table "0 {pref_sec} linear {d} 0"')
                sh(f'dmsetup create {tail_names[i]} --table "0 {tail_sec} linear {d} {pref_sec}"')
                sh("dmsetup mknodes")
                backend = f"/dev/mapper/{tail_names[i]}"
            else:
                backend = d
            tbl = sh(f"mini_dmzadm {backend} {sc['nr_reserved_seq']}").strip()
            dmz_tables.append(tbl)
            sh(f'dmsetup create {dmz_names[i]} --table "{tbl}"')
        sh("dmsetup mknodes")

    dmz_init_status = {}
    if has_dmz:
        for nm in dmz_names:
            dmz_init_status[nm] = parse_dmz_status(sh(f"dmsetup status {nm}"))
        print(f"dm-zoned init: {dmz_init_status[dmz_names[0]]['raw']}", flush=True)

    # Create filesystem / pool
    os.makedirs("/mnt/alt", exist_ok=True)
    pool_guid = None
    btrfs_uuid = None
    if fs_type == "zfs":
        dmz_paths = " ".join(f"/dev/mapper/{nm}" for nm in dmz_names)
        extra = ""
        if split:
            pref_paths = " ".join(f"/dev/mapper/{nm}" for nm in pref_names)
            extra = f" special raidz1 {pref_paths}"
        create_cmd = (
            f"zpool create -R /mnt/alt -m none -o cachefile=none -o ashift=12 -o autotrim=off "
            f"{pool_name} raidz1 {dmz_paths}{extra}"
        )
        sh(create_cmd.replace("zpool create ", "zpool create -n ", 1))
        sh(create_cmd)
        ssb = arm_def["special_small_blocks"]
        sh(
            f"zfs create -o mountpoint=/work -o recordsize=1M -o compression=lz4 "
            f"-o atime=off -o xattr=sa -o dedup=off -o sync=standard "
            f"-o special_small_blocks={ssb} {pool_name}/work"
        )
        pool_guid = sh(f"zpool get -Hp -o value guid {pool_name}").strip()
        # Verify mount
        mnt_src = sh(f"findmnt -n -o SOURCE -M {WORK_ROOT}").strip()
        assert mnt_src == f"{pool_name}/work", f"Unexpected mount source: {mnt_src}"
    elif fs_type == "btrfs_dmz":
        os.makedirs(WORK_ROOT, exist_ok=True)
        dmz_paths = " ".join(f"/dev/mapper/{nm}" for nm in dmz_names)
        dprof = arm_def.get("btrfs_data_profile", "raid5")
        sh(f"mkfs.btrfs -f -m raid1 -d {dprof} {dmz_paths}")
        sh(f"/bin/busybox mount -t btrfs -o noatime /dev/mapper/{dmz_names[0]} {WORK_ROOT}")
        btrfs_uuid = sh(f"btrfs filesystem show /dev/mapper/{dmz_names[0]}").splitlines()[0]
    elif fs_type == "btrfs_zoned":
        os.makedirs(WORK_ROOT, exist_ok=True)
        sh(f"mkfs.btrfs -f -O zoned -m raid1 -d single {' '.join(DEVS)}")
        sh(f"/bin/busybox mount -t btrfs -o noatime {DEVS[0]} {WORK_ROOT}")
        btrfs_uuid = sh(f"btrfs filesystem show {DEVS[0]}").splitlines()[0]

    result = {
        "trial_id": trial_id,
        "arm": arm,
        "arm_def": arm_def,
        "scale": CFG["scale_name"],
        "scale_cfg": sc,
        "kernel": sh("uname -r").strip(),
        "zfs_version": zfs_ver,
        "pool_name": pool_name,
        "pool_guid": pool_guid,
        "btrfs_info": btrfs_uuid,
        "geom": geom,
        "preflight": preflight,
        "dmz_tables": dmz_tables,
        "dmz_init_status": dmz_init_status,
        "phases": {},
        "pass": False,
    }

    collector = Collector(has_dmz, dmz_names)
    collector.start()

    try:
        # ================= PHASE 0: SMOKE =================
        collector.set_phase("phase0_smoke")
        print("--- Phase 0: Smoke ---", flush=True)
        hddsim_reset_all()
        smoke_dir = f"{WORK_ROOT}/smoke"
        os.makedirs(smoke_dir, exist_ok=True)
        sh_json(f"{WORKER} bulk {smoke_dir} 1 {sc['smoke_bulk_mib']} {MANIFEST_DIR}/smoke_b.txt {MANIFEST_DIR}/smoke_bp.txt")
        sh_json(f"{WORKER} tree {smoke_dir} 1 {sc['smoke_small_n']} {MANIFEST_DIR}/smoke_s.txt {MANIFEST_DIR}/smoke_sp.txt")
        sync_s = sync_fs(fs_type, pool_name)
        sh(f"cat {MANIFEST_DIR}/smoke_b.txt {MANIFEST_DIR}/smoke_s.txt > {MANIFEST_DIR}/smoke_all.txt")
        v0 = sh_json(f"{WORKER} verify {smoke_dir} 1 {sc['smoke_small_n']} {MANIFEST_DIR}/smoke_all.txt 1")
        assert v0["ok"], "Phase 0 verify failed"
        sh(f"rm -rf {smoke_dir}")
        sync_fs(fs_type, pool_name)
        collector.set_phase("phase0_idle")
        time.sleep(sc["smoke_idle_s"])
        result["phases"]["phase0_smoke"] = {
            "ok": True, "sync_s": round(sync_s, 3), "verify": v0,
            "hdd": hddsim_stats_all(settle=True),
        }

        # ================= PHASE 1: BULK INGEST =================
        collector.set_phase("phase1_bulk")
        print(f"--- Phase 1: Bulk ingest ({sc['bulk_files']} x {sc['bulk_mib']} MiB) ---", flush=True)
        hddsim_reset_all()
        ds_p1_0 = read_disk_stats()
        t_p1_0 = time.monotonic()
        b_res = sh_json(
            f"{WORKER} bulk {WORK_ROOT} {sc['bulk_files']} {sc['bulk_mib']} "
            f"{MANIFEST_DIR}/bulk_g0.txt {MANIFEST_DIR}/p1_prog.txt"
        )
        p1_sync_s = sync_fs(fs_type, pool_name)
        p1_total_s = time.monotonic() - t_p1_0
        ds_p1_sync = read_disk_stats()
        hdd_p1_sync = hddsim_stats_all(settle=False)
        alloc_p1 = read_zpool_alloc(pool_name) if fs_type == "zfs" else None
        comp_ratio = sh(f"zfs get -Hp -o value compressratio {pool_name}/work").strip() if fs_type == "zfs" else "n/a"

        collector.set_phase("phase1_idle")
        time.sleep(sc["phase_idle_s"])
        ds_p1_idle = read_disk_stats()
        hdd_p1_idle = hddsim_stats_all(settle=True)

        p1_bytes = b_res["total_bytes"]
        p1_mib = p1_bytes / 1048576.0
        p1_prog = analyze_progress(f"{MANIFEST_DIR}/p1_prog.txt", p1_bytes, p1_total_s)
        first_mib = b_res["first_anchor_files"] * sc["bulk_mib"]
        last_half_mib = (sc["bulk_files"] - b_res["half_files"]) * sc["bulk_mib"]
        last_half_s = p1_total_s - b_res["half_s"]

        p1_wr_sync = delta_wr_bytes(ds_p1_0, ds_p1_sync)
        p1_wr_idle = delta_wr_bytes(ds_p1_0, ds_p1_idle)

        result["phases"]["phase1_bulk"] = {
            **b_res,
            "sync_s": round(p1_sync_s, 3),
            "total_to_sync_s": round(p1_total_s, 3),
            "end_to_sync_mib_s": round(p1_mib / p1_total_s, 2),
            "first_anchor_mib_s": round(first_mib / b_res["first_anchor_s"], 2) if b_res["first_anchor_s"] > 0 else 0,
            "last_half_mib_s": round(last_half_mib / last_half_s, 2) if last_half_s > 0 else 0,
            "compressratio": comp_ratio,
            "write_ratio_to_sync": round(p1_wr_sync / p1_bytes, 4),
            "write_ratio_incl_idle": round(p1_wr_idle / p1_bytes, 4),
            "disk_wr_bytes_to_sync": p1_wr_sync,
            "disk_wr_bytes_incl_idle": p1_wr_idle,
            "stalls_10s": p1_prog["stalls_10s"],
            "longest_stall_s": p1_prog["longest_stall_s"],
            "slowest_60s_mib_s": p1_prog["slowest_60s_mib_s"],
            "progress_1s": p1_prog["samples"],
            "zpool_alloc": alloc_p1,
            "hdd_to_sync": hdd_p1_sync,
            "hdd_incl_idle": hdd_p1_idle,
        }
        print(
            f"  Phase 1 done: {result['phases']['phase1_bulk']['end_to_sync_mib_s']} MiB/s "
            f"(first={result['phases']['phase1_bulk']['first_anchor_mib_s']}, "
            f"last_half={result['phases']['phase1_bulk']['last_half_mib_s']}, "
            f"sync={p1_sync_s:.1f}s, wr_ratio_idle={result['phases']['phase1_bulk']['write_ratio_incl_idle']}x)",
            flush=True,
        )

        # ================= PHASE 2: FILE TREE =================
        collector.set_phase("phase2_tree")
        print(f"--- Phase 2: File tree ({sc['tree_dirs']}x{sc['tree_per_dir']} files) ---", flush=True)
        hddsim_reset_all()
        alloc_p2_pre = read_zpool_alloc(pool_name) if fs_type == "zfs" else None
        ds_p2_0 = read_disk_stats()
        t_p2_0 = time.monotonic()
        t_res = sh_json(
            f"{WORKER} tree {WORK_ROOT} {sc['tree_dirs']} {sc['tree_per_dir']} "
            f"{MANIFEST_DIR}/small_g0.txt {MANIFEST_DIR}/p2_prog.txt"
        )
        p2_sync_s = sync_fs(fs_type, pool_name)
        p2_total_s = time.monotonic() - t_p2_0
        ds_p2_sync = read_disk_stats()
        alloc_p2_post = read_zpool_alloc(pool_name) if fs_type == "zfs" else None

        collector.set_phase("phase2_idle")
        time.sleep(sc["phase_idle_s"])
        ds_p2_idle = read_disk_stats()
        hdd_p2_idle = hddsim_stats_all(settle=True)

        p2_bytes = t_res["total_bytes"]
        p2_prog = analyze_progress(f"{MANIFEST_DIR}/p2_prog.txt", p2_bytes, p2_total_s)
        p2_wr_sync = delta_wr_bytes(ds_p2_0, ds_p2_sync)
        p2_wr_idle = delta_wr_bytes(ds_p2_0, ds_p2_idle)
        spec_delta = None
        if alloc_p2_pre and alloc_p2_post and alloc_p2_post["special"]:
            spec_delta = alloc_p2_post["special"]["alloc"] - alloc_p2_pre["special"]["alloc"]

        result["phases"]["phase2_tree"] = {
            **t_res,
            "sync_s": round(p2_sync_s, 3),
            "total_to_sync_s": round(p2_total_s, 3),
            "files_per_s_to_sync": round(t_res["total_files"] / p2_total_s, 2),
            "write_ratio_to_sync": round(p2_wr_sync / p2_bytes, 4),
            "write_ratio_incl_idle": round(p2_wr_idle / p2_bytes, 4),
            "disk_wr_bytes_to_sync": p2_wr_sync,
            "disk_wr_bytes_incl_idle": p2_wr_idle,
            "special_alloc_delta_bytes": spec_delta,
            "zpool_alloc_post": alloc_p2_post,
            "stalls_10s": p2_prog["stalls_10s"],
            "longest_stall_s": p2_prog["longest_stall_s"],
            "hdd_incl_idle": hdd_p2_idle,
        }
        print(
            f"  Phase 2 done: {result['phases']['phase2_tree']['files_per_s_to_sync']} files/s "
            f"(sync={p2_sync_s:.1f}s, p99={t_res['lat_p99_ms']:.2f}ms, special_delta={spec_delta})",
            flush=True,
        )

        # ================= PHASE 2a: PRE-CHURN CHECK =================
        collector.set_phase("phase2a_prechurn_verify")
        print("--- Phase 2a: Pre-churn verify ---", flush=True)
        # Build pre-churn manifest: all small files + bulk IDs 0, stride, 2*stride, ...
        churn_bids = set(sc["churn_stride"] * r for r in range(sc["churn_rounds"]))
        pre_lines = []
        for ln in (MANIFEST_DIR / "bulk_g0.txt").read_text().splitlines():
            p = ln.split()
            if p and int(p[1]) in churn_bids:
                pre_lines.append(ln)
        pre_lines.extend((MANIFEST_DIR / "small_g0.txt").read_text().splitlines())
        (MANIFEST_DIR / "prechurn.txt").write_text("\n".join(pre_lines) + "\n")
        hddsim_reset_all()
        v2a = sh_json(
            f"{WORKER} verify {WORK_ROOT} {sc['tree_dirs']} {sc['tree_per_dir']} "
            f"{MANIFEST_DIR}/prechurn.txt 0"
        )
        assert v2a["ok"], "Phase 2a pre-churn verify failed"
        result["phases"]["phase2a_prechurn_verify"] = {
            **v2a,
            "hdd": hddsim_stats_all(settle=True),
        }
        print(f"  Phase 2a done: {v2a['elapsed_s']:.1f}s ({v2a['read_mib_s']} MiB/s)", flush=True)

        # ================= PHASE 3: MIXED CHURN =================
        collector.set_phase("phase3_churn")
        print(f"--- Phase 3: Mixed churn ({sc['churn_rounds']} rounds) ---", flush=True)
        hddsim_reset_all()
        ds_p3_0 = read_disk_stats()
        t_p3_0 = time.monotonic()
        c_res = sh_json(
            f"{WORKER} mixed_churn {WORK_ROOT} {sc['churn_rounds']} {sc['churn_stride']} "
            f"{sc['bulk_mib']} {sc['tree_dirs']} {sc['tree_per_dir']} {sc['sync_mod']} "
            f"{MANIFEST_DIR}/churn_updates.txt {MANIFEST_DIR}/churn_commits.txt {MANIFEST_DIR}/p3_prog.txt"
        )
        p3_sync_s = sync_fs(fs_type, pool_name)
        p3_total_s = time.monotonic() - t_p3_0
        ds_p3_sync = read_disk_stats()
        hdd_p3_sync = hddsim_stats_all(settle=False)
        alloc_p3 = read_zpool_alloc(pool_name) if fs_type == "zfs" else None

        collector.set_phase("phase3_idle")
        time.sleep(sc["phase_idle_s"])
        ds_p3_idle = read_disk_stats()
        hdd_p3_idle = hddsim_stats_all(settle=True)

        p3_bytes = c_res["total_bytes"]
        p3_prog = analyze_progress(f"{MANIFEST_DIR}/p3_prog.txt", p3_bytes, p3_total_s)
        p3_wr_sync = delta_wr_bytes(ds_p3_0, ds_p3_sync)
        p3_wr_idle = delta_wr_bytes(ds_p3_0, ds_p3_idle)

        result["phases"]["phase3_mixed_churn"] = {
            **c_res,
            "sync_s": round(p3_sync_s, 3),
            "total_to_sync_s": round(p3_total_s, 3),
            "write_ratio_to_sync": round(p3_wr_sync / p3_bytes, 4),
            "write_ratio_incl_idle": round(p3_wr_idle / p3_bytes, 4),
            "disk_wr_bytes_to_sync": p3_wr_sync,
            "disk_wr_bytes_incl_idle": p3_wr_idle,
            "stalls_10s": p3_prog["stalls_10s"],
            "longest_stall_s": p3_prog["longest_stall_s"],
            "progress_1s": p3_prog["samples"],
            "zpool_alloc": alloc_p3,
            "hdd_to_sync": hdd_p3_sync,
            "hdd_incl_idle": hdd_p3_idle,
        }
        print(
            f"  Phase 3 done: mixed={p3_total_s:.1f}s (app={c_res['app_s']:.1f}s, sync={p3_sync_s:.1f}s), "
            f"commit p50/p95/p99/max={c_res['commit_p50_ms']:.1f}/{c_res['commit_p95_ms']:.1f}/"
            f"{c_res['commit_p99_ms']:.1f}/{c_res['commit_max_ms']:.1f} ms, "
            f"bulk={c_res['bulk_mib_s']} MiB/s, overlap={c_res['overlap_pct']}%",
            flush=True,
        )

        # Build final manifest (merge bulk_g0 + churn_updates)
        final_bulk = {}
        for ln in (MANIFEST_DIR / "bulk_g0.txt").read_text().splitlines():
            p = ln.split()
            if p:
                final_bulk[int(p[1])] = ln
        final_small = {}
        for ln in (MANIFEST_DIR / "churn_updates.txt").read_text().splitlines():
            p = ln.split()
            if not p:
                continue
            if p[0] == "bulk":
                final_bulk[int(p[1])] = ln
            elif p[0] == "small":
                final_small[int(p[1])] = ln
        final_lines = [final_bulk[k] for k in sorted(final_bulk)] + [final_small[k] for k in sorted(final_small)]
        (MANIFEST_DIR / "final_manifest.txt").write_text("\n".join(final_lines) + "\n")

        # ================= PHASE 4: REASSEMBLE =================
        collector.set_phase("phase4_reassemble")
        print("--- Phase 4: Reassemble ---", flush=True)
        collector.pause()
        t_r0 = time.monotonic()
        if fs_type == "zfs":
            sh(f"zpool export {pool_name}")
            for nm in dmz_names:
                sh(f"dmsetup remove {nm}")
            if split:
                for nm in tail_names + pref_names:
                    sh(f"dmsetup remove {nm}")
            # Recreate identical maps WITHOUT formatting
            for i, d in enumerate(DEVS):
                if split:
                    sh(f'dmsetup create {pref_names[i]} --table "0 {pref_sec} linear {d} 0"')
                    sh(f'dmsetup create {tail_names[i]} --table "0 {tail_sec} linear {d} {pref_sec}"')
                    sh("dmsetup mknodes")
                sh(f'dmsetup create {dmz_names[i]} --table "{dmz_tables[i]}"')
            sh("dmsetup mknodes")
            d_flags = " ".join(f"-d /dev/mapper/{nm}" for nm in dmz_names)
            if split:
                d_flags += " " + " ".join(f"-d /dev/mapper/{nm}" for nm in pref_names)
            sh(f"zpool import -N -R /mnt/alt {d_flags} {pool_guid}")
            sh(f"zfs mount {pool_name}/work")
            mnt_src = sh(f"findmnt -n -o SOURCE -M {WORK_ROOT}").strip()
            assert mnt_src == f"{pool_name}/work", f"Reimport mount mismatch: {mnt_src}"
            reimp_guid = sh(f"zpool get -Hp -o value guid {pool_name}").strip()
            assert reimp_guid == pool_guid, f"GUID mismatch {reimp_guid} != {pool_guid}"
        elif fs_type == "btrfs_dmz":
            sh(f"/bin/busybox umount {WORK_ROOT}")
            for nm in dmz_names:
                sh(f"dmsetup remove {nm}")
            for i in range(3):
                sh(f'dmsetup create {dmz_names[i]} --table "{dmz_tables[i]}"')
            sh("dmsetup mknodes")
            pathlib.Path("/proc/sys/vm/drop_caches").write_text("3\n")
            sh("btrfs device scan " + " ".join(f"/dev/mapper/{nm}" for nm in dmz_names))
            sh(f"/bin/busybox mount -t btrfs -o noatime /dev/mapper/{dmz_names[0]} {WORK_ROOT}")
        elif fs_type == "btrfs_zoned":
            sh(f"/bin/busybox umount {WORK_ROOT}")
            pathlib.Path("/proc/sys/vm/drop_caches").write_text("3\n")
            sh("btrfs device scan " + " ".join(DEVS))
            sh(f"/bin/busybox mount -t btrfs -o noatime {DEVS[0]} {WORK_ROOT}")
        reassemble_s = time.monotonic() - t_r0
        collector.resume()
        result["phases"]["phase4_reassemble"] = {"ok": True, "elapsed_s": round(reassemble_s, 3)}
        print(f"  Phase 4 done: reassembled cleanly in {reassemble_s:.2f}s", flush=True)

        # ================= PHASE 5: READ, VERIFY & SCRUB =================
        collector.set_phase("phase5_scan1")
        print("--- Phase 5: Scan 1 (cold) -> Scan 2 (warm) -> Full Verify -> Scrub ---", flush=True)
        hddsim_reset_all()
        s1 = sh_json(f"{WORKER} scan_small {WORK_ROOT} {sc['tree_dirs']} {sc['tree_per_dir']}")
        hdd_s1 = hddsim_stats_all(settle=True)

        collector.set_phase("phase5_scan2")
        hddsim_reset_all()
        s2 = sh_json(f"{WORKER} scan_small {WORK_ROOT} {sc['tree_dirs']} {sc['tree_per_dir']}")
        hdd_s2 = hddsim_stats_all(settle=True)

        collector.set_phase("phase5_verify")
        hddsim_reset_all()
        v5 = sh_json(
            f"{WORKER} verify {WORK_ROOT} {sc['tree_dirs']} {sc['tree_per_dir']} "
            f"{MANIFEST_DIR}/final_manifest.txt 1"
        )
        assert v5["ok"], "Phase 5 full verify failed"
        hdd_v5 = hddsim_stats_all(settle=True)

        collector.set_phase("phase5_scrub")
        hddsim_reset_all()
        t_sc0 = time.monotonic()
        if fs_type == "zfs":
            sh(f"zpool scrub -w {pool_name}")
            scrub_s = time.monotonic() - t_sc0
            zst = sh(f"zpool status -P {pool_name}")
            scrub_ok = ("0 errors" in zst) and ("repaired 0B" in zst) and ("No known data errors" in zst)
            zalloc_final = read_zpool_alloc(pool_name)
        else:
            zst = sh(f"btrfs scrub start -B {WORK_ROOT}")
            scrub_s = time.monotonic() - t_sc0
            scrub_ok = "no errors found" in zst
            zalloc_final = None
        hdd_sc = hddsim_stats_all(settle=True)

        result["phases"]["phase5_read_verify"] = {
            "scan1_cold": {**s1, "hdd": hdd_s1},
            "scan2_warm": {**s2, "hdd": hdd_s2},
            "full_verify": {**v5, "hdd": hdd_v5},
            "scrub_s": round(scrub_s, 3),
            "scrub_ok": scrub_ok,
            "final_status_text": zst,
            "zpool_alloc_final": zalloc_final,
            "hdd_scrub": hdd_sc,
        }
        print(
            f"  Phase 5 done: scan1={s1['elapsed_s']:.2f}s, scan2={s2['elapsed_s']:.2f}s, "
            f"verify={v5['read_mib_s']} MiB/s, scrub={scrub_s:.1f}s (ok={scrub_ok})",
            flush=True,
        )

        # Compute dm-zoned summary statistics across the entire run
        dmz_summary = {}
        if has_dmz and collector.dmz_ts:
            for nm in dmz_names:
                vals = [row["dmz"][nm] for row in collector.dmz_ts if nm in row["dmz"] and "rand_free" in row["dmz"][nm]]
                if not vals:
                    continue
                tot_r = vals[0]["rand_tot"]
                min_r = min(v["rand_free"] for v in vals)
                below_50 = sum(5 for v in vals if v["rand_free"] < 0.5 * tot_r)
                below_10 = sum(5 for v in vals if v["rand_free"] < 0.1 * tot_r)
                min_seq = min(v["seq_free"] for v in vals)
                tot_seq = vals[0]["seq_tot"]
                dmz_summary[nm] = {
                    "rand_tot": tot_r,
                    "min_rand_free": min_r,
                    "min_rand_free_pct": round(100.0 * min_r / tot_r, 2) if tot_r else 0.0,
                    "time_below_50pct_s": below_50,
                    "time_below_10pct_s": below_10,
                    "seq_tot": tot_seq,
                    "min_seq_free": min_seq,
                }

        # Aggregate summary row (matching plan Section 6 table)
        p1 = result["phases"]["phase1_bulk"]
        p2 = result["phases"]["phase2_tree"]
        p3 = result["phases"]["phase3_mixed_churn"]
        total_app_wr_bytes = p1["total_bytes"] + p2["total_bytes"] + p3["total_bytes"]
        total_disk_wr_idle = p1["disk_wr_bytes_incl_idle"] + p2["disk_wr_bytes_incl_idle"] + p3["disk_wr_bytes_incl_idle"]
        longest_stall = max(p1["longest_stall_s"], p2["longest_stall_s"], p3["longest_stall_s"])

        peak_spec_pct = None
        if fs_type == "zfs" and split:
            allocs = [a["special"] for a in (alloc_p1, alloc_p2_post, alloc_p3, zalloc_final) if a and a.get("special")]
            if allocs:
                peak_spec_pct = round(max(100.0 * x["alloc"] / x["size"] for x in allocs), 2)

        min_rand_pcts = [dmz_summary[nm]["min_rand_free_pct"] for nm in dmz_names if nm in dmz_summary]

        result["dmz_summary"] = dmz_summary
        result["dmz_timeseries"] = collector.dmz_ts
        result["summary"] = {
            "trial_id": trial_id,
            "arm": arm,
            "bulk_sync_mib_s": p1["end_to_sync_mib_s"],
            "last_half_mib_s": p1["last_half_mib_s"],
            "tree_files_s": p2["files_per_s_to_sync"],
            "mixed_s": p3["total_to_sync_s"],
            "commit_p50_ms": p3["commit_p50_ms"],
            "commit_p95_ms": p3["commit_p95_ms"],
            "commit_p99_ms": p3["commit_p99_ms"],
            "commit_max_ms": p3["commit_max_ms"],
            "longest_stall_s": longest_stall,
            "min_free_rand_pct_per_disk": min_rand_pcts,
            "write_ratio_incl_idle": round(total_disk_wr_idle / total_app_wr_bytes, 4),
            "peak_special_pct": peak_spec_pct,
            "scan1_s": round(s1["elapsed_s"], 2),
            "scan2_s": round(s2["elapsed_s"], 2),
            "verify_read_mib_s": v5["read_mib_s"],
            "scrub_s": round(scrub_s, 2),
            "verify_ok": bool(v5["ok"]),
            "scrub_ok": bool(scrub_ok),
            "reimport_ok": True,
        }
        result["pass"] = bool(v5["ok"] and scrub_ok)
        print(f"=== TRIAL {trial_id} SUMMARY: {json.dumps(result['summary'])} ===", flush=True)

    finally:
        collector.stop()
        # Clean teardown
        if fs_type == "zfs":
            sh(f"zpool export {pool_name} 2>/dev/null || true", check=False)
        else:
            sh(f"/bin/busybox umount {WORK_ROOT} 2>/dev/null || true", check=False)
        OUT_JSON.write_text(json.dumps(result, indent=2))
        print(f"=== WROTE {OUT_JSON} ===", flush=True)

if __name__ == "__main__":
    main()
'''

def parse_trial_spec(spec):
    # e.g. "A1" -> ("A1", "A"), "C32-1" -> ("C32-1", "C32"), "C0-2" -> ("C0-2", "C0"),
    # "BTRFS_DMZ-1" -> ("BTRFS_DMZ-1", "BTRFS_DMZ"), "BTRFS_ZONED-1" -> ("BTRFS_ZONED-1", "BTRFS_ZONED")
    if "-" in spec:
        arm = spec.rsplit("-", 1)[0]
        if arm in ARM_DEFS:
            return spec, arm
    for arm in sorted(ARM_DEFS.keys(), key=len, reverse=True):
        if spec == arm or (spec.startswith(arm) and spec[len(arm):].isdigit()):
            return spec, arm
    raise ValueError(f"Unknown trial spec: {spec}")

def run_one_trial(trial_spec, scale_name, out_dir):
    trial_id, arm = parse_trial_spec(trial_spec)
    sc = SCALES[scale_name]
    vm_dir = ROOT / "build/vm" / f"zfs_trial_{scale_name}_{trial_id}"
    share = vm_dir / "share"
    if vm_dir.exists():
        shutil.rmtree(vm_dir)
    (share / "bin").mkdir(parents=True)

    shutil.copy2(ROOT / "vm/guest/guest_init.sh", share / "guest_init.sh")
    os.chmod(share / "guest_init.sh", 0o755)
    shutil.copy2(ROOT / "build/bin/hddsim_ctl", share / "bin/hddsim_ctl")

    cfg = {
        "trial_id": trial_id,
        "arm": arm,
        "arm_def": ARM_DEFS[arm],
        "scale_name": scale_name,
        "scale_cfg": sc,
    }
    (share / "trial_cfg.json").write_text(json.dumps(cfg, indent=2))
    (share / "guest_runner.py").write_text(GUEST_RUNNER_PY)
    os.chmod(share / "guest_runner.py", 0o755)

    run_sh = r'''#!/usr/bin/env bash
set -euo pipefail
export PATH="/mnt/workspace/build/zfs-install/usr/sbin:/mnt/workspace/build/zfs-install/usr/bin:$PATH"
export LD_LIBRARY_PATH="/mnt/workspace/build/zfs-install/usr/lib:/mnt/workspace/build/zfs-install/usr/lib64:${LD_LIBRARY_PATH:-}"
mkdir -p /etc/zfs /var/lib/zfs
python3 /mnt/vmshare/guest_runner.py
'''
    (share / "run_job.sh").write_text(run_sh)
    os.chmod(share / "run_job.sh", 0o755)

    nr_z = sc["nr_zones"]
    pmr_z = sc["pmr_zones"]
    cmd = [
        QEMU,
        "-accel", "kvm", "-cpu", "host", "-smp", "8", "-m", "8G",
        "-nographic", "-no-reboot",
        "-kernel", KERNEL,
        "-initrd", INITRD,
        "-append", "console=ttyS0 quiet panic=-1",
        "-virtfs", "local,path=/,mount_tag=hostroot,security_model=none,readonly=on",
        "-virtfs", f"local,path={share},mount_tag=vmshare,security_model=none",
        "-virtfs", f"local,path={ROOT},mount_tag=workspace,security_model=none,readonly=on",
        "-object", "iothread,id=io0",
        "-object", "iothread,id=io1",
        "-object", "iothread,id=io2",
        "-device", "virtio-scsi-pci,id=scsi0,iothread=io0,num_queues=2,cmd_per_lun=32",
        "-device", "virtio-scsi-pci,id=scsi1,iothread=io1,num_queues=2,cmd_per_lun=32",
        "-device", "virtio-scsi-pci,id=scsi2,iothread=io2,num_queues=2,cmd_per_lun=32",
        "-device", f"scsi-hddsim,ram=on,bus=scsi0.0,scsi-id=0,lun=0,nr_zones={nr_z},pmr_zones={pmr_z},max_open_zones=128,ncq_depth=32,wce=on",
        "-device", f"scsi-hddsim,ram=on,bus=scsi1.0,scsi-id=0,lun=0,nr_zones={nr_z},pmr_zones={pmr_z},max_open_zones=128,ncq_depth=32,wce=on",
        "-device", f"scsi-hddsim,ram=on,bus=scsi2.0,scsi-id=0,lun=0,nr_zones={nr_z},pmr_zones={pmr_z},max_open_zones=128,ncq_depth=32,wce=on",
    ]

    log_path = out_dir / f"trial_{scale_name}_{trial_id}.log"
    t0 = time.monotonic()
    print(f"[{trial_id}] Launching QEMU VM (scale={scale_name}, log={log_path})...", flush=True)
    with open(log_path, "w") as lf:
        proc = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT)
        rc = proc.wait()
    dt = time.monotonic() - t0
    res_src = share / "trial_result.json"
    if not res_src.exists():
        tail = log_path.read_text()[-2000:]
        raise RuntimeError(f"[{trial_id}] VM exited rc={rc} after {dt:.1f}s without trial_result.json!\nTail:\n{tail}")
    res = json.loads(res_src.read_text())
    res["host_vm_wall_s"] = round(dt, 2)
    out_trial = out_dir / f"trial_{scale_name}_{trial_id}.json"
    out_trial.write_text(json.dumps(res, indent=2))
    shutil.rmtree(vm_dir, ignore_errors=True)
    print(f"[{trial_id}] Finished in {dt:.1f}s -> pass={res.get('pass')} | summary={res.get('summary')}", flush=True)
    return res

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--scale", choices=list(SCALES.keys()), default="full")
    ap.add_argument("--trials", default="A1,C0-1,C32-1,BTRFS_DMZ-1,BTRFS_ZONED-1")
    ap.add_argument("--parallel", type=int, default=1, help="Concurrent QEMU VMs (1 or 2 recommended)")
    ap.add_argument("--out-dir", default=str(RESULTS_DIR))
    args = ap.parse_args()

    out_dir = pathlib.Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    trial_list = [t.strip() for t in args.trials.split(",") if t.strip()]

    results = []
    if args.parallel <= 1:
        for t in trial_list:
            results.append(run_one_trial(t, args.scale, out_dir))
    else:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.parallel) as ex:
            futs = [ex.submit(run_one_trial, t, args.scale, out_dir) for t in trial_list]
            for f in futs:
                results.append(f.result())

    agg_path = out_dir / f"hc620_zfs_cmr_{args.scale}_results.json"
    # Merge with any existing trials in agg_path if present
    existing = {}
    if agg_path.exists():
        try:
            old = json.loads(agg_path.read_text())
            for r in old.get("trials", []):
                existing[r["trial_id"]] = r
        except Exception:
            pass
    for r in results:
        existing[r["trial_id"]] = r

    agg = {
        "scale": args.scale,
        "scale_cfg": SCALES[args.scale],
        "updated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "trials": list(existing.values()),
    }
    agg_path.write_text(json.dumps(agg, indent=2))
    print(f"\nSaved aggregated results ({len(agg['trials'])} trials) -> {agg_path}")

if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""
experiments/btl/run_kvm_btl_eval.py
End-to-End Live KVM Evaluation of HC620-BTL ("SpindleTier") vs Upstream Linux dm-zoned
using:
  - /dev/sda    : scsi-hddsim (Real-Time physics-calibrated HC620 ZBC SMR HDD, head_profile=on)
  - /dev/nvme0n1: Physical Intel Optane NVMe (/dev/nvme2n1p1, O_DIRECT / cache=none, offset >= 32 MiB)

Workloads per storage configuration:
  1. mkfs.ext4 (16 GiB across 128 block groups, non-lazy init + discard)
  2. Ext4 POSIX Atomic KV Checkpoints (80 x 16 KiB write -> fsync -> rename -> dir fsync)
  3. SQLite3 ACID Transactions on Ext4 (synchronous=FULL, WAL mode 120 tx & DELETE journal 60 tx)
  4. Ext4 256 MiB Sequential Bulk Write + fsync (tests 2 MiB OD SMR bypass vs M10 145 MiB/s cap)
  5. Btrfs CoW WAL fsync Append (80 x 64 KiB fsync commits)
  6. fio 4 KiB Zipfian(1.1) 70/30 Mixed R/W (QD=8 libaio, p50/p99 latency + IOPS + HDD busy breakdown)
"""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
VM_BUILD = ROOT / "build/vm/btl_eval"
SHARE_DIR = VM_BUILD / "share"
QEMU = str(ROOT / "build/qemu/qemu-system-x86_64")
KERNEL = "/boot/vmlinuz-7.2.11+deb13-amd64"
INITRD = str(ROOT / "build/vm/initramfs.cpio.gz")
OUT_JSON = ROOT / "results/btl/kvm_btl_eval_results.json"
OPTANE_HOST_DEV = os.environ.get("OPTANE_DEV", "/dev/nvme2n1p1")

GUEST_PY = r'''#!/usr/bin/env python3
import json
import mmap
import os
import pathlib
import sqlite3
import subprocess
import sys
import time

OUT_FILE = "/mnt/vmshare/kvm_btl_results.json"
ZONE_SEC = 524288
HDD_DEV = "/dev/sda"
OPT_DEV = "/dev/nvme0n1" if os.path.exists("/dev/nvme0n1") else "none"

def sh(cmd, check=True):
    p = subprocess.run(cmd, shell=True, text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if check and p.returncode != 0:
        raise RuntimeError(f"Command failed ({p.returncode}): {cmd}\nOutput:\n{p.stdout}")
    return p.stdout

def bmount(fstype, dev, mnt, opts=None):
    os.makedirs(mnt, exist_ok=True)
    opt_s = f"-o {opts}" if opts else ""
    sh(f"/bin/busybox mount -t {fstype} {opt_s} {dev} {mnt}")

def bumount(mnt):
    sh(f"sync && /bin/busybox umount {mnt}")

def drop_caches():
    with open("/proc/sys/vm/drop_caches", "w") as f:
        f.write("3\n")

def hdd_reset():
    sh(f"hddsim_ctl reset {HDD_DEV}")

def hdd_stats():
    return json.loads(sh(f"hddsim_ctl stats {HDD_DEV} --settle --json"))

def reset_all_hdd_zones():
    sh("dmsetup remove_all 2>/dev/null || true")
    sh("hc620_btl stop --dev-id 0 2>/dev/null || true")
    sh(f"blkzone reset -o {16 * ZONE_SEC} -c 240 {HDD_DEV}")

def wl_ext4_atomic_ckpt(mnt, n_tx=80, payload=16384):
    buf = b"K" * payload
    dirs = []
    dfds = []
    for d in range(4):
        dp = f"{mnt}/kv_{d}"
        os.makedirs(dp, exist_ok=True)
        dirs.append(dp)
        dfds.append(os.open(dp, os.O_RDONLY))
    lats_ms = []
    try:
        for i in range(n_tx):
            t0 = time.monotonic()
            di = i & 3
            dp = dirs[di]
            tmp_p = f"{dp}/item_{i & 31}.tmp"
            dst_p = f"{dp}/item_{i & 31}.dat"
            fd = os.open(tmp_p, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
            os.write(fd, buf)
            os.fsync(fd)
            os.close(fd)
            os.replace(tmp_p, dst_p)
            os.fsync(dfds[di])
            lats_ms.append((time.monotonic() - t0) * 1000.0)
    finally:
        for dfd in dfds:
            os.close(dfd)
    lats_ms.sort()
    return {
        "n_tx": n_tx,
        "p50_ms": round(lats_ms[len(lats_ms)//2], 3),
        "p99_ms": round(lats_ms[int(len(lats_ms)*0.99)], 3),
    }

def wl_sqlite_tx(db_path, journal_mode, n_tx):
    if os.path.exists(db_path):
        os.unlink(db_path)
    con = sqlite3.connect(db_path, isolation_level=None)
    cur = con.cursor()
    cur.execute(f"PRAGMA journal_mode={journal_mode};")
    cur.execute("PRAGMA synchronous=FULL;")
    cur.execute("CREATE TABLE kv (k INTEGER PRIMARY KEY, v BLOB, updated INT);")
    payload = b"S" * 2048
    lats_ms = []
    hdd_reset()
    t_start = time.monotonic()
    for i in range(n_tx):
        t0 = time.monotonic()
        cur.execute("BEGIN IMMEDIATE;")
        cur.execute("INSERT OR REPLACE INTO kv(k, v, updated) VALUES (?, ?, ?);",
                    (i & 63, payload, i))
        cur.execute("COMMIT;")
        lats_ms.append((time.monotonic() - t0) * 1000.0)
    wall_s = time.monotonic() - t_start
    con.close()
    st = hdd_stats()
    lats_ms.sort()
    return {
        "n_tx": n_tx,
        "wall_ms": round(wall_s * 1000.0, 2),
        "tps": round(n_tx / wall_s, 2),
        "p50_ms": round(lats_ms[len(lats_ms)//2], 3),
        "p99_ms": round(lats_ms[int(len(lats_ms)*0.99)], 3),
        "hdd": st,
    }

def wl_seq_bulk(mnt, mib=256):
    chunk = b"B" * 1048576
    p = f"{mnt}/bulk_256m.bin"
    hdd_reset()
    t0 = time.monotonic()
    fd = os.open(p, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
    for _ in range(mib):
        os.write(fd, chunk)
    os.fsync(fd)
    os.close(fd)
    wall_s = time.monotonic() - t0
    st = hdd_stats()
    return {
        "mib": mib,
        "wall_ms": round(wall_s * 1000.0, 2),
        "bw_mib_s": round(mib / wall_s, 2),
        "hdd": st,
    }

def wl_btrfs_walsync(dev, n_commits=80):
    sh(f"mkfs.btrfs -f -b 8G {dev} >/dev/null")
    bmount("btrfs", dev, "/mnt/btrfs_t")
    buf = b"W" * 65536
    lats_ms = []
    hdd_reset()
    t_start = time.monotonic()
    fd = os.open("/mnt/btrfs_t/wal.log", os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
    for _ in range(n_commits):
        t0 = time.monotonic()
        os.write(fd, buf)
        os.fsync(fd)
        lats_ms.append((time.monotonic() - t0) * 1000.0)
    os.close(fd)
    wall_s = time.monotonic() - t_start
    st = hdd_stats()
    bumount("/mnt/btrfs_t")
    lats_ms.sort()
    return {
        "n_commits": n_commits,
        "wall_ms": round(wall_s * 1000.0, 2),
        "commits_per_s": round(n_commits / wall_s, 2),
        "p50_ms": round(lats_ms[len(lats_ms)//2], 3),
        "p99_ms": round(lats_ms[int(len(lats_ms)*0.99)], 3),
        "hdd": st,
    }

def wl_fio_zipf_mixed(dev):
    # Pre-populate 512 MiB region (2 full SMR zones > 32 MiB HDD DRAM read cache), warm hot Zipf set, then run 20 MiB QD=8
    sh(f"fio --name=prep --filename={dev} --rw=write --bs=1m --size=512m --direct=1 --ioengine=psync >/dev/null")
    sh(f"fio --name=warm --filename={dev} --rw=randrw --rwmixread=70 --bs=4k --size=512m --io_size=16m "
       f"--random_distribution=zipf:1.15 --direct=1 --ioengine=libaio --iodepth=8 >/dev/null")
    hdd_reset()
    out = sh(f"fio --name=zipf4k --filename={dev} --rw=randrw --rwmixread=70 --bs=4k --size=512m --io_size=20m "
             f"--random_distribution=zipf:1.15 --direct=1 --ioengine=libaio --iodepth=8 --output-format=json")
    st = hdd_stats()
    fj = json.loads(out)["jobs"][0]
    r, w = fj["read"], fj["write"]
    return {
        "read_iops": round(r["iops"], 2),
        "write_iops": round(w["iops"], 2),
        "total_iops": round(r["iops"] + w["iops"], 2),
        "rd_p50_us": round(r["clat_ns"]["percentile"].get("50.000000", 0) / 1e3, 2),
        "rd_p99_us": round(r["clat_ns"]["percentile"].get("99.000000", 0) / 1e3, 2),
        "wr_p50_us": round(w["clat_ns"]["percentile"].get("50.000000", 0) / 1e3, 2),
        "wr_p99_us": round(w["clat_ns"]["percentile"].get("99.000000", 0) / 1e3, 2),
        "hdd": st,
    }

STACKS = [
    {
        "id": "dmzoned_no_optane",
        "title": "Linux dm-zoned (No Optane)",
        "kind": "dmzoned",
    },
    {
        "id": "btl_no_optane",
        "title": "HC620-BTL Standalone (No Optane)",
        "kind": "btl",
        "args": "--optane none --format",
    },
    {
        "id": "btl_optane_wt_lru_64m",
        "title": "HC620-BTL + 0.1% Optane (Write-Through LRU)",
        "kind": "btl",
        "args": f"--optane {OPT_DEV} --optane-off-mib 32 --optane-mib 64 --optane-wr-cap-mibs 145 --write-through --no-larc --format",
    },
    {
        "id": "btl_optane_m10_64m",
        "title": "HC620-BTL + 0.1% Optane M10 (64 MiB, 145 MiB/s cap)",
        "kind": "btl",
        "args": f"--optane {OPT_DEV} --optane-off-mib 128 --optane-mib 64 --optane-wr-cap-mibs 145 --format",
    },
    {
        "id": "btl_optane_900p_64m",
        "title": "HC620-BTL + 0.1% Optane 900P (64 MiB, unthrottled)",
        "kind": "btl",
        "args": f"--optane {OPT_DEV} --optane-off-mib 256 --optane-mib 64 --format",
    },
    {
        "id": "btl_optane_m10_14g",
        "title": "HC620-BTL + Full 14 GiB Optane M10 Slice",
        "kind": "btl",
        "args": f"--optane {OPT_DEV} --optane-off-mib 512 --optane-mib 14336 --optane-wr-cap-mibs 145 --format",
    },
]

all_results = []
sh("modprobe ublk_drv && modprobe dm-zoned && modprobe ext4 && modprobe btrfs")

for stk in STACKS:
    if "optane_" in stk["id"] and stk["kind"] == "btl" and OPT_DEV == "none":
        print(f"Skipping {stk['id']} (no Optane NVMe passed in)")
        continue

    print(f"\n================ {stk['title']} ================", flush=True)
    reset_all_hdd_zones()
    btl_stats_file = f"/tmp/btl_stats_{stk['id']}.json"
    if os.path.exists(btl_stats_file):
        os.unlink(btl_stats_file)

    if stk["kind"] == "dmzoned":
        tbl = sh(f"mini_dmzadm {HDD_DEV} 8").strip()
        sh(f'dmsetup create dmz0 --table "{tbl}"')
        sh("dmsetup mknodes")
        bdev = "/dev/mapper/dmz0"
    else:
        sh(f"hc620_btl start --dev-id 0 --hdd {HDD_DEV} {stk['args']} --stats-out {btl_stats_file} --daemon")
        bdev = "/dev/ublkb0"
        for _ in range(50):
            if os.path.exists(bdev):
                break
            time.sleep(0.05)

    entry = {"id": stk["id"], "title": stk["title"]}

    # 1. mkfs.ext4 (16 GiB non-lazy init across 128 block groups)
    hdd_reset()
    t0 = time.monotonic()
    sh(f"mkfs.ext4 -F -q -b 4096 -E lazy_itable_init=0,lazy_journal_init=0 {bdev} 16G")
    mkfs_s = time.monotonic() - t0
    entry["mkfs_ext4_16g"] = {"wall_ms": round(mkfs_s * 1000.0, 2), "hdd": hdd_stats()}
    print(f"  mkfs.ext4 16G      : {mkfs_s*1e3:8.1f} ms", flush=True)

    bmount("ext4", bdev, "/mnt/ext4_t")

    # 2. Ext4 Atomic KV Checkpoints (80 tx)
    hdd_reset()
    t0 = time.monotonic()
    ck = wl_ext4_atomic_ckpt("/mnt/ext4_t", n_tx=80)
    ck_s = time.monotonic() - t0
    ck["wall_ms"] = round(ck_s * 1000.0, 2)
    ck["tps"] = round(80.0 / ck_s, 2)
    ck["hdd"] = hdd_stats()
    entry["ext4_atomic_ckpt"] = ck
    print(f"  ext4_atomic_ckpt   : {ck['tps']:8.2f} tx/s (p99={ck['p99_ms']:.2f} ms, wall={ck['wall_ms']:.1f} ms)", flush=True)

    # 3. SQLite3 ACID WAL & DELETE journal
    sq_wal = wl_sqlite_tx("/mnt/ext4_t/bench_wal.db", "WAL", 120)
    entry["sqlite_wal_full"] = sq_wal
    print(f"  sqlite WAL (FULL)  : {sq_wal['tps']:8.2f} tx/s (p99={sq_wal['p99_ms']:.2f} ms)", flush=True)

    sq_del = wl_sqlite_tx("/mnt/ext4_t/bench_del.db", "DELETE", 60)
    entry["sqlite_delete_full"] = sq_del
    print(f"  sqlite DEL (FULL)  : {sq_del['tps']:8.2f} tx/s (p99={sq_del['p99_ms']:.2f} ms)", flush=True)

    # 4. Ext4 256 MiB Sequential Bulk Write + fsync
    bulk = wl_seq_bulk("/mnt/ext4_t", mib=256)
    entry["ext4_seq_256m"] = bulk
    print(f"  ext4 seq 256 MiB   : {bulk['bw_mib_s']:8.2f} MiB/s (wall={bulk['wall_ms']:.1f} ms)", flush=True)

    bumount("/mnt/ext4_t")

    # 5. Btrfs CoW WAL fsync Append (80 x 64 KiB)
    bt = wl_btrfs_walsync(bdev, n_commits=80)
    entry["btrfs_walsync"] = bt
    print(f"  btrfs walsync 64K  : {bt['commits_per_s']:8.2f} tx/s (p99={bt['p99_ms']:.2f} ms)", flush=True)

    # 6. Raw Block fio Zipfian(1.1) 4 KiB 70/30 Mixed R/W
    fz = wl_fio_zipf_mixed(bdev)
    entry["fio_zipf4k_mixed"] = fz
    print(f"  fio Zipf 4K 70/30  : {fz['total_iops']:8.1f} IOPS (rd_p50={fz['rd_p50_us']:.1f} us, rd_p99={fz['rd_p99_us']:.1f} us)", flush=True)

    if stk["kind"] == "dmzoned":
        sh("dmsetup remove dmz0")
    else:
        sh("hc620_btl stop --dev-id 0")
        if os.path.exists(btl_stats_file):
            entry["btl_internal"] = json.loads(pathlib.Path(btl_stats_file).read_text())

    all_results.append(entry)

pathlib.Path(OUT_FILE).write_text(json.dumps({"stacks": all_results}, indent=2))
print("=== ALL KVM BTL BENCHMARKS COMPLETED ===")
'''

def main():
    if VM_BUILD.exists():
        shutil.rmtree(VM_BUILD)
    (SHARE_DIR / "bin").mkdir(parents=True, exist_ok=True)
    OUT_JSON.parent.mkdir(parents=True, exist_ok=True)

    shutil.copy2(ROOT / "vm/guest/guest_init.sh", SHARE_DIR / "guest_init.sh")
    os.chmod(SHARE_DIR / "guest_init.sh", 0o755)
    (SHARE_DIR / "guest_bench.py").write_text(GUEST_PY)
    os.chmod(SHARE_DIR / "guest_bench.py", 0o755)
    (SHARE_DIR / "run_job.sh").write_text("#!/usr/bin/env bash\nset -euo pipefail\npython3 /mnt/vmshare/guest_bench.py\n")
    os.chmod(SHARE_DIR / "run_job.sh", 0o755)

    hdd_img = VM_BUILD / "hc620_rt.raw"
    hdd_zmeta = VM_BUILD / "hc620_rt.zmeta"
    with open(hdd_img, "wb") as f:
        f.truncate(64 * 1024 * 1024 * 1024)

    cmd = [
        QEMU,
        "-accel", "kvm",
        "-cpu", "host",
        "-smp", "8",
        "-m", "8G",
        "-nographic",
        "-no-reboot",
        "-kernel", KERNEL,
        "-initrd", INITRD,
        "-append", "console=ttyS0 quiet panic=-1",
        "-virtfs", "local,path=/,mount_tag=hostroot,security_model=none,readonly=on",
        "-virtfs", f"local,path={SHARE_DIR},mount_tag=vmshare,security_model=none",
        "-virtfs", f"local,path={ROOT},mount_tag=workspace,security_model=none,readonly=on",
        "-object", "iothread,id=io0",
        "-device", "virtio-scsi-pci,id=scsi0,iothread=io0,num_queues=4,cmd_per_lun=32",
        "-drive", f"file={hdd_img},if=none,id=drv_hdd,format=raw,cache=writeback,aio=threads",
        "-device", f"scsi-hddsim,drive=drv_hdd,bus=scsi0.0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,head_profile=on,zmeta={hdd_zmeta}",
    ]

    if os.path.exists(OPTANE_HOST_DEV):
        cmd += [
            "-drive", f"file={OPTANE_HOST_DEV},if=none,id=drv_opt,format=raw,cache=none,aio=threads",
            "-device", "nvme,drive=drv_opt,serial=OPTANE900P",
        ]
    else:
        print(f"WARNING: {OPTANE_HOST_DEV} not found; running No-Optane stacks only")

    log_path = VM_BUILD / "kvm_btl.log"
    print(f"Booting KVM guest (log -> {log_path})...", flush=True)
    t0 = time.monotonic()
    with open(log_path, "w") as lf:
        proc = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT)
        rc = proc.wait()
    dt = time.monotonic() - t0
    print(f"KVM guest exited with code {rc} in {dt:.1f}s")
    print(log_path.read_text()[-4000:])

    res_in = SHARE_DIR / "kvm_btl_results.json"
    if not res_in.exists():
        sys.exit(1)
    shutil.copy2(res_in, OUT_JSON)
    shutil.rmtree(VM_BUILD, ignore_errors=True)
    print(f"Saved KVM evaluation results to {OUT_JSON}")

if __name__ == "__main__":
    main()

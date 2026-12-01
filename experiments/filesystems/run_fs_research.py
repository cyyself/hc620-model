#!/usr/bin/env python3
"""
Step 7 — Zoned Filesystem Design-Space Research Runner (Local KVM Part 1 & Part 2)
Evaluates F2FS (zoned), Btrfs (zoned), ZoneFS, and Ext4 (conventional PMR) across:
  - scsi-hddsim-fast (ram=on DRAM backing)
  - scsi-hddsim-fast (drive=... local NVMe SSD backing)
  - scsi-hddsim      (Real-Time hardware timing emulator)
and captures exact Linux kernel block_rq_issue traces for direct replay on real /dev/sdc.
"""
import json
import os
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
TRACE_DIR = ROOT / "results/filesystems/fs_traces"
TRACE_DIR.mkdir(parents=True, exist_ok=True)

GUEST_BENCH_PY = r'''#!/usr/bin/env python3
import concurrent.futures
import ctypes
import fcntl
import json
import mmap
import os
import pathlib
import random
import shutil
import struct
import subprocess
import sys
import time

MODE = sys.argv[1]  # "fast" (sda=ram, sdb=ssd) or "rt" (sda=rt)
OUT_JSON = "/mnt/vmshare/results.json"
TRACE_OUT_DIR = pathlib.Path("/mnt/vmshare/traces")
TRACE_OUT_DIR.mkdir(parents=True, exist_ok=True)

BLKRESETZONE = 0x40101283
ZONE_SEC = 524288
ZONE_BYTES = 256 * 1024 * 1024

BANDS = [
    ("b0_od",     16,  40, 0.001, "OD (Zone 524+, f=0.001)"),
    ("b1_q1",     64,  40, 0.242, "Q1 (Zone 13000+, f=0.242)"),
    ("b2_mid",   112,  40, 0.500, "Mid (Zone 26324+, f=0.500)"),
    ("b3_pmradj",160,  40, 0.745, "PMR-Colocated 74% (Zone 38984+, u~u_PMR)"),
    ("b4_id",    208,  40, 0.999, "ID (Zone 52106+, f=0.999)"),
]

def sh(cmd, check=True):
    return subprocess.run(cmd, shell=True, check=check, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout

def bmount(fstype, dev, mnt, opts=None):
    opt_str = f"-o {opts}" if opts else ""
    sh(f"/bin/busybox mount -t {fstype} {opt_str} {dev} {mnt}")

def bumount(mnt):
    sh(f"sync && /bin/busybox umount {mnt}")

def drop_caches():
    with open("/proc/sys/vm/drop_caches", "w") as f:
        f.write("3\n")

def reset_swr_range(dev, start_z=16, count_z=240):
    sh(f"blkzone reset -o {start_z * ZONE_SEC} -c {count_z} {dev}")

def hdd_reset(dev):
    sh(f"hddsim_ctl reset {dev}")

def hdd_stats(dev, settle=True):
    cmd = ["hddsim_ctl", "stats", dev, "--json"]
    if settle:
        cmd.append("--settle")
    return json.loads(subprocess.check_output(cmd, text=True))

def dev_number(dev_path):
    st = os.stat(dev_path)
    maj = os.major(st.st_rdev)
    mino = os.minor(st.st_rdev)
    return (maj << 20) | mino

class BlockTracer:
    def __init__(self, dev_path, save_name=None):
        self.dev_path = dev_path
        self.save_name = save_name
        self.troot = pathlib.Path("/sys/kernel/tracing")

    def __enter__(self):
        if not self.save_name:
            return self
        dnum = dev_number(self.dev_path)
        (self.troot / "events/block/block_rq_issue/enable").write_text("0\n")
        (self.troot / "buffer_size_kb").write_text("32768\n")
        (self.troot / "events/block/block_rq_issue/filter").write_text(f"dev == {dnum}\n")
        (self.troot / "trace").write_text("")
        (self.troot / "events/block/block_rq_issue/enable").write_text("1\n")
        return self

    def __exit__(self, exc_type, exc, tb):
        if not self.save_name:
            return
        (self.troot / "events/block/block_rq_issue/enable").write_text("0\n")
        lines = []
        with open(self.troot / "trace", "r") as f:
            for ln in f:
                if "block_rq_issue:" in ln:
                    lines.append(ln)
        (TRACE_OUT_DIR / f"{self.save_name}.trace").write_text("".join(lines))

def dm_setup_f2fs_band(dev, band_start_z, band_len_z=40, pmr_zones=2):
    sh("dmsetup remove_all 2>/dev/null || true")
    sh(f'dmsetup create pmr_meta --table "0 {pmr_zones * ZONE_SEC} linear {dev} 0"')
    sh(f'dmsetup create smr_band --table "0 {band_len_z * ZONE_SEC} linear {dev} {band_start_z * ZONE_SEC}"')
    sh("dmsetup mknodes")
    return "/dev/mapper/pmr_meta", "/dev/mapper/smr_band"

def dm_teardown():
    sh("dmsetup remove smr_band pmr_meta 2>/dev/null || true")
    sh("dmsetup remove_all 2>/dev/null || true")
    sh("dmsetup mknodes")

def wl_atomic_ckpt_tx(mnt, n_tx=100, payload_bytes=16384):
    """POSIX atomic file replace (write tmp -> fsync -> rename -> dir fsync):
    forces F2FS checkpoint / NAT+SIT+CP updates in PMR alongside SMR data+node logs!"""
    buf = b"C" * payload_bytes
    dpath = f"{mnt}/kv"
    os.makedirs(dpath, exist_ok=True)
    dfd = os.open(dpath, os.O_RDONLY)
    try:
        for i in range(n_tx):
            tmp_p = f"{dpath}/k_{i & 31}.tmp"
            dst_p = f"{dpath}/k_{i & 31}.val"
            fd = os.open(tmp_p, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
            os.write(fd, buf)
            os.fsync(fd)
            os.close(fd)
            os.replace(tmp_p, dst_p)
            os.fsync(dfd)
    finally:
        os.close(dfd)

def wl_sync_tx(mnt, n_tx=150, payload_bytes=16384):
    buf = b"T" * payload_bytes
    fds = []
    for d in range(4):
        os.makedirs(f"{mnt}/d{d}", exist_ok=True)
    for i in range(n_tx):
        p = f"{mnt}/d{i & 3}/tx_{i & 15}.log"
        fd = os.open(p, os.O_CREAT | os.O_WRONLY | os.O_APPEND, 0o644)
        os.write(fd, buf)
        os.fsync(fd)
        os.close(fd)

def wl_seq_bulk(mnt, total_mib=256, chunk_kib=1024):
    chunk = b"B" * (chunk_kib * 1024)
    n_chunks = (total_mib * 1024) // chunk_kib
    fd = os.open(f"{mnt}/bulk.dat", os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
    for _ in range(n_chunks):
        os.write(fd, chunk)
    os.fsync(fd)
    os.close(fd)

def wl_wal_sync_append(fpath, n_commits=150, commit_bytes=65536, direct=False):
    flags = os.O_WRONLY
    if not fpath.startswith("/mnt/zonefs"):
        flags |= os.O_CREAT | os.O_TRUNC
    if direct:
        flags |= os.O_DIRECT | os.O_DSYNC
        mm = mmap.mmap(-1, commit_bytes)
        mm[:] = b"W" * commit_bytes
        fd = os.open(fpath, flags, 0o644)
        for _ in range(n_commits):
            os.writev(fd, [mm])
        os.close(fd)
        mm.close()
    else:
        buf = b"W" * commit_bytes
        fd = os.open(fpath, flags, 0o644)
        for _ in range(n_commits):
            os.write(fd, buf)
            os.fsync(fd)
        os.close(fd)

def wl_multistream_append(mnt, n_streams=6, per_stream_mib=32, chunk_bytes=65536):
    exts = ["db", "log", "sst", "idx", " cold", "bak"]
    buf = b"M" * chunk_bytes
    iters = (per_stream_mib * 1048576) // chunk_bytes
    def worker(sid):
        ext = ["db", "log", "txt", "bin", "mp4", "arc"][sid % 6]
        fd = os.open(f"{mnt}/stream_{sid}.{ext}", os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
        for _ in range(iters):
            os.write(fd, buf)
        os.fsync(fd)
        os.close(fd)
    with concurrent.futures.ThreadPoolExecutor(max_workers=n_streams) as ex:
        futs = [ex.submit(worker, s) for s in range(n_streams)]
        for f in futs:
            f.result()

def wl_mixed_rw(read_path, write_path, file_mib=128, n_reads=1200, append_mib=64, direct_zonefs=False):
    max_blk = (file_mib * 1048576) // 4096
    rng_offsets = [random.Random(9001 + i).randrange(0, max_blk) * 4096 for i in range(n_reads)]

    def reader_worker(tid):
        rfd = os.open(read_path, os.O_RDONLY | os.O_DIRECT)
        mm = mmap.mmap(-1, 4096)
        for idx in range(tid, n_reads, 8):
            os.lseek(rfd, rng_offsets[idx], os.SEEK_SET)
            os.readv(rfd, [mm])
        mm.close()
        os.close(rfd)

    def writer_worker():
        if direct_zonefs:
            wfd = os.open(write_path, os.O_WRONLY | os.O_DIRECT)
            mm = mmap.mmap(-1, 262144)
            mm[:] = b"A" * 262144
            for _ in range((append_mib * 1048576) // 262144):
                os.writev(wfd, [mm])
            os.fsync(wfd)
            mm.close()
            os.close(wfd)
        else:
            wfd = os.open(write_path, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
            chunk = b"A" * 262144
            for _ in range((append_mib * 1048576) // 262144):
                os.write(wfd, chunk)
            os.fsync(wfd)
            os.close(wfd)

    with concurrent.futures.ThreadPoolExecutor(max_workers=9) as ex:
        wf = ex.submit(writer_worker)
        rfs = [ex.submit(reader_worker, t) for t in range(8)]
        wf.result()
        for rf in rfs:
            rf.result()

results = []

def record(tag, store_label, fs_name, extra, dev, wall_s, workload_mib=0.0):
    st = hdd_stats(dev, settle=True)
    hw_s = st["hw_settled_ms"] / 1000.0
    row = {
        "tag": tag,
        "store": store_label,
        "fs": fs_name,
        "guest_wall_ms": round(wall_s * 1000.0, 3),
        "workload_mib": round(workload_mib, 3),
        "sim_bw_mib_s": round(workload_mib / hw_s, 3) if hw_s > 0 and workload_mib > 0 else 0.0,
        "guest_wall_bw_mib_s": round(workload_mib / wall_s, 3) if wall_s > 0 and workload_mib > 0 else 0.0,
        "stats": st,
    }
    row.update(extra)
    if "n_ops" in row and hw_s > 0:
        row["sim_iops"] = round(row["n_ops"] / hw_s, 2)
        row["guest_wall_iops"] = round(row["n_ops"] / wall_s, 2) if wall_s > 0 else 0.0
    results.append(row)
    print(f"[{store_label:8s}] {tag:30s} | wall={wall_s*1e3:7.1f}ms | hw_settled={st['hw_settled_ms']:8.1f}ms "
          f"| busy={st['media_busy_ms']:8.1f}ms (fg_seek={st['fg_seek_ms']:6.1f}, dst_seek={st['dst_seek_ms']:6.1f}) "
          f"| speedup={st['speedup_x']:6.1f}x", flush=True)

if MODE == "fast":
    devs = [("fast_ram", "/dev/sda"), ("fast_ssd", "/dev/sdb")]
else:
    devs = [("realtime", "/dev/sda")]

for store_label, dev in devs:
    capture = (store_label == "fast_ram")
    is_rt = (store_label == "realtime")

    # =========================================================================
    # SUITE 1: F2FS Radial SMR Placement Sweep & Tiered Radial Allocator
    # =========================================================================
    bands_to_run = [BANDS[0], BANDS[3]] if is_rt else BANDS
    for b_id, b_start, b_len, b_frac, b_desc in bands_to_run:
        reset_swr_range(dev, b_start, b_len)
        pmr_d, smr_d = dm_setup_f2fs_band(dev, b_start, b_len, pmr_zones=2)
        sh(f"mkfs.f2fs -f -m -c {smr_d} {pmr_d} >/dev/null")
        bmount("f2fs", pmr_d, "/mnt/fs1", "active_logs=6")

        # 1A. POSIX Atomic Replace + Dir-fsync Checkpoint Workload (100 x 16 KiB: PMR CP <-> SMR Data/Node!)
        tr_ckpt = f"f2fs_ckpt_{b_id}" if (capture and b_id in ("b0_od", "b3_pmradj")) else None
        hdd_reset(dev)
        t0 = time.monotonic()
        with BlockTracer(dev, tr_ckpt):
            wl_atomic_ckpt_tx("/mnt/fs1", n_tx=100, payload_bytes=16384)
        dt = time.monotonic() - t0
        record(f"f2fs_ckpt_{b_id}", store_label, "f2fs",
               {"suite": "radial_ckpt", "band": b_id, "stroke_frac": b_frac, "n_ops": 100},
               dev, dt, workload_mib=100 * 16384 / 1048576.0)

        # 1B. Roll-Forward File fsync Storm (120 x 16 KiB fsync — SMR warm-node + SMR data!)
        if not is_rt:
            hdd_reset(dev)
            t0 = time.monotonic()
            wl_sync_tx("/mnt/fs1", n_tx=120, payload_bytes=16384)
            dt = time.monotonic() - t0
            record(f"f2fs_rollfwd_{b_id}", store_label, "f2fs",
                   {"suite": "radial_rollfwd", "band": b_id, "stroke_frac": b_frac, "n_ops": 120},
                   dev, dt, workload_mib=120 * 16384 / 1048576.0)

        # 1C. Sequential Bulk 256 MiB Write + fsync (ZBR OD->ID bandwidth scaling!)
        tr_bulk = f"f2fs_bulk_{b_id}" if (capture and b_id in ("b0_od", "b3_pmradj")) else None
        hdd_reset(dev)
        t0 = time.monotonic()
        with BlockTracer(dev, tr_bulk):
            wl_seq_bulk("/mnt/fs1", total_mib=256, chunk_kib=1024)
        dt = time.monotonic() - t0
        record(f"f2fs_bulk256m_{b_id}", store_label, "f2fs",
               {"suite": "radial_bulk", "band": b_id, "stroke_frac": b_frac},
               dev, dt, workload_mib=256.0)

        bumount("/mnt/fs1")
        dm_teardown()

    # 1D. HC620-Aware Radial Tiered LSM Design vs Naive Single-Band (100 x 16K Atomic Checkpoint + 256 MiB SSTable)
    if not is_rt:
        for layout_id, wal_z, sst_z in [
            ("lsm_naive_od",      16,  40),   # Both Hot KV/WAL & Cold SSTable at OD (Zones 16..63)
            ("lsm_naive_pmradj", 160, 184),   # Both Hot KV/WAL & Cold SSTable at 74% PMR-Adj (Zones 160..207)
            ("lsm_radial_tiered",160,  16),   # Hot KV/WAL @ 74% PMR-Adj + Cold SSTable @ OD!
        ]:
            reset_swr_range(dev, 16, 200)
            sh("dmsetup remove_all 2>/dev/null || true")
            sh(f'dmsetup create pmr_wal --table "0 {2 * ZONE_SEC} linear {dev} 0"')
            sh(f'dmsetup create smr_wal --table "0 {24 * ZONE_SEC} linear {dev} {wal_z * ZONE_SEC}"')
            sh(f'dmsetup create pmr_sst --table "0 {2 * ZONE_SEC} linear {dev} {2 * ZONE_SEC}"')
            sh(f'dmsetup create smr_sst --table "0 {24 * ZONE_SEC} linear {dev} {sst_z * ZONE_SEC}"')
            sh("dmsetup mknodes")
            sh("mkfs.f2fs -f -m -c /dev/mapper/smr_wal /dev/mapper/pmr_wal >/dev/null")
            sh("mkfs.f2fs -f -m -c /dev/mapper/smr_sst /dev/mapper/pmr_sst >/dev/null")
            bmount("f2fs", "/dev/mapper/pmr_wal", "/mnt/fs1", "active_logs=6")
            bmount("f2fs", "/dev/mapper/pmr_sst", "/mnt/fs2", "active_logs=6")

            hdd_reset(dev)
            t0 = time.monotonic()
            wl_atomic_ckpt_tx("/mnt/fs1", n_tx=100, payload_bytes=16384)
            wl_seq_bulk("/mnt/fs2", total_mib=256, chunk_kib=1024)
            dt = time.monotonic() - t0
            record(layout_id, store_label, "f2fs_tiered",
                   {"suite": "tiered_lsm", "wal_zone": wal_z, "sst_zone": sst_z},
                   dev, dt, workload_mib=256.0 + (100 * 16384 / 1048576.0))

            bumount("/mnt/fs1")
            bumount("/mnt/fs2")
            dm_teardown()

    # =========================================================================
    # SUITE 2: F2FS Mount Knobs (active_logs=2/4/6, barrier vs nobarrier) & ZoneFS ABAB Cliff
    # =========================================================================
    logs_list = [2, 6] if is_rt else [2, 4, 6]
    for alogs in logs_list:
        reset_swr_range(dev, 16, 48)
        pmr_d, smr_d = dm_setup_f2fs_band(dev, 16, 48, pmr_zones=2)
        sh(f"mkfs.f2fs -f -m -c {smr_d} {pmr_d} >/dev/null")
        bmount("f2fs", pmr_d, "/mnt/fs1", f"active_logs={alogs}")
        hdd_reset(dev)
        t0 = time.monotonic()
        wl_multistream_append("/mnt/fs1", n_streams=6, per_stream_mib=24, chunk_bytes=65536)
        dt = time.monotonic() - t0
        record(f"f2fs_6stream_logs{alogs}", store_label, "f2fs",
               {"suite": "f2fs_knobs", "active_logs": alogs},
               dev, dt, workload_mib=144.0)
        bumount("/mnt/fs1")
        dm_teardown()

    if not is_rt:
        reset_swr_range(dev, 16, 40)
        pmr_d, smr_d = dm_setup_f2fs_band(dev, 16, 40, pmr_zones=2)
        sh(f"mkfs.f2fs -f -m -c {smr_d} {pmr_d} >/dev/null")
        bmount("f2fs", pmr_d, "/mnt/fs1", "active_logs=6,nobarrier")
        hdd_reset(dev)
        t0 = time.monotonic()
        wl_atomic_ckpt_tx("/mnt/fs1", n_tx=100, payload_bytes=16384)
        dt = time.monotonic() - t0
        record("f2fs_ckpt_b0_od_nobarrier", store_label, "f2fs",
               {"suite": "f2fs_knobs", "nobarrier": True, "n_ops": 100},
               dev, dt, workload_mib=100 * 16384 / 1048576.0)
        bumount("/mnt/fs1")
        dm_teardown()

    # ZoneFS Multi-Zone ABAB 256K Ping-Pong Cliff vs Application-Batched 2M vs 6-Zone Round-Robin
    reset_swr_range(dev, 16, 240)
    sh(f"mkzonefs -f {dev} >/dev/null")
    os.makedirs("/mnt/zonefs", exist_ok=True)
    bmount("zonefs", dev, "/mnt/zonefs")

    # 2A. Strict 2-zone ABAB 256 KiB alternation (64 MiB total)
    hdd_reset(dev)
    t0 = time.monotonic()
    with BlockTracer(dev, "zonefs_abab_256k" if capture else None):
        f0 = os.open("/mnt/zonefs/seq/0", os.O_WRONLY | os.O_DIRECT)
        f1 = os.open("/mnt/zonefs/seq/1", os.O_WRONLY | os.O_DIRECT)
        mm = mmap.mmap(-1, 262144); mm[:] = b"P" * 262144
        for _ in range(128):
            os.writev(f0, [mm])
            os.writev(f1, [mm])
        os.fsync(f0); os.fsync(f1)
        mm.close(); os.close(f0); os.close(f1)
    dt = time.monotonic() - t0
    record("zonefs_abab_256k", store_label, "zonefs",
           {"suite": "pingpong", "pattern": "ABAB_256K"}, dev, dt, workload_mib=64.0)

    # 2B. Application-batched 2-zone 2 MiB (8 x 256 KiB per zone before switching, 64 MiB total)
    hdd_reset(dev)
    t0 = time.monotonic()
    with BlockTracer(dev, "zonefs_batched_2m" if capture else None):
        f2 = os.open("/mnt/zonefs/seq/2", os.O_WRONLY | os.O_DIRECT)
        f3 = os.open("/mnt/zonefs/seq/3", os.O_WRONLY | os.O_DIRECT)
        mm = mmap.mmap(-1, 262144); mm[:] = b"Q" * 262144
        for _ in range(16):
            for _ in range(8):
                os.writev(f2, [mm])
            for _ in range(8):
                os.writev(f3, [mm])
        os.fsync(f2); os.fsync(f3)
        mm.close(); os.close(f2); os.close(f3)
    dt = time.monotonic() - t0
    record("zonefs_batched_2m", store_label, "zonefs",
           {"suite": "pingpong", "pattern": "BATCHED_2M"}, dev, dt, workload_mib=64.0)

    if not is_rt:
        # 2C. 6-zone round-robin 256 KiB (ABAC... avoids 2-zone ping-pong, 96 MiB total)
        hdd_reset(dev)
        t0 = time.monotonic()
        zfds = [os.open(f"/mnt/zonefs/seq/{4 + k}", os.O_WRONLY | os.O_DIRECT) for k in range(6)]
        mm = mmap.mmap(-1, 262144); mm[:] = b"R" * 262144
        for _ in range(64):
            for zfd in zfds:
                os.writev(zfd, [mm])
        for zfd in zfds:
            os.fsync(zfd)
            os.close(zfd)
        mm.close()
        dt = time.monotonic() - t0
        record("zonefs_k6_256k", store_label, "zonefs",
               {"suite": "pingpong", "pattern": "K6_RR_256K"}, dev, dt, workload_mib=96.0)

    # =========================================================================
    # SUITE 3: 4-Filesystem Head-to-Head (ZoneFS vs F2FS vs Btrfs vs Ext4-PMR)
    # =========================================================================
    # 3A. ZoneFS: 256 MiB seq write, 150x64K O_DSYNC WAL, and Mixed R/W
    hdd_reset(dev)
    t0 = time.monotonic()
    f_seq = os.open("/mnt/zonefs/seq/12", os.O_WRONLY | os.O_DIRECT)
    mm1m = mmap.mmap(-1, 1048576); mm1m[:] = b"Z" * 1048576
    for _ in range(256):
        os.writev(f_seq, [mm1m])
    os.fsync(f_seq); os.close(f_seq); mm1m.close()
    dt = time.monotonic() - t0
    record("head2head_seq256m_zonefs", store_label, "zonefs",
           {"suite": "head2head", "workload": "seq_256m"}, dev, dt, workload_mib=256.0)

    hdd_reset(dev)
    t0 = time.monotonic()
    with BlockTracer(dev, "zonefs_wal_sync" if capture else None):
        wl_wal_sync_append("/mnt/zonefs/seq/13", n_commits=150, commit_bytes=65536, direct=True)
    dt = time.monotonic() - t0
    record("head2head_walsync_zonefs", store_label, "zonefs",
           {"suite": "head2head", "workload": "wal_sync_150x64k", "n_ops": 150},
           dev, dt, workload_mib=150 * 65536 / 1048576.0)

    if not is_rt:
        # Prepopulate seq/14 with 128 MiB for mixed R/W
        fp = os.open("/mnt/zonefs/seq/14", os.O_WRONLY | os.O_DIRECT)
        mm1m = mmap.mmap(-1, 1048576); mm1m[:] = b"D" * 1048576
        for _ in range(128):
            os.writev(fp, [mm1m])
        os.fsync(fp); os.close(fp); mm1m.close()
        drop_caches()
        hdd_reset(dev)
        t0 = time.monotonic()
        wl_mixed_rw("/mnt/zonefs/seq/14", "/mnt/zonefs/seq/15",
                    file_mib=128, n_reads=1200, append_mib=64, direct_zonefs=True)
        dt = time.monotonic() - t0
        record("head2head_mixedrw_zonefs", store_label, "zonefs",
               {"suite": "head2head", "workload": "mixed_rw"}, dev, dt,
               workload_mib=64.0 + (1200 * 4096 / 1048576.0))

    bumount("/mnt/zonefs")

    # 3B. F2FS Zoned (OD hybrid: PMR 0..1 + SMR 16..55)
    reset_swr_range(dev, 16, 48)
    pmr_d, smr_d = dm_setup_f2fs_band(dev, 16, 40, pmr_zones=2)
    sh(f"mkfs.f2fs -f -m -c {smr_d} {pmr_d} >/dev/null")
    bmount("f2fs", pmr_d, "/mnt/fs1", "active_logs=6")

    hdd_reset(dev)
    t0 = time.monotonic()
    wl_seq_bulk("/mnt/fs1", total_mib=256, chunk_kib=1024)
    dt = time.monotonic() - t0
    record("head2head_seq256m_f2fs", store_label, "f2fs",
           {"suite": "head2head", "workload": "seq_256m"}, dev, dt, workload_mib=256.0)

    hdd_reset(dev)
    t0 = time.monotonic()
    wl_wal_sync_append("/mnt/fs1/wal.log", n_commits=150, commit_bytes=65536, direct=False)
    dt = time.monotonic() - t0
    record("head2head_walsync_f2fs", store_label, "f2fs",
           {"suite": "head2head", "workload": "wal_sync_150x64k", "n_ops": 150},
           dev, dt, workload_mib=150 * 65536 / 1048576.0)

    if not is_rt:
        drop_caches()
        hdd_reset(dev)
        t0 = time.monotonic()
        wl_mixed_rw("/mnt/fs1/bulk.dat", "/mnt/fs1/append_mix.dat",
                    file_mib=128, n_reads=1200, append_mib=64, direct_zonefs=False)
        dt = time.monotonic() - t0
        record("head2head_mixedrw_f2fs", store_label, "f2fs",
               {"suite": "head2head", "workload": "mixed_rw"}, dev, dt,
               workload_mib=64.0 + (1200 * 4096 / 1048576.0))

    bumount("/mnt/fs1")
    dm_teardown()

    # 3C. Btrfs Zoned (-O zoned -b 16G on /dev/sdX: PMR 0..15 + OD SMR 16..63)
    reset_swr_range(dev, 16, 240)
    hdd_reset(dev)
    t_mk0 = time.monotonic()
    sh(f"mkfs.btrfs -O zoned -m single -d single -b 16G -f {dev} >/dev/null")
    dt_mk = time.monotonic() - t_mk0
    record("mkfs_btrfs_zoned_16g", store_label, "btrfs",
           {"suite": "mkfs", "workload": "mkfs_btrfs_16g"}, dev, dt_mk, workload_mib=0.0)

    bmount("btrfs", dev, "/mnt/fs2")

    hdd_reset(dev)
    t0 = time.monotonic()
    with BlockTracer(dev, "btrfs_seq_256m" if capture else None):
        wl_seq_bulk("/mnt/fs2", total_mib=256, chunk_kib=1024)
    dt = time.monotonic() - t0
    record("head2head_seq256m_btrfs", store_label, "btrfs",
           {"suite": "head2head", "workload": "seq_256m"}, dev, dt, workload_mib=256.0)

    hdd_reset(dev)
    t0 = time.monotonic()
    with BlockTracer(dev, "btrfs_wal_sync" if capture else None):
        wl_wal_sync_append("/mnt/fs2/wal.log", n_commits=150, commit_bytes=65536, direct=False)
    dt = time.monotonic() - t0
    record("head2head_walsync_btrfs", store_label, "btrfs",
           {"suite": "head2head", "workload": "wal_sync_150x64k", "n_ops": 150},
           dev, dt, workload_mib=150 * 65536 / 1048576.0)

    if not is_rt:
        drop_caches()
        hdd_reset(dev)
        t0 = time.monotonic()
        wl_mixed_rw("/mnt/fs2/bulk.dat", "/mnt/fs2/append_mix.dat",
                    file_mib=128, n_reads=1200, append_mib=64, direct_zonefs=False)
        dt = time.monotonic() - t0
        record("head2head_mixedrw_btrfs", store_label, "btrfs",
               {"suite": "head2head", "workload": "mixed_rw"}, dev, dt,
               workload_mib=64.0 + (1200 * 4096 / 1048576.0))

    bumount("/mnt/fs2")

    # 3D. Ext4 on Conventional PMR Region (Zones 0..15 = 4 GiB @ u~0.673)
    if not is_rt:
        sh("dmsetup remove_all 2>/dev/null || true")
        sh(f'dmsetup create pmr_ext4 --table "0 {16 * ZONE_SEC} linear {dev} 0"')
        sh("dmsetup mknodes")
        sh("mkfs.ext4 -F -q /dev/mapper/pmr_ext4")
        bmount("ext4", "/dev/mapper/pmr_ext4", "/mnt/fs4")

        hdd_reset(dev)
        t0 = time.monotonic()
        wl_seq_bulk("/mnt/fs4", total_mib=256, chunk_kib=1024)
        dt = time.monotonic() - t0
        record("head2head_seq256m_ext4_pmr", store_label, "ext4_pmr",
               {"suite": "head2head", "workload": "seq_256m"}, dev, dt, workload_mib=256.0)

        hdd_reset(dev)
        t0 = time.monotonic()
        with BlockTracer(dev, "ext4_pmr_wal_sync" if capture else None):
            wl_wal_sync_append("/mnt/fs4/wal.log", n_commits=150, commit_bytes=65536, direct=False)
        dt = time.monotonic() - t0
        record("head2head_walsync_ext4_pmr", store_label, "ext4_pmr",
               {"suite": "head2head", "workload": "wal_sync_150x64k", "n_ops": 150},
               dev, dt, workload_mib=150 * 65536 / 1048576.0)

        drop_caches()
        hdd_reset(dev)
        t0 = time.monotonic()
        wl_mixed_rw("/mnt/fs4/bulk.dat", "/mnt/fs4/append_mix.dat",
                    file_mib=128, n_reads=1200, append_mib=64, direct_zonefs=False)
        dt = time.monotonic() - t0
        record("head2head_mixedrw_ext4_pmr", store_label, "ext4_pmr",
               {"suite": "head2head", "workload": "mixed_rw"}, dev, dt,
               workload_mib=64.0 + (1200 * 4096 / 1048576.0))

        bumount("/mnt/fs4")
        dm_teardown()

with open(OUT_JSON, "w") as f:
    json.dump(results, f, indent=2)
    f.flush()
    os.fsync(f.fileno())
print(f"=== SAVED {len(results)} ROWS TO {OUT_JSON} ===", flush=True)
'''


def run_vm_pass(mode: str) -> list:
    ssd_img = VMDIR / f"fs_bench_{mode}_64g.raw"
    zmeta = VMDIR / f"fs_bench_{mode}.zmeta"
    if zmeta.exists():
        zmeta.unlink()
    if ssd_img.exists():
        ssd_img.unlink()
    with open(ssd_img, "wb") as f:
        f.truncate(64 * 1024 * 1024 * 1024)

    try:
        with tempfile.TemporaryDirectory(dir=str(VMDIR)) as td:
            td_p = pathlib.Path(td)
            (td_p / "bin").mkdir()
            (td_p / "traces").mkdir()
            shutil.copy2(str(ROOT / "build/bin/hddsim_ctl"), str(td_p / "bin/hddsim_ctl"))
            (td_p / "bench.py").write_text(GUEST_BENCH_PY)
            (td_p / "bench.py").chmod(0o755)
            (td_p / "guest_init.sh").write_text(f"""#!/usr/bin/env bash
set -euo pipefail
export PATH="/mnt/vmshare/bin:/mnt/workspace/build/bin:/mnt/workspace/third_party/fio-src:/mnt/workspace/third_party/root/usr/sbin:/mnt/workspace/third_party/root/usr/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export LD_LIBRARY_PATH="/mnt/workspace/third_party/root/usr/lib/x86_64-linux-gnu:/mnt/workspace/third_party/root/lib/x86_64-linux-gnu:${{LD_LIBRARY_PATH:-}}"
mkdir -p /mnt/fs1 /mnt/fs2 /mnt/fs3 /mnt/fs4 /mnt/zonefs /sys/kernel/tracing
/bin/busybox mount -t tracefs tracefs /sys/kernel/tracing 2>/dev/null || true
for m in scsi_mod sd_mod virtio_scsi dm_mod f2fs btrfs zonefs ext4; do modprobe "$m" 2>/dev/null || true; done
python3 /mnt/vmshare/bench.py {mode}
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
                "-device", "virtio-scsi-pci,id=scsi0,iothread=io0,num_queues=4,cmd_per_lun=32",
            ]
            if mode == "fast":
                cmd += [
                    "-device", "scsi-hddsim-fast,ram=on,bus=scsi0.0,lun=0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on",
                    "-drive", f"file={ssd_img},if=none,id=drv_ssd,format=raw,cache=writeback,aio=threads",
                    "-device", f"scsi-hddsim-fast,drive=drv_ssd,bus=scsi0.0,lun=1,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,zmeta={zmeta}",
                ]
            else:
                cmd += [
                    "-drive", f"file={ssd_img},if=none,id=drv_rt,format=raw,cache=writeback,aio=threads",
                    "-device", f"scsi-hddsim,drive=drv_rt,bus=scsi0.0,lun=0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,zmeta={zmeta}",
                ]

            print(f"=== Launching KVM FS Pass: mode={mode} ===", flush=True)
            t0 = time.monotonic()
            proc = subprocess.run(cmd, text=True)
            if proc.returncode != 0:
                raise RuntimeError(f"QEMU pass {mode} failed with rc={proc.returncode}")
            print(f"=== Completed KVM FS Pass: mode={mode} in {time.monotonic()-t0:.1f}s ===", flush=True)

            if mode == "fast":
                for tf in (td_p / "traces").glob("*.trace"):
                    shutil.copy2(str(tf), str(TRACE_DIR / tf.name))
            return json.loads((td_p / "results.json").read_text())
    finally:
        if ssd_img.exists():
            ssd_img.unlink()
        if zmeta.exists():
            zmeta.unlink()


def main():
    fast_rows = run_vm_pass("fast")
    rt_rows = run_vm_pass("rt")
    out = {
        "kvm_fast_and_ssd": fast_rows,
        "kvm_realtime": rt_rows,
    }
    out_path = ROOT / "results/filesystems/fs_research_kvm.json"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(out, indent=2))
    print(f"Saved {len(fast_rows)} fast/ssd rows + {len(rt_rows)} realtime rows to {out_path}")
    for tf in sorted(TRACE_DIR.glob("*.trace")):
        print(f"  Trace {tf.name}: {sum(1 for _ in open(tf))} block_rq_issue events")


if __name__ == "__main__":
    main()

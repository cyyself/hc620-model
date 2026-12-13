#!/usr/bin/env python3
"""
experiments/btl/analyze_workload_patterns.py

Runs 8 canonical storage-paper benchmarks inside an 8-vCPU Linux 7.2.11 KVM guest
over `scsi-hddsim-fast` (ram=on) + `hc620_btl --trace-bin` (--discard-4k), capturing
exact Linux kernel block-layer I/O traces (READ, WRITE, FLUSH, DISCARD, FUA, REQ_META,
queue depth, and superpage fragmentation state) and analyzing each workload's disk
access pattern to guide the HC620-BTL v2 redesign.

Outputs: results/btl/workload_access_patterns.json
"""
import json
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
VM_BUILD = ROOT / "build/vm/btl_trace"
SHARE_DIR = VM_BUILD / "share"
QEMU = str(ROOT / "build/qemu/qemu-system-x86_64")
KERNEL = "/boot/vmlinuz-7.2.11+deb13-amd64"
INITRD = str(ROOT / "build/vm/initramfs.cpio.gz")
OUT_JSON = ROOT / "results/btl/workload_access_patterns.json"

GUEST_SCRIPT = r'''#!/usr/bin/env python3
import json
import os
import pathlib
import shutil
import struct
import subprocess
import time

SHARE = pathlib.Path("/mnt/vmshare")
HDD_DEV = "/dev/sda"
ZONE_SEC = 524288

# ublk opcodes from linux/ublk_cmd.h:
# UBLK_IO_OP_READ = 0, UBLK_IO_OP_WRITE = 1, UBLK_IO_OP_FLUSH = 2,
# UBLK_IO_OP_DISCARD = 3, UBLK_IO_OP_WRITE_ZEROES = 5
EV_STRUCT = struct.Struct("<QIIHHBBH")  # 24 bytes

def sh(cmd, check=True):
    p = subprocess.run(cmd, shell=True, text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if check and p.returncode != 0:
        raise RuntimeError(f"Cmd failed ({p.returncode}): {cmd}\n{p.stdout}")
    return p.stdout

def drop_caches():
    sh("sync")
    with open("/proc/sys/vm/drop_caches", "w") as f:
        f.write("3\n")

def analyze_trace_slice(bin_path, t0_ns, t1_ns):
    data = pathlib.Path(bin_path).read_bytes()
    n_all = len(data) // 24

    rd_ops = wr_ops = fl_ops = dc_ops = fua_ops = meta_ops = 0
    rd_blks = wr_blks = dc_blks = meta_rd_blks = meta_wr_blks = 0
    dc_sub2m_ops = dc_sub2m_blks = dc_ge2m_ops = dc_ge2m_blks = 0

    # Size buckets (in 4K blocks): [1 (4K), 2..4 (8-16K), 5..16 (20-64K), 17..32 (68-128K), >32 (>128K)]
    rd_sz_hist = [0, 0, 0, 0, 0]
    wr_sz_hist = [0, 0, 0, 0, 0]

    def sz_bucket(blks):
        if blks <= 1: return 0
        if blks <= 4: return 1
        if blks <= 16: return 2
        if blks <= 32: return 3
        return 4

    # Jump distance (in 4K blocks) between consecutive R/W I/Os:
    # [seq (0), same_sp (1..511), local (512..8192 = <=32M), far (>32M)]
    jump_hist = [0, 0, 0, 0]
    prev_end_lba = None

    # Single-stream vs 16-stream sequential read detector comparison
    scalar_last_end = None
    scalar_run = 0
    scalar_seq_blks = 0

    multi_ends = []  # up to 16 (end_lba, run_blks)
    multi_seq_blks = 0

    # Superpage touch & write locality
    sp_wr_blks = {}
    sp_small_wr_blks = {}  # writes < 128 KiB (<32 blks) per superpage
    written_lbas = set()
    overwritten_blks = 0
    seen_rd_lbas = set()
    second_hit_rd_blks = 0

    # Multi-block reads (>= 4 blks = 16 KiB) hitting fragmented superpages (sp_exc_cnt > 0)
    multiblk_rd_ops = 0
    frag_multiblk_rd_ops = 0
    frag_multiblk_rd_blks = 0

    qd_sum = 0
    qd_ge4_ops = 0
    total_window_evs = 0

    for idx in range(n_all):
        t_ns, lba4k, blks4k, sp_exc, qd, op, flags, _ = EV_STRUCT.unpack_from(data, idx * 24)
        if t_ns < t0_ns or t_ns > t1_ns:
            continue
        total_window_evs += 1
        qd_sum += qd
        if qd >= 4:
            qd_ge4_ops += 1
        is_fua = (flags & 1) != 0
        is_meta = (flags & 2) != 0
        if is_fua:
            fua_ops += 1
        if is_meta:
            meta_ops += 1

        if op == 0:  # READ
            rd_ops += 1
            rd_blks += blks4k
            if is_meta:
                meta_rd_blks += blks4k
            rd_sz_hist[sz_bucket(blks4k)] += 1
            if blks4k >= 4:
                multiblk_rd_ops += 1
                if sp_exc > 0:
                    frag_multiblk_rd_ops += 1
                    frag_multiblk_rd_blks += blks4k

            # Scalar single-stream read detector (v1)
            if scalar_last_end == lba4k:
                scalar_run += blks4k
            else:
                scalar_run = blks4k
            scalar_last_end = lba4k + blks4k
            if scalar_run >= 64:
                scalar_seq_blks += blks4k

            # 16-way multi-stream read detector (v2)
            matched_ms = False
            for mi, (me_end, me_run) in enumerate(multi_ends):
                if abs(int(lba4k) - int(me_end)) <= 8:
                    new_run = me_run + blks4k
                    multi_ends[mi] = (lba4k + blks4k, new_run)
                    if new_run >= 64 or blks4k >= 32:
                        multi_seq_blks += blks4k
                    matched_ms = True
                    break
            if not matched_ms:
                if len(multi_ends) >= 16:
                    multi_ends.pop(0)
                multi_ends.append((lba4k + blks4k, blks4k))
                if blks4k >= 64:
                    multi_seq_blks += blks4k

            # Reuse tracking (sample first 16 blks of huge sequential reads to stay fast)
            step = 1 if blks4k <= 32 else 4
            counted = 0
            for b in range(0, blks4k, step):
                lb = lba4k + b
                if lb in seen_rd_lbas or lb in written_lbas:
                    counted += step
                seen_rd_lbas.add(lb)
            second_hit_rd_blks += min(blks4k, counted)

            if prev_end_lba is not None:
                dlba = abs(int(lba4k) - int(prev_end_lba))
                if dlba == 0: jump_hist[0] += 1
                elif dlba < 512: jump_hist[1] += 1
                elif dlba <= 8192: jump_hist[2] += 1
                else: jump_hist[3] += 1
            prev_end_lba = lba4k + blks4k

        elif op in (1, 5):  # WRITE / WRITE_ZEROES
            wr_ops += 1
            wr_blks += blks4k
            if is_meta:
                meta_wr_blks += blks4k
            wr_sz_hist[sz_bucket(blks4k)] += 1

            sp = lba4k // 512
            sp_wr_blks[sp] = sp_wr_blks.get(sp, 0) + blks4k
            if blks4k < 32:  # < 128 KiB (missed by v1 stream filter if first in SP!)
                sp_small_wr_blks[sp] = sp_small_wr_blks.get(sp, 0) + blks4k

            for b in range(blks4k):
                lb = lba4k + b
                if lb in written_lbas:
                    overwritten_blks += 1
                else:
                    written_lbas.add(lb)

            if prev_end_lba is not None:
                dlba = abs(int(lba4k) - int(prev_end_lba))
                if dlba == 0: jump_hist[0] += 1
                elif dlba < 512: jump_hist[1] += 1
                elif dlba <= 8192: jump_hist[2] += 1
                else: jump_hist[3] += 1
            prev_end_lba = lba4k + blks4k

        elif op == 2:  # FLUSH
            fl_ops += 1

        elif op == 3:  # DISCARD
            dc_ops += 1
            dc_blks += blks4k
            if blks4k < 512:
                dc_sub2m_ops += 1
                dc_sub2m_blks += blks4k
            else:
                dc_ge2m_ops += 1
                dc_ge2m_blks += blks4k

    # How many <128K write blocks landed in superpages that accumulated >=32 write blocks (>=128K)?
    clustered_small_wr_blks = sum(
        v for sp, v in sp_small_wr_blks.items() if sp_wr_blks.get(sp, 0) >= 32
    )
    # Top-10% superpage write skew
    sp_counts = sorted(sp_wr_blks.values(), reverse=True)
    top10_n = max(1, len(sp_counts) // 10)
    top10_wr_share = (sum(sp_counts[:top10_n]) / max(1, wr_blks)) if sp_counts else 0.0

    rw_ops = max(1, rd_ops + wr_ops)
    return {
        "window_ms": round((t1_ns - t0_ns) / 1e6, 2),
        "total_bio_events": total_window_evs,
        "read_ops": rd_ops,
        "write_ops": wr_ops,
        "flush_ops": fl_ops,
        "discard_ops": dc_ops,
        "fua_ops": fua_ops,
        "meta_ops": meta_ops,
        "read_mib": round(rd_blks * 4096 / 1048576.0, 2),
        "write_mib": round(wr_blks * 4096 / 1048576.0, 2),
        "discard_mib": round(dc_blks * 4096 / 1048576.0, 2),
        "discard_sub2m_pct_ops": round(100.0 * dc_sub2m_ops / max(1, dc_ops), 1) if dc_ops else 0.0,
        "discard_sub2m_pct_bytes": round(100.0 * dc_sub2m_blks / max(1, dc_blks), 1) if dc_blks else 0.0,
        "read_ratio_ops_pct": round(100.0 * rd_ops / rw_ops, 1),
        "sync_intensity_per_1k_wr": round(1000.0 * (fua_ops + fl_ops) / max(1, wr_ops), 1),
        "meta_bio_pct": round(100.0 * meta_ops / max(1, total_window_evs), 1),
        "rd_size_hist_pct": [round(100.0 * x / max(1, rd_ops), 1) for x in rd_sz_hist],
        "wr_size_hist_pct": [round(100.0 * x / max(1, wr_ops), 1) for x in wr_sz_hist],
        "jump_dist_pct": [round(100.0 * x / max(1, sum(jump_hist)), 1) for x in jump_hist],
        "overwrite_blks_pct": round(100.0 * overwritten_blks / max(1, wr_blks), 1),
        "top10_sp_write_share_pct": round(100.0 * top10_wr_share, 1),
        "clustered_sub128k_wr_pct": round(100.0 * clustered_small_wr_blks / max(1, wr_blks), 1),
        "scalar_seq_rd_pct": round(100.0 * scalar_seq_blks / max(1, rd_blks), 1),
        "multistream16_seq_rd_pct": round(100.0 * multi_seq_blks / max(1, rd_blks), 1),
        "reuse_or_raw_rd_pct": round(100.0 * second_hit_rd_blks / max(1, rd_blks), 1),
        "frag_multiblk_rd_pct": round(100.0 * frag_multiblk_rd_ops / max(1, multiblk_rd_ops), 1) if multiblk_rd_ops else 0.0,
        "avg_qd": round(qd_sum / max(1, total_window_evs), 2),
        "qd_ge4_pct": round(100.0 * qd_ge4_ops / max(1, total_window_evs), 1),
        "distinct_written_sps": len(sp_wr_blks),
    }

def start_fresh_btl(trace_bin):
    sh("umount /mnt/wlt 2>/dev/null || true", check=False)
    sh("hc620_btl stop --dev-id 0 2>/dev/null || true", check=False)
    sh(f"blkzone reset -o {16 * ZONE_SEC} -c 240 {HDD_DEV}")
    if os.path.exists(trace_bin):
        os.unlink(trace_bin)
    sh(f"hc620_btl start --dev-id 0 --hdd {HDD_DEV} --optane none --discard-4k "
       f"--trace-bin {trace_bin} --format --daemon")
    for _ in range(50):
        if os.path.exists("/dev/ublkb0"):
            break
        time.sleep(0.05)

def run_git_aging_workload(mnt):
    repo = f"{mnt}/linux_sim_repo"
    os.makedirs(repo, exist_ok=True)
    sh(f"git init -q {repo}")
    sh(f"git -C {repo} config user.email 'bench@hc620.local'")
    sh(f"git -C {repo} config user.name 'HC620 Bench'")
    # Initial 240 source files across 16 subdirectories
    for d in range(16):
        os.makedirs(f"{repo}/sub_{d}", exist_ok=True)
    payload_base = ("/* C module header */\n" + ("int fn_line = 42;\n" * 450)).encode()
    for f in range(240):
        p = f"{repo}/sub_{f % 16}/mod_{f}.c"
        with open(p, "wb") as fp:
            fp.write(payload_base + f"\n/* file {f} */\n".encode())
    sh(f"git -C {repo} add -A && git -C {repo} commit -q -m 'initial import'")
    sh(f"fstrim {mnt}", check=False)
    drop_caches()

    t0 = time.monotonic_ns()
    # 10 aging commits: modify 30 files, delete 12 files, create 12 new files, commit
    for c in range(1, 11):
        for k in range(30):
            fid = (c * 19 + k * 7) % 240
            p = f"{repo}/sub_{fid % 16}/mod_{fid}.c"
            if os.path.exists(p):
                with open(p, "ab") as fp:
                    fp.write((f"// commit {c} patch {k}\n" * 120).encode())
        for k in range(12):
            old_p = f"{repo}/sub_{(c + k) % 16}/extra_{c-1}_{k}.c"
            if os.path.exists(old_p):
                os.unlink(old_p)
            new_p = f"{repo}/sub_{(c + k + 3) % 16}/extra_{c}_{k}.c"
            with open(new_p, "wb") as fp:
                fp.write(payload_base + f"// extra {c}_{k}\n".encode())
        sh(f"git -C {repo} add -A && git -C {repo} commit -q -m 'aging {c}'")
    sh(f"fstrim {mnt}", check=False)
    drop_caches()
    # Cold git status + git log -pstat + tar readback of aged working tree
    sh(f"git -C {repo} status >/dev/null")
    sh(f"tar -cf /dev/null {repo}")
    t1 = time.monotonic_ns()
    return t0, t1

def run_btrfs_cow_db(bdev):
    sh(f"mkfs.btrfs -f -b 8G {bdev} >/dev/null")
    os.makedirs("/mnt/wlt", exist_ok=True)
    sh(f"/bin/busybox mount -t btrfs -o discard=async {bdev} /mnt/wlt")
    sh("fstrim /mnt/wlt", check=False)
    # Run Varmail + SQLite WAL mix on Btrfs CoW!
    t0 = time.monotonic_ns()
    out_vm = sh("paper_workloads varmail /mnt/wlt 10").strip().splitlines()[-1]
    sh("fstrim /mnt/wlt", check=False)
    sh("sync")
    t1 = time.monotonic_ns()
    sh("/bin/busybox umount /mnt/wlt")
    return t0, t1, json.loads(out_vm)

sh("modprobe ublk_drv && modprobe ext4 && modprobe btrfs")
results = []

EXT4_SUITES = [
    ("varmail",    "Filebench Varmail (FAST'15/'21)",       "paper_workloads varmail /mnt/wlt 16"),
    ("fileserver", "Filebench Fileserver (FAST'15/'21)",    "paper_workloads fileserver /mnt/wlt 14"),
    ("webserver",  "Filebench Webserver (FAST'21)",         "paper_workloads webserver /mnt/wlt 80"),
    ("oltp",       "OLTP 8K Page Engine + WAL (FAST'21)",   "paper_workloads oltp /mnt/wlt 70"),
    ("lsm",        "RocksDB/LSM 4-Way Compact+YCSB (OSDI'21)", "paper_workloads lsm /mnt/wlt 120"),
    ("chunked",    "Cloud Chunked Prealloc+Verify (EBS)",   "paper_workloads chunked /mnt/wlt 64"),
]

for wid, title, cmd in EXT4_SUITES:
    print(f"Profiling {title} ...", flush=True)
    tbin = f"/tmp/trace_{wid}.bin"
    start_fresh_btl(tbin)
    sh("mkfs.ext4 -F -q -b 4096 -E lazy_itable_init=0,lazy_journal_init=0 /dev/ublkb0 16G")
    os.makedirs("/mnt/wlt", exist_ok=True)
    sh("/bin/busybox mount -t ext4 -o discard /dev/ublkb0 /mnt/wlt")

    out = sh(cmd).strip().splitlines()[-1]
    meta = json.loads(out)
    sh("sync && /bin/busybox umount /mnt/wlt")
    sh("hc620_btl stop --dev-id 0")

    prof = analyze_trace_slice(tbin, meta["t_start_ns"], meta["t_end_ns"])
    os.unlink(tbin)
    results.append({"id": wid, "title": title, "fs": "ext4", "app": meta, "profile": prof})
    print(f"  -> {prof['total_bio_events']} BIOs | R={prof['read_mib']}M W={prof['write_mib']}M "
          f"Trim={prof['discard_mib']}M (<2M:{prof['discard_sub2m_pct_bytes']}%) "
          f"| FragMultiRd={prof['frag_multiblk_rd_pct']}% | SeqRd(1 vs 16)={prof['scalar_seq_rd_pct']}%->{prof['multistream16_seq_rd_pct']}%",
          flush=True)

# 7. Git Repository Senescence / Aging (Conway et al., FAST '17)
print("Profiling Git Repository Aging & Cold Scan (FAST'17 Senescence) ...", flush=True)
tbin = "/tmp/trace_git.bin"
start_fresh_btl(tbin)
sh("mkfs.ext4 -F -q -b 4096 -E lazy_itable_init=0,lazy_journal_init=0 /dev/ublkb0 16G")
sh("/bin/busybox mount -t ext4 /dev/ublkb0 /mnt/wlt")
t0, t1 = run_git_aging_workload("/mnt/wlt")
sh("sync && /bin/busybox umount /mnt/wlt")
sh("hc620_btl stop --dev-id 0")
prof_git = analyze_trace_slice(tbin, t0, t1)
os.unlink(tbin)
results.append({"id": "git_aging", "title": "Git Repo Aging & Cold Scan (FAST'17)", "fs": "ext4", "profile": prof_git})
print(f"  -> {prof_git['total_bio_events']} BIOs | R={prof_git['read_mib']}M W={prof_git['write_mib']}M Trim={prof_git['discard_mib']}M", flush=True)

# 8. Btrfs CoW Metadata + Async Discard
print("Profiling Btrfs CoW Mail/Metadata Churn ...", flush=True)
tbin = "/tmp/trace_btrfs.bin"
start_fresh_btl(tbin)
t0, t1, bmeta = run_btrfs_cow_db("/dev/ublkb0")
sh("hc620_btl stop --dev-id 0")
prof_bt = analyze_trace_slice(tbin, t0, t1)
os.unlink(tbin)
results.append({"id": "btrfs_cow", "title": "Btrfs CoW Varmail + Async Discard", "fs": "btrfs", "app": bmeta, "profile": prof_bt})
print(f"  -> {prof_bt['total_bio_events']} BIOs | R={prof_bt['read_mib']}M W={prof_bt['write_mib']}M Trim={prof_bt['discard_mib']}M", flush=True)

(SHARE / "workload_access_patterns.json").write_text(json.dumps({"workloads": results}, indent=2))
print("=== TRACE PROFILING COMPLETE ===", flush=True)
'''

def main():
    if VM_BUILD.exists():
        shutil.rmtree(VM_BUILD)
    (SHARE_DIR / "bin").mkdir(parents=True, exist_ok=True)
    OUT_JSON.parent.mkdir(parents=True, exist_ok=True)

    shutil.copy2(ROOT / "vm/guest/guest_init.sh", SHARE_DIR / "guest_init.sh")
    os.chmod(SHARE_DIR / "guest_init.sh", 0o755)
    (SHARE_DIR / "profile_guest.py").write_text(GUEST_SCRIPT)
    os.chmod(SHARE_DIR / "profile_guest.py", 0o755)
    (SHARE_DIR / "run_job.sh").write_text("#!/usr/bin/env bash\nset -euo pipefail\npython3 /mnt/vmshare/profile_guest.py\n")
    os.chmod(SHARE_DIR / "run_job.sh", 0o755)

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
        "-device", "scsi-hddsim-fast,ram=on,bus=scsi0.0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,head_profile=on",
    ]

    log_path = VM_BUILD / "trace_kvm.log"
    print(f"Running fast-mode KVM block-trace profiler across 8 paper workloads...", flush=True)
    t0 = time.monotonic()
    with open(log_path, "w") as lf:
        rc = subprocess.call(cmd, stdout=lf, stderr=subprocess.STDOUT)
    dt = time.monotonic() - t0
    print(f"KVM trace profiler finished (rc={rc}) in {dt:.1f}s")
    print(log_path.read_text()[-4000:])

    res = SHARE_DIR / "workload_access_patterns.json"
    if not res.exists():
        sys.exit(1)
    shutil.copy2(res, OUT_JSON)
    shutil.rmtree(VM_BUILD, ignore_errors=True)
    print(f"Wrote {OUT_JSON}")

if __name__ == "__main__":
    main()

#!/usr/bin/env bash
set -euo pipefail

echo "=== 1. Verify Linux ZBC Host-Managed Discovery & Zone State Machine ==="
for dev in /dev/sda /dev/sdb /dev/sdc /dev/sdd; do
    bname="$(basename "$dev")"
    zmodel="$(cat "/sys/block/$bname/queue/zoned")"
    nzones="$(cat "/sys/block/$bname/queue/nr_zones")"
    echo "  $dev: zoned=$zmodel nr_zones=$nzones"
    [ "$zmodel" = "host-managed" ]
    [ "$nzones" = "256" ]
    blkzone reset "$dev"
    # Zone 16 starts at sector 16 * 524288 = 8388608 (4 GiB)
    blkzone open -o 8388608 -c 1 "$dev"
    blkzone close -o 8388608 -c 1 "$dev"
    blkzone finish -o 8388608 -c 1 "$dev"
    blkzone reset -o 8388608 -c 1 "$dev"
done

echo "=== 2. Verify 3-Way ZBC Timing Parity (Real-Time vs Fast-DRAM vs Fast-SSD) ==="
for dev in /dev/sda /dev/sdb /dev/sdc; do
    blkzone reset "$dev"
    # 2a. ZBC multi-zone SWR write + flush across 8 open zones
    hddsim_ctl reset "$dev"
    fio --name=zbd_swr --filename="$dev" --zonemode=zbd --direct=1 \
        --ioengine=libaio --iodepth=16 --rw=randwrite --bs=256k \
        --offset=4096m --size=2048m --io_size=64m --max_open_zones=8 \
        --randrepeat=1 --randseed=888 --fsync_on_close=1 >/dev/null
    hddsim_ctl stats "$dev" --settle --json > "/tmp/swr_$(basename "$dev").json"

    # 2b. Seek-bound 4 KiB random read (QD=16, 2400 IOs)
    hddsim_ctl reset "$dev"
    fio --name=seek_rr --filename="$dev" --direct=1 \
        --ioengine=libaio --iodepth=16 --rw=randread --bs=4k \
        --offset=0 --size=2048m --number_ios=2400 \
        --randrepeat=1 --randseed=42 >/dev/null
    hddsim_ctl stats "$dev" --settle --json > "/tmp/rr_$(basename "$dev").json"
done

python3 - <<'PY'
import json

for tag, label in [("swr", "ZBC 8-Zone SWR Write"), ("rr", "4K QD16 Random Read")]:
    rt  = json.load(open(f"/tmp/{tag}_sda.json"))
    ram = json.load(open(f"/tmp/{tag}_sdb.json"))
    ssd = json.load(open(f"/tmp/{tag}_sdc.json"))
    print(f"  [{label}]")
    for name, d in [("RT", rt), ("Fast-DRAM", ram), ("Fast-SSD", ssd)]:
        print(f"    {name:10s}: wall={d['wall_ms']:7.2f} ms  hw_settled={d['hw_settled_ms']:7.2f} ms  "
              f"busy={d['media_busy_ms']:7.2f} ms  speedup={d['speedup_x']:5.2f}x")
    busy_vals = [rt["media_busy_ms"], ram["media_busy_ms"], ssd["media_busy_ms"]]
    busy_spread = (max(busy_vals) - min(busy_vals)) / min(busy_vals) * 100.0
    print(f"    3-way media_busy_ms spread = {busy_spread:.2f}%")
    assert busy_spread < 12.0, f"{label} busy spread too high: {busy_spread:.2f}%"
    if tag == "rr":
        assert ram["speedup_x"] > 1.5, f"Expected Fast-DRAM speedup > 1.5x, got {ram['speedup_x']}"
        assert ssd["speedup_x"] > 2.5, f"Expected Fast-SSD speedup > 2.5x, got {ssd['speedup_x']}"
PY

echo "=== 3. Verify Native Zoned Filesystem (Btrfs -O zoned) on scsi-hddsim-fast ==="
blkzone reset /dev/sdb
hddsim_ctl reset /dev/sdb
mkfs.btrfs -f -O zoned -d single -m single /dev/sdb >/dev/null
/bin/busybox mount -t btrfs /dev/sdb /mnt/testfs
dd if=/dev/urandom of=/mnt/testfs/payload.bin bs=1M count=32 status=none
sync
SUM_BEFORE="$(sha256sum /mnt/testfs/payload.bin | awk '{print $1}')"
/bin/busybox umount /mnt/testfs
/bin/busybox mount -t btrfs /dev/sdb /mnt/testfs
SUM_AFTER="$(sha256sum /mnt/testfs/payload.bin | awk '{print $1}')"
/bin/busybox umount /mnt/testfs
[ "$SUM_BEFORE" = "$SUM_AFTER" ]
hddsim_ctl stats /dev/sdb --settle

echo "=== 4. Verify Optional Per-Head BPI & Dirty-Flush Precision Mode (head_profile=on on /dev/sdd) ==="
blkzone reset /dev/sdd
hddsim_ctl reset /dev/sdd
fio --name=hp_swr --filename=/dev/sdd --zonemode=zbd --direct=1 \
    --ioengine=libaio --iodepth=16 --rw=randwrite --bs=256k \
    --offset=4096m --size=2048m --io_size=64m --max_open_zones=8 \
    --randrepeat=1 --randseed=888 --fsync_on_close=1 >/dev/null
hddsim_ctl stats /dev/sdd --settle

echo "=== KVM_VERIFY_PASS ==="

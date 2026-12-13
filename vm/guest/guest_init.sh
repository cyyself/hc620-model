#!/usr/bin/env bash
export PATH="/mnt/vmshare/bin:/mnt/workspace/build/bin:/mnt/workspace/third_party/fio-src:/mnt/workspace/third_party/root/usr/sbin:/mnt/workspace/third_party/root/usr/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export LD_LIBRARY_PATH="/mnt/workspace/third_party/root/usr/lib/x86_64-linux-gnu:/mnt/workspace/third_party/root/lib/x86_64-linux-gnu:${LD_LIBRARY_PATH:-}"
mkdir -p /mnt/testfs

modprobe scsi_mod 2>/dev/null || true
modprobe sd_mod 2>/dev/null || true
modprobe virtio_scsi 2>/dev/null || true
modprobe virtio_blk 2>/dev/null || true
modprobe nvme 2>/dev/null || true
modprobe ublk_drv 2>/dev/null || true
modprobe ext4 2>/dev/null || true
modprobe f2fs 2>/dev/null || true
modprobe btrfs 2>/dev/null || true
modprobe zonefs 2>/dev/null || true
modprobe dm-zoned 2>/dev/null || true

echo "=== KVM GUEST BOOTED: $(uname -a) ==="
if [ -x /mnt/vmshare/run_job.sh ]; then
    /mnt/vmshare/run_job.sh
fi
sync
echo "=== KVM GUEST POWEROFF ==="
exec /bin/busybox poweroff -f

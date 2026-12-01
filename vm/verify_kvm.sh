#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
VM_BUILD="$ROOT_DIR/build/vm"
VERIFY_DIR="$VM_BUILD/verify"
SHARE_DIR="$VERIFY_DIR/share"
QEMU="$ROOT_DIR/build/qemu/qemu-system-x86_64"
KERNEL="/boot/vmlinuz-7.2.11+deb13-amd64"
INITRD="$VM_BUILD/initramfs.cpio.gz"
LOG="$VERIFY_DIR/verify_kvm.log"

rm -rf "$VERIFY_DIR"
mkdir -p "$SHARE_DIR/bin"

cp -f "$ROOT_DIR/vm/guest/guest_init.sh" "$SHARE_DIR/guest_init.sh"
cp -f "$ROOT_DIR/vm/guest/verify_guest.sh" "$SHARE_DIR/run_job.sh"
chmod +x "$SHARE_DIR/guest_init.sh" "$SHARE_DIR/run_job.sh"
cp -f "$ROOT_DIR/build/bin/hddsim_ctl" "$SHARE_DIR/bin/hddsim_ctl"

if [ ! -f "$INITRD" ]; then
    "$ROOT_DIR/vm/build_initramfs.sh"
fi

truncate -s 64G "$VERIFY_DIR/rt.raw" "$VERIFY_DIR/ssd.raw"

"$QEMU" \
    -accel kvm \
    -cpu host \
    -smp 8 \
    -m 8G \
    -nographic \
    -no-reboot \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyS0 quiet panic=-1" \
    -virtfs local,path=/,mount_tag=hostroot,security_model=none,readonly=on \
    -virtfs local,path="$SHARE_DIR",mount_tag=vmshare,security_model=none \
    -virtfs local,path="$ROOT_DIR",mount_tag=workspace,security_model=none,readonly=on \
    -object iothread,id=io0 \
    -device virtio-scsi-pci,id=scsi0,iothread=io0,num_queues=1,cmd_per_lun=32 \
    -drive "file=$VERIFY_DIR/rt.raw,if=none,id=drv_rt,format=raw,cache=writeback,aio=threads" \
    -device "scsi-hddsim,drive=drv_rt,bus=scsi0.0,scsi-id=0,lun=0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,zmeta=$VERIFY_DIR/rt.zmeta" \
    -device "scsi-hddsim-fast,ram=on,bus=scsi0.0,scsi-id=1,lun=0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on" \
    -drive "file=$VERIFY_DIR/ssd.raw,if=none,id=drv_ssd,format=raw,cache=writeback,aio=threads" \
    -device "scsi-hddsim-fast,drive=drv_ssd,bus=scsi0.0,scsi-id=2,lun=0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on,zmeta=$VERIFY_DIR/ssd.zmeta" \
    -device "scsi-hddsim-fast,ram=on,head_profile=on,bus=scsi0.0,scsi-id=3,lun=0,nr_zones=256,pmr_zones=16,max_open_zones=128,ncq_depth=32,wce=on" \
    > "$LOG" 2>&1

tail -n 30 "$LOG"
grep -q "=== KVM_VERIFY_PASS ===" "$LOG"
echo "KVM verification passed ($LOG)"

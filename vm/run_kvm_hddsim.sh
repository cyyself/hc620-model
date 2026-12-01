#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
VM_BUILD="$ROOT_DIR/build/vm"
SHARE_DIR="$VM_BUILD/standalone_share"
QEMU="$ROOT_DIR/build/qemu/qemu-system-x86_64"
KERNEL="/boot/vmlinuz-7.2.11+deb13-amd64"
INITRD="$VM_BUILD/initramfs.cpio.gz"
MODE="${HDDSIM_MODE:-rt}"          # "rt", "fast-ram", or "fast-ssd"
IMG="${HDDSIM_IMG:-$VM_BUILD/hc620_64g.raw}"
ZMETA="${HDDSIM_ZMETA:-$VM_BUILD/hc620_64g.zmeta}"
NR_ZONES="${HDDSIM_NR_ZONES:-256}"
PMR_ZONES="${HDDSIM_PMR_ZONES:-16}"
HEAD_PROFILE="${HDDSIM_HEAD_PROFILE:-off}"

mkdir -p "$VM_BUILD" "$SHARE_DIR/bin"
cp -f "$ROOT_DIR/vm/guest/guest_init.sh" "$SHARE_DIR/guest_init.sh"
chmod +x "$SHARE_DIR/guest_init.sh"
if [ -x "$ROOT_DIR/build/bin/hddsim_ctl" ]; then
    cp -f "$ROOT_DIR/build/bin/hddsim_ctl" "$SHARE_DIR/bin/hddsim_ctl"
fi
if [ ! -f "$INITRD" ]; then
    "$ROOT_DIR/vm/build_initramfs.sh"
fi

DEV_ARGS=()
if [ "$MODE" = "fast-ram" ]; then
    DEV_ARGS=(
        -device "scsi-hddsim-fast,ram=on,bus=scsi0.0,nr_zones=$NR_ZONES,pmr_zones=$PMR_ZONES,max_open_zones=128,ncq_depth=32,wce=on,head_profile=$HEAD_PROFILE"
    )
else
    if [ ! -f "$IMG" ]; then
        truncate -s 64G "$IMG"
    fi
    DEV_TYPE="scsi-hddsim"
    if [ "$MODE" = "fast-ssd" ]; then
        DEV_TYPE="scsi-hddsim-fast"
    fi
    DEV_ARGS=(
        -drive "file=$IMG,if=none,id=drv0,format=raw,cache=writeback,aio=threads"
        -device "$DEV_TYPE,drive=drv0,bus=scsi0.0,nr_zones=$NR_ZONES,pmr_zones=$PMR_ZONES,max_open_zones=128,ncq_depth=32,wce=on,head_profile=$HEAD_PROFILE,zmeta=$ZMETA"
    )
fi

exec "$QEMU" \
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
    "${DEV_ARGS[@]}"

#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
KVER="7.2.11+deb13-amd64"
OUT_DIR="$ROOT_DIR/build/vm"
STAGE_ROOT="$OUT_DIR/initrd_root"

mkdir -p "$OUT_DIR"
rm -rf "$STAGE_ROOT"
mkdir -p "$STAGE_ROOT"/{bin,sbin,etc,proc,sys,dev,lib,lib64,lib/x86_64-linux-gnu,mnt/host_ro,mnt/rw,mnt/newroot,run}

cp /usr/bin/busybox "$STAGE_ROOT/bin/busybox"
for app in sh mount umount mkdir mknod switch_root sleep cat ls echo dmesg poweroff reboot uname; do
    ln -sf busybox "$STAGE_ROOT/bin/$app"
done

cp /usr/bin/kmod "$STAGE_ROOT/bin/kmod"
ln -sf ../bin/kmod "$STAGE_ROOT/sbin/modprobe"
ln -sf ../bin/kmod "$STAGE_ROOT/sbin/insmod"

for bin in /usr/bin/busybox /usr/bin/kmod; do
    ldd "$bin" | awk '/=> \// {print $3} /^\t\// {print $1}' | while read -r lib; do
        dest="$STAGE_ROOT$lib"
        mkdir -p "$(dirname "$dest")"
        cp -L "$lib" "$dest"
    done
done

MODSRC="/lib/modules/$KVER"
MODDST="$STAGE_ROOT/lib/modules/$KVER"
mkdir -p "$MODDST"
cp "$MODSRC"/modules.* "$MODDST/"

grep -E "/(virtio|9p|netfs|overlay)" "$MODSRC/modules.dep" | tr ':' ' ' | tr ' ' '\n' | grep '\.ko' | sort -u | while read -r rel; do
    mkdir -p "$MODDST/$(dirname "$rel")"
    cp "$MODSRC/$rel" "$MODDST/$rel"
done

cat > "$STAGE_ROOT/init" <<'EOF'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev

/sbin/modprobe virtio_pci 2>/dev/null || true
/sbin/modprobe 9pnet_virtio
/sbin/modprobe 9p
/sbin/modprobe overlay

mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=524288 hostroot /mnt/host_ro
mount -t tmpfs -o size=2G tmpfs /mnt/rw
mkdir -p /mnt/rw/upper /mnt/rw/work /mnt/rw/localdata

mount -t overlay overlay -o lowerdir=/mnt/host_ro,upperdir=/mnt/rw/upper,workdir=/mnt/rw/work /mnt/newroot
mkdir -p /mnt/newroot/mnt/vmshare /mnt/newroot/mnt/workspace /mnt/newroot/tmp /mnt/newroot/run /mnt/newroot/var/tmp
mount -t tmpfs -o size=2G tmpfs /mnt/newroot/tmp
mount -t tmpfs -o size=256M tmpfs /mnt/newroot/run
mount -t 9p -o trans=virtio,version=9p2000.L,rw,msize=524288 vmshare /mnt/newroot/mnt/vmshare
mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=524288 workspace /mnt/newroot/mnt/workspace

mount --move /dev /mnt/newroot/dev
mount --move /proc /mnt/newroot/proc
mount --move /sys /mnt/newroot/sys

exec switch_root /mnt/newroot /mnt/vmshare/guest_init.sh
EOF
chmod +x "$STAGE_ROOT/init"

(cd "$STAGE_ROOT" && find . -print0 | cpio --null -o -H newc --quiet | gzip -1 > "$OUT_DIR/initramfs.cpio.gz")
rm -rf "$STAGE_ROOT"
ls -lh "$OUT_DIR/initramfs.cpio.gz"

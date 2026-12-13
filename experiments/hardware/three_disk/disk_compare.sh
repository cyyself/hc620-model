#!/bin/bash
# Compare performance of three HC620 host-managed SMR drives. DESTRUCTIVE.
# Each test is run on one disk at a time, interleaved across disks, so the
# disks are compared under identical conditions. Results: /root/diskcmp/*.json
set -u
DISKS="${DISKS:-sdf sdg sdh}"
OUT=/root/diskcmp
mkdir -p $OUT
ZS=524288                    # zone size, sectors (256 MiB)
NCONV=524
NZ=52156
NSAMP=24                     # sequential zones sampled across the stroke
RT=30

# safety: every target must be an empty-or-ours host-managed 14TB disk, unmounted, no holders
for d in $DISKS; do
  [ "$(cat /sys/block/$d/queue/zoned)" = host-managed ] || { echo "ABORT $d not host-managed"; exit 1; }
  [ "$(cat /sys/block/$d/size)" = 27344764928 ] || { echo "ABORT $d wrong size"; exit 1; }
  [ -z "$(ls /sys/block/$d/holders)" ] || { echo "ABORT $d has holders"; exit 1; }
done

fio_run() { # name disk args...
  local name=$1 d=$2; shift 2
  fio --name=$name --filename=/dev/$d --direct=1 --ioengine=libaio \
      --output-format=json --output=$OUT/${name}_$d.json "$@" >/dev/null 2>$OUT/${name}_$d.err
}

# ---- A. sequential write+read curve across the stroke (sequential zones) ----
for i in $(seq 0 $((NSAMP-1))); do
  z=$(( NCONV + i * (NZ - NCONV - 1) / (NSAMP-1) ))
  off=$(( z * ZS * 512 ))
  for d in $DISKS; do
    blkzone reset -o $((z*ZS)) -c 1 /dev/$d
    fio_run seqw_z$z $d --zonemode=zbd --rw=write --bs=1M --iodepth=4 --offset=$off --size=256M
    fio_run seqr_z$z $d --zonemode=zbd --rw=read  --bs=1M --iodepth=4 --offset=$off --size=256M
  done
  echo "seq zone $z done"
done

# ---- B. full-stroke 4K random read over the written sample zones ----
for qd in 1 32; do
  for d in $DISKS; do
    fio_run rr_full_qd$qd $d --zonemode=zbd --rw=randread --bs=4k --iodepth=$qd \
      --offset=$((NCONV*ZS*512)) --time_based --runtime=$RT --ramp_time=3 --randrepeat=0
  done
  echo "full-stroke randread qd$qd done"
done

# ---- C. conventional (CMR) region: fill 8 GiB, then random IO in it ----
for d in $DISKS; do
  fio_run conv_seqw $d --rw=write --bs=1M --iodepth=4 --offset=0 --size=8G
done
echo "conv fill done"
for t in "randread 1" "randread 32" "randwrite 1" "randwrite 32"; do
  set -- $t
  for d in $DISKS; do
    fio_run conv_${1}_qd$2 $d --rw=$1 --bs=4k --iodepth=$2 --offset=0 --size=8G \
      --time_based --runtime=$RT --ramp_time=3 --randrepeat=0
  done
  echo "conv $1 qd$2 done"
done
for d in $DISKS; do
  fio_run conv_seqr $d --rw=read --bs=1M --iodepth=4 --offset=0 --size=8G
done

# ---- D. all three disks concurrently: sequential write then read of 4 GiB at mid-stroke ----
zm=$(( NCONV + (NZ-NCONV)/2 ))
for d in $DISKS; do blkzone reset -o $((zm*ZS)) -c 16 /dev/$d; done
for rw in write read; do
  for d in $DISKS; do
    fio_run conc_$rw $d --zonemode=zbd --rw=$rw --bs=1M --iodepth=4 --offset=$((zm*ZS*512)) --size=4G &
  done
  wait
  echo "concurrent $rw done"
done
echo ALL DONE

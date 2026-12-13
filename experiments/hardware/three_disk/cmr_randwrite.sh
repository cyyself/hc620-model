#!/bin/bash
# Repeat 4K random-write test in the conventional (CMR) zones. DESTRUCTIVE.
set -u
OUT=/root/cmrrw
mkdir -p $OUT
CONV_BYTES=$((524 * 524288 * 512))   # all 524 conventional zones = 131 GiB
RT=40
for d in sdf sdg sdh; do
  [ "$(cat /sys/block/$d/queue/zoned)" = host-managed ] && [ "$(cat /sys/block/$d/size)" = 27344764928 ] \
    && [ -z "$(ls /sys/block/$d/holders)" ] || { echo "ABORT $d"; exit 1; }
done
ORDERS=("sdf sdg sdh" "sdg sdh sdf" "sdh sdf sdg")
for r in 0 1 2; do
  for t in "8g qd1 8G 1 0" "8g qd32 8G 32 0" "full qd1 $CONV_BYTES 1 0" "8g sync 8G 1 1"; do
    set -- $t
    for d in ${ORDERS[$r]}; do
      fio --name=rw --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randwrite --bs=4k \
          --iodepth=$4 --fsync=$5 --offset=0 --size=$3 --time_based --runtime=$RT --ramp_time=3 \
          --randrepeat=0 --output-format=json --output=$OUT/r${r}_${1}_${2}_$d.json >/dev/null 2>>$OUT/err.log
      echo "round $r $1 $2 $d done"
    done
  done
done
echo ALL DONE

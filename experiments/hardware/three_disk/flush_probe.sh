#!/bin/bash
# Flush cost vs. number of dirty writes, idle destage, and after-flush read slowdown. DESTRUCTIVE (CMR zones 0-15).
# Usage: flush_probe.sh <disk>. Results: /root/flushprobe/<disk>/
set -u
d=$1
OUT=/root/flushprobe/$d
mkdir -p $OUT
[ "$(cat /sys/block/$d/queue/zoned)" = host-managed ] && [ "$(cat /sys/block/$d/size)" = 27344764928 ] \
  && [ -z "$(ls /sys/block/$d/holders)" ] || { echo "ABORT $d"; exit 1; }
us() { echo $(( $(date +%s%N) / 1000 )); }
burst() { # bs n qd
  fio --name=b --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randwrite --bs=$1 --iodepth=$3 \
      --offset=0 --size=4G --number_ios=$2 --randrepeat=0 --norandommap=1 --output-format=terse >/dev/null 2>>$OUT/err.log
}
# baseline: sync with nothing dirty
for r in $(seq 10); do sg_sync /dev/$d; sleep 0.5; t=$(us); sg_sync /dev/$d; echo "{\"bs\":\"0\",\"n\":0,\"gap_ms\":0,\"sync_us\":$(( $(us) - t ))}" >> $OUT/flush.jsonl; done
# A: flush time vs dirty writes, written at QD32 then synced at once
for bs in 4k 64k 256k; do
  for n in 1 2 4 8 16 32 64 128 256 512; do
    for r in $(seq 8); do
      sg_sync /dev/$d; sleep 1
      burst $bs $n 32
      t=$(us); sg_sync /dev/$d
      echo "{\"bs\":\"$bs\",\"n\":$n,\"gap_ms\":0,\"sync_us\":$(( $(us) - t ))}" >> $OUT/flush.jsonl
    done
  done
  echo "$d flush $bs done"
done
# B: idle destage: 512 x 4K, wait gap, then sync
for gap in 0 50 100 200 400 800 1600 3200; do
  for r in $(seq 5); do
    sg_sync /dev/$d; sleep 1
    burst 4k 512 32
    sleep $(awk "BEGIN{print $gap/1000}")
    t=$(us); sg_sync /dev/$d
    echo "{\"bs\":\"4k\",\"n\":512,\"gap_ms\":$gap,\"sync_us\":$(( $(us) - t ))}" >> $OUT/flush.jsonl
  done
done
echo "$d idle done"
# C: random 4K reads (CMR, 4 GiB) for 3 s right after a large flush, vs after a long idle
for cond in after_flush after_idle; do
  sg_sync /dev/$d; sleep 1
  burst 4k 3000 32
  sg_sync /dev/$d
  [ $cond = after_idle ] && sleep 20
  fio --name=$cond --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randread --bs=4k --iodepth=1 \
      --offset=0 --size=4G --time_based --runtime=3 --randrepeat=0 --norandommap=1 \
      --write_lat_log=$OUT/$cond --output-format=json --output=$OUT/$cond.json >/dev/null 2>>$OUT/err.log
done
echo "$d ALL DONE"

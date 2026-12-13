#!/bin/bash
# What triggers the ~220 ms read stalls seen in mixed QD1 CMR cells? DESTRUCTIVE (CMR zones 0-15).
# Varies the read size and the write size separately, the read share and the queue depth.
# Usage: stall_probe.sh <disk>. Results: /root/stallprobe/<disk>/
set -u
d=$1
OUT=/root/stallprobe/$d
mkdir -p $OUT
[ "$(cat /sys/block/$d/queue/zoned)" = host-managed ] && [ "$(cat /sys/block/$d/size)" = 27344764928 ] \
  && [ -z "$(ls /sys/block/$d/holders)" ] || { echo "ABORT $d"; exit 1; }
run() { # tag rbs wbs mix qd
  sg_sync /dev/$d; sleep 2
  fio --name=$1 --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randrw --rwmixread=$4 --bs=$2,$3 \
      --iodepth=$5 --offset=0 --size=4G --time_based --runtime=8 --randrepeat=0 --norandommap=1 \
      --write_lat_log=$OUT/$1 --log_offset=1 --output-format=json --output=$OUT/$1.json >/dev/null 2>>$OUT/err.log
}
for bs in 4k 16k 32k 64k 128k 256k 512k 1m; do run same_${bs} $bs $bs 50 1; done
for rbs in 4k 64k 256k; do for wbs in 4k 64k 256k; do [ $rbs = $wbs ] || run r${rbs}_w${wbs} $rbs $wbs 50 1; done; done
for mix in 90 70 30 10; do run mix${mix}_64k 64k 64k $mix 1; done
for qd in 2 3 4; do run qd${qd}_64k 64k 64k 50 $qd; done
# writes followed by pure reads: does the stall need writes in flight, or only dirty data?
sg_sync /dev/$d; sleep 2
fio --name=w --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randwrite --bs=64k --iodepth=1 --offset=0 --size=4G \
    --number_ios=200 --randrepeat=0 --norandommap=1 --output-format=terse >/dev/null 2>>$OUT/err.log
fio --name=reads_after_writes --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randread --bs=64k --iodepth=1 \
    --offset=0 --size=4G --time_based --runtime=4 --randrepeat=0 --norandommap=1 \
    --write_lat_log=$OUT/reads_after_writes --log_offset=1 --output-format=json --output=$OUT/reads_after_writes.json >/dev/null 2>>$OUT/err.log
echo "$d ALL DONE"

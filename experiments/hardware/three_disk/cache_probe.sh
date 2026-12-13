#!/bin/bash
# Write-cache fill, flush cost and random-read queue-depth sweep on one HC620. DESTRUCTIVE.
# Usage: cache_probe.sh <disk>   (e.g. sdh). Results: /root/cacheprobe/<disk>/
#
# A. Cache fill: from a drained cache, random writes in the first 4 GiB of CMR (the
#    matrix's working set) with every IO's latency logged. The number of writes that
#    complete at link speed before the first slow one gives the cache's capacity; the
#    tail gives the steady destage rate. Then a timed SYNCHRONIZE CACHE shows how much
#    dirty data the drive was holding.
# B. Same for 4K over all 131 GiB of CMR.
# D. Random 4K reads over the 24 sequential zones written by disk_compare.sh, QD 1..32.
set -u
d=$1
OUT=/root/cacheprobe/$d
mkdir -p $OUT
[ "$(cat /sys/block/$d/queue/zoned)" = host-managed ] && [ "$(cat /sys/block/$d/size)" = 27344764928 ] \
  && [ -z "$(ls /sys/block/$d/holders)" ] || { echo "ABORT $d"; exit 1; }
ZS=524288; NCONV=524
CONV_BYTES=$((NCONV * ZS * 512))

drain() { sg_sync /dev/$d; sleep 4; }
timed_sync() { local t0=$(date +%s%N); sg_sync /dev/$d; echo $(( ($(date +%s%N) - t0) / 1000 )); }

fill() { # tag bs qd size runtime
  local tag=$1 bs=$2 qd=$3 size=$4 rt=$5
  drain
  fio --name=$tag --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randwrite --bs=$bs \
      --iodepth=$qd --offset=0 --size=$size --time_based --runtime=$rt --randrepeat=0 --norandommap=1 \
      --write_lat_log=$OUT/$tag --log_offset=1 --output-format=json --output=$OUT/$tag.json >/dev/null 2>>$OUT/err.log
  echo "{\"tag\":\"$tag\",\"sync_us\":$(timed_sync)}" >> $OUT/sync.jsonl
}

# A: fill curves, 4 GiB
for bs in 4k 16k 64k 256k 1m; do
  for qd in 1 32; do
    fill fill_${bs}_qd$qd $bs $qd 4G 15
    echo "$d fill $bs qd$qd done"
  done
done
# A2: how fast the dirty data goes after a short burst: N writes, then sync
for n in 64 256 1024 4096; do
  for bs in 4k 64k; do
    drain
    fio --name=burst --filename=/dev/$d --direct=1 --ioengine=libaio --rw=randwrite --bs=$bs \
        --iodepth=32 --offset=0 --size=4G --number_ios=$n --randrepeat=0 --norandommap=1 \
        --output-format=json --output=$OUT/burst_${bs}_$n.json >/dev/null 2>>$OUT/err.log
    echo "{\"tag\":\"burst_${bs}_$n\",\"sync_us\":$(timed_sync)}" >> $OUT/sync.jsonl
  done
done
echo "$d bursts done"
# B: full-span 4K
for qd in 1 32; do
  fill full_4k_qd$qd 4k $qd $CONV_BYTES 30
done
echo "$d full done"
# D: random-read QD sweep over the 24 sampled zones (as disk_compare.sh section B)
for qd in 1 2 4 8 16 32; do
  fio --name=rr --filename=/dev/$d --zonemode=zbd --rw=randread --bs=4k --iodepth=$qd --direct=1 \
      --ioengine=libaio --offset=$((NCONV*ZS*512)) --time_based --runtime=20 --ramp_time=2 --randrepeat=0 \
      --output-format=json --output=$OUT/rr_qd$qd.json >/dev/null 2>>$OUT/err.log
done
echo "$d ALL DONE"

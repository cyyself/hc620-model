#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
REMOTE_HOST="${HC620_SSH_HOST:-root@10.12.2.176}"
RDIR="/tmp/hc620_fs_replay"

ssh -o BatchMode=yes -o ConnectTimeout=8 "$REMOTE_HOST" "mkdir -p $RDIR"
scp -q "$ROOT/build/bin/replay_hc620_trace" "$ROOT/results/filesystems/fs_traces/"*.trace "$REMOTE_HOST:$RDIR/"

ssh -o BatchMode=yes -o ConnectTimeout=8 "$REMOTE_HOST" "bash -s" <<'RSH' > "$ROOT/results/filesystems/fs_research_real_sdc.jsonl"
set -euo pipefail
MODEL=$(tr -d ' \n\r' < /sys/block/sdc/device/model)
SZ=$(tr -d ' \n\r' < /sys/block/sdc/size)
if [ "$MODEL" != "HSH721414ALE6M0" ] || [ "$SZ" != "27344764928" ]; then
    echo "SAFETY ABORT: /dev/sdc model=$MODEL size=$SZ" >&2
    exit 2
fi
chmod +x /tmp/hc620_fs_replay/replay_hc620_trace

# Benchmark real mkfs.btrfs -O zoned -b 16G on /dev/sdc (using first 64 zones via -b 16G; note mkfs.btrfs resets device zones first, so measure after initial reset too!)
blkzone reset -o $((524 * 524288)) -c 128 /dev/sdc
python3 - <<'PY'
import subprocess, time, json
# Measure mkfs.btrfs -O zoned -K (nodiscard after explicit 64-zone reset, matching 16 GiB zoned format!)
subprocess.check_call(["blkzone", "reset", "-o", str(524 * 524288), "-c", "64", "/dev/sdc"])
t0 = time.monotonic()
subprocess.check_call(["mkfs.btrfs", "-O", "zoned", "-K", "-m", "single", "-d", "single", "-b", "16G", "-f", "/dev/sdc"],
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
dt_ms = (time.monotonic() - t0) * 1000.0
print(json.dumps({"trace": "mkfs_btrfs_zoned_16g", "dev": "/dev/sdc", "elapsed_ms": round(dt_ms, 3)}))
PY

for tf in /tmp/hc620_fs_replay/*.trace; do
    /tmp/hc620_fs_replay/replay_hc620_trace /dev/sdc "$tf" --real-sdc
done
RSH

cat "$ROOT/results/filesystems/fs_research_real_sdc.jsonl"
